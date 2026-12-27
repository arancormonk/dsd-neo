#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/ci_fetch_qt_windows.sh must ask for the archives of the pinned Qt, unpack only what
# matched its SHA256, and leave no half-installed kit behind. It runs from a copy of tools/
# with pins of its own; fake wget, sleep and 7z on PATH stand in for the network and the
# unpacker.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/bin" "$WORK/repo/tools"
cp "$ROOT_DIR/tools/ci_fetch_qt_windows.sh" "$ROOT_DIR/tools/fetch-pinned-file.sh" "$WORK/repo/tools/"

sha256_of() {
  if command -v sha256sum > /dev/null 2>&1; then
    sha256sum "$1" | cut -d' ' -f1
  else
    shasum -a 256 "$1" | cut -d' ' -f1
  fi
}

# The fake archive of a module is its name; "unpacking" one writes a file named after it.
for module in qtbase qtdeclarative qtsvg; do
  echo "$module" > "$WORK/$module"
done
write_pins() {
  cat > "$WORK/repo/tools/ci-dependency-pins.env" << PINS
ANDROID_QT_VERSION=6.99.1
QT_WINDOWS_BUILD=${1:-6.99.1-0-209901010000}
QT_WINDOWS_QTBASE_SHA256=$(sha256_of "$WORK/qtbase")
QT_WINDOWS_QTDECLARATIVE_SHA256=${2:-$(sha256_of "$WORK/qtdeclarative")}
QT_WINDOWS_QTSVG_SHA256=$(sha256_of "$WORK/qtsvg")
PINS
}

cat > "$WORK/bin/wget" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
while [[ $# -gt 0 ]]; do
  case "$1" in
    -O)
      out=$2
      shift
      ;;
    https://*) url=$1 ;;
  esac
  shift
done
echo "$url" >> "$FAKE_DIR/urls"
for module in qtbase qtdeclarative qtsvg; do
  if [[ "${url##*/}" == *"$module"-* ]]; then
    cat "$FAKE_DIR/$module" > "$out"
  fi
done
FAKE
cat > "$WORK/bin/7z" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
for arg in "$@"; do
  case "$arg" in
    -o*) out=${arg#-o} ;;
    *.7z) archive=$arg ;;
  esac
done
module=$(cat "$archive")
echo "$module" >> "$FAKE_DIR/unpacked"
mkdir -p "$out/lib/cmake/Qt6"
touch "$out/$module"
if [[ "$module" == qtbase ]]; then
  touch "$out/lib/cmake/Qt6/Qt6Config.cmake"
fi
FAKE
printf '#!/usr/bin/env bash\n' > "$WORK/bin/sleep"
chmod +x "$WORK/bin/wget" "$WORK/bin/7z" "$WORK/bin/sleep"

failures=0
fail() {
  echo "FAIL: $1" >&2
  failures=$((failures + 1))
}
rc=0
run_fetch() {
  rm -rf "$WORK/urls" "$WORK/unpacked" "$WORK/out"
  mkdir "$WORK/out"
  rc=0
  env PATH="$WORK/bin:$PATH" FAKE_DIR="$WORK" CI_FETCH_ATTEMPTS=1 \
    "$BASH" "$WORK/repo/tools/ci_fetch_qt_windows.sh" "$@" > "$WORK/log" 2>&1 || rc=$?
}

# --- The three modules of the pinned version are fetched and unpacked into one kit. ---
write_pins
run_fetch "$WORK/out/qt"
[[ "$rc" == 0 ]] || fail "a good fetch: rc=$rc: $(cat "$WORK/log")"
[[ -f "$WORK/out/qt/qtbase" && -f "$WORK/out/qt/qtdeclarative" && -f "$WORK/out/qt/qtsvg" ]] ||
  fail "a module is missing from the kit"
[[ "$(ls "$WORK/out")" == qt ]] || fail "a work folder was left behind: $(ls "$WORK/out")"
[[ "$(wc -l < "$WORK/urls")" -eq 3 ]] || fail "expected three downloads: $(cat "$WORK/urls")"
expected="https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_6991/qt6_6991_msvc2022_64/"
if grep -vqF "$expected" "$WORK/urls"; then
  fail "a download is not from the pinned version's folder: $(cat "$WORK/urls")"
fi
if grep -vqF "/6.99.1-0-209901010000" "$WORK/urls"; then
  fail "a download is not of the pinned build: $(cat "$WORK/urls")"
fi

# --- An archive with other bytes is never unpacked, and no kit is left. ---
write_pins "" "$(sha256_of "$WORK/qtbase")"
run_fetch "$WORK/out/qt"
[[ "$rc" == 1 ]] || fail "a wrong digest: rc=$rc"
[[ "$(cat "$WORK/unpacked")" == qtbase ]] || fail "unpacked after a wrong digest: $(cat "$WORK/unpacked")"
[[ -z "$(ls "$WORK/out")" ]] || fail "a wrong digest left files: $(ls "$WORK/out")"

# --- A build of another version, an existing destination and a missing one are refused unasked. ---
write_pins "6.98.0-0-209901010000"
run_fetch "$WORK/out/qt"
[[ "$rc" == 1 && ! -e "$WORK/urls" ]] || fail "another version's build: rc=$rc"
write_pins
run_fetch "$WORK/bin"
[[ "$rc" == 2 && ! -e "$WORK/urls" ]] || fail "an existing destination: rc=$rc"
run_fetch
[[ "$rc" == 2 && ! -e "$WORK/urls" ]] || fail "no destination: rc=$rc"

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
