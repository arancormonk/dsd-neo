#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/ci_pin_linuxdeploy_excludelist.sh must hand linuxdeploy the pinned exclude
# list. linuxdeploy's own generator fetched it from a branch while CMake configured:
# one empty answer failed the AppImage build on main at a missing excludelist.h, and a
# changed list would have changed what a release bundles. A fake fetch-pinned-file.sh
# (TOOLS_FETCH_PINNED_FILE covers the real one) supplies the list, and the generator
# runs as linuxdeploy's CMake runs it, with a wget that fails the test when called.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# The script reads the pins and the fetcher beside it, so a copy of it gets test ones.
mkdir -p "$WORK/tools" "$WORK/bin"
cp "$ROOT_DIR/tools/ci_pin_linuxdeploy_excludelist.sh" "$WORK/tools/"
cat > "$WORK/tools/fetch-pinned-file.sh" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
echo "$1 $2" >> "$FAKE_LOG"
if [[ "${FAKE_FETCH_FAILS:-0}" == 1 ]]; then
  exit 1
fi
printf '%s\n' '# comment' 'libfirst.so.1 # reason' 'libsecond.so.2' > "$3"
FAKE
cat > "$WORK/bin/wget" << 'FAKE'
#!/usr/bin/env bash
echo "wget $*" >> "$FAKE_LOG"
exit 4
FAKE
chmod +x "$WORK/tools/fetch-pinned-file.sh" "$WORK/bin/wget"

failures=0
fail() {
  echo "FAIL: $1" >&2
  failures=$((failures + 1))
}

GENERATOR="$WORK/linuxdeploy/src/core/generate-excludelist.sh"
# new_source: a linuxdeploy checkout holding the parts of its generator that matter.
new_source() {
  rm -rf "$WORK/linuxdeploy" "$WORK/build" "$WORK/log"
  mkdir -p "$WORK/linuxdeploy/src/core" "$WORK/build"
  cat > "$GENERATOR" << 'SOURCE'
#!/usr/bin/env bash
set -e
url="https://raw.githubusercontent.com/probonopd/AppImages/master/excludelist"
blacklisted=($(wget --quiet "$url" -O - | sed 's|#.*||g' | sort | uniq))
if [ "$blacklisted" == "" ]; then
    exit 1;
fi
printf '%s\n' "${blacklisted[@]}" > excludelist.h
SOURCE
  cp "$GENERATOR" "$WORK/generator.orig"
}

printf '%s\n' "APPIMAGE_EXCLUDELIST_SHA=revision" "APPIMAGE_EXCLUDELIST_SHA256=digest" \
  > "$WORK/tools/ci-dependency-pins.env"

rc=0
run_script() {
  rc=0
  env FAKE_LOG="$WORK/log" "$@" \
    bash "$WORK/tools/ci_pin_linuxdeploy_excludelist.sh" "$WORK/linuxdeploy" > "$WORK/out" 2> "$WORK/err" || rc=$?
}

# --- The generator writes the header from the pinned list without downloading. ---
new_source
run_script env
[[ "$rc" == 0 ]] || fail "the script failed (rc=$rc): $(cat "$WORK/err")"
(cd "$WORK/build" && env PATH="$WORK/bin:$PATH" FAKE_LOG="$WORK/log" bash "$GENERATOR") ||
  fail "the patched generator failed"
[[ "$(cat "$WORK/log")" == "https://raw.githubusercontent.com/AppImageCommunity/pkg2appimage/revision/excludelist digest" ]] ||
  fail "expected one fetch of the pinned list and no other download, saw: $(cat "$WORK/log")"
[[ "$(paste -sd ';' "$WORK/build/excludelist.h" 2> /dev/null)" == "libfirst.so.1;libsecond.so.2" ]] ||
  fail "the generated header does not hold the pinned list"

# --- A list that cannot be had fails here and leaves the generator as it was. ---
new_source
run_script env FAKE_FETCH_FAILS=1
[[ "$rc" != 0 ]] || fail "a failed fetch passed"
cmp -s "$GENERATOR" "$WORK/generator.orig" || fail "a failed fetch left a patched generator"

# --- A generator without the known download is refused before anything is fetched. ---
new_source
sed -i.bak 's/wget --quiet/curl -fsSL/; s/ -O -//' "$GENERATOR"
run_script env
[[ "$rc" == 1 && ! -e "$WORK/log" ]] || fail "a changed generator was accepted (rc=$rc)"
grep -qF "generate-excludelist.sh does not download its list the way" "$WORK/err" ||
  fail "the changed generator was not named: $(cat "$WORK/err")"

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
echo "OK"
