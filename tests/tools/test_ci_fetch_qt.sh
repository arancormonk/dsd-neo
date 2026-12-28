#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/ci_fetch_qt.sh must ask for the archives of the pinned Qt, unpack only what
# matched its SHA256, and leave no half-installed kit behind. It runs from a copy of tools/
# with pins of its own; fake wget, sleep and cmake on PATH stand in for the network and the
# unpacker.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/bin" "$WORK/repo/tools"
cp "$ROOT_DIR/tools/ci_fetch_qt.sh" "$ROOT_DIR/tools/fetch-pinned-file.sh" "$WORK/repo/tools/"

sha256_of() {
  if command -v sha256sum > /dev/null 2>&1; then
    sha256sum "$1" | cut -d' ' -f1
  else
    shasum -a 256 "$1" | cut -d' ' -f1
  fi
}

# The fake archive of a module is its name; "unpacking" one writes a file named after it.
for module in qtbase qtdeclarative qtsvg icu; do
  echo "$module" > "$WORK/$module"
done
write_pins() {
  local pins
  echo ANDROID_QT_VERSION=6.99.1 > "$WORK/repo/tools/ci-dependency-pins.env"
  for pins in QT_WINDOWS QT_LINUX_X86_64 QT_LINUX_ARM64 QT_MACOS; do
    cat >> "$WORK/repo/tools/ci-dependency-pins.env" << PINS
${pins}_BUILD=${1:-6.99.1-0-209901010000}
${pins}_QTBASE_SHA256=$(sha256_of "$WORK/qtbase")
${pins}_QTDECLARATIVE_SHA256=${2:-$(sha256_of "$WORK/qtdeclarative")}
${pins}_QTSVG_SHA256=$(sha256_of "$WORK/qtsvg")
PINS
  done
  # Only the Linux builds of Qt come with an ICU.
  for pins in QT_LINUX_X86_64 QT_LINUX_ARM64; do
    echo "${pins}_ICU_SHA256=$(sha256_of "$WORK/icu")" >> "$WORK/repo/tools/ci-dependency-pins.env"
  done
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
for module in qtbase qtdeclarative qtsvg icu; do
  if [[ "${url##*/}" == *"$module"-* ]]; then
    cat "$FAKE_DIR/$module" > "$out"
  fi
done
FAKE
cat > "$WORK/bin/cmake" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
[[ "$1 $2 $3" == "-E tar xf" && -f "$4" ]]
module=$(cat "$4")
echo "$module" >> "$FAKE_DIR/unpacked"
mkdir -p lib/cmake/Qt6
touch "$module"
if [[ "$module" == qtbase ]]; then
  touch lib/cmake/Qt6/Qt6Config.cmake
fi
FAKE
printf '#!/usr/bin/env bash\n' > "$WORK/bin/sleep"
chmod +x "$WORK/bin/wget" "$WORK/bin/cmake" "$WORK/bin/sleep"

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
    "$BASH" "$WORK/repo/tools/ci_fetch_qt.sh" "$@" > "$WORK/log" 2>&1 || rc=$?
}

# --- The parts of the pinned version are fetched and unpacked into one kit, from the system's own folder. ---
write_pins
good_fetch() {
  local system=$1 folder=$2 count=$3 expected
  run_fetch "$system" "$WORK/out/qt"
  [[ "$rc" == 0 ]] || fail "$system: a good fetch: rc=$rc: $(cat "$WORK/log")"
  [[ -f "$WORK/out/qt/qtbase" && -f "$WORK/out/qt/qtdeclarative" && -f "$WORK/out/qt/qtsvg" ]] ||
    fail "$system: a module is missing from the kit"
  [[ "$(ls "$WORK/out")" == qt ]] || fail "$system: a work folder was left behind: $(ls "$WORK/out")"
  [[ "$(wc -l < "$WORK/urls")" -eq "$count" ]] || fail "$system: expected $count downloads: $(cat "$WORK/urls")"
  expected="https://download.qt.io/online/qtsdkrepository/$folder/6.99.1-0-209901010000"
  if grep -vqF "$expected" "$WORK/urls"; then
    fail "$system: a download is not the pinned build from the system's folder: $(cat "$WORK/urls")"
  fi
}
(cd "$WORK" && run_fetch windows out/qt && [[ "$rc" == 0 && -f out/qt/qtsvg ]]) || fail "a relative destination"
good_fetch windows windows_x86/desktop/qt6_6991/qt6_6991_msvc2022_64/qt.qt6.6991.win64_msvc2022_64 3
[[ ! -e "$WORK/out/qt/lib/icu" ]] || fail "windows: an ICU in the kit"
good_fetch macos mac_x64/desktop/qt6_6991/qt6_6991/qt.qt6.6991.clang_64 3
[[ ! -e "$WORK/out/qt/lib/icu" ]] || fail "macos: an ICU in the kit"
good_fetch linux-x86_64 linux_x64/desktop/qt6_6991/qt6_6991/qt.qt6.6991.linux_gcc_64 4
[[ -f "$WORK/out/qt/lib/icu" ]] || fail "linux-x86_64: the ICU is not among the kit's libraries"
good_fetch linux-arm64 linux_arm64/desktop/qt6_6991/qt6_6991/qt.qt6.6991.linux_gcc_arm64 4
[[ -f "$WORK/out/qt/lib/icu" ]] || fail "linux-arm64: the ICU is not among the kit's libraries"

# --- An archive with other bytes is never unpacked, and no kit is left. ---
write_pins "" "$(sha256_of "$WORK/qtbase")"
run_fetch linux-x86_64 "$WORK/out/qt"
[[ "$rc" == 1 ]] || fail "a wrong digest: rc=$rc"
[[ "$(cat "$WORK/unpacked")" == qtbase ]] || fail "unpacked after a wrong digest: $(cat "$WORK/unpacked")"
[[ -z "$(ls "$WORK/out")" ]] || fail "a wrong digest left files: $(ls "$WORK/out")"

# --- A build of another version, an existing destination, a missing one and an unknown system are refused unasked. ---
write_pins "6.98.0-0-209901010000"
run_fetch windows "$WORK/out/qt"
[[ "$rc" == 1 && ! -e "$WORK/urls" ]] || fail "another version's build: rc=$rc"
write_pins
run_fetch windows "$WORK/bin"
[[ "$rc" == 2 && ! -e "$WORK/urls" ]] || fail "an existing destination: rc=$rc"
run_fetch windows
[[ "$rc" == 2 && ! -e "$WORK/urls" ]] || fail "no destination: rc=$rc"
run_fetch solaris "$WORK/out/qt"
[[ "$rc" == 2 && ! -e "$WORK/urls" ]] || fail "an unknown system: rc=$rc"

# --- The repository pins every archive the tool can ask for. ---
for pins in QT_WINDOWS QT_LINUX_X86_64 QT_LINUX_ARM64 QT_MACOS; do
  for part in BUILD QTBASE_SHA256 QTDECLARATIVE_SHA256 QTSVG_SHA256; do
    grep -Eq "^${pins}_$part=." "$ROOT_DIR/tools/ci-dependency-pins.env" || fail "no pin ${pins}_$part"
  done
done
for pins in QT_LINUX_X86_64 QT_LINUX_ARM64; do
  grep -Eq "^${pins}_ICU_SHA256=[0-9a-f]{64}$" "$ROOT_DIR/tools/ci-dependency-pins.env" || fail "no pin ${pins}_ICU_SHA256"
done

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
