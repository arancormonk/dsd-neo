#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# tools/analyze_units.sh: which tree each configuration's files are analyzed in, and
# that an empty or unreadable list of changes is not taken for the other.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v python3 > /dev/null 2>&1; then
  missing_tool "python3 not available"
fi
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
unset CI DSD_ANALYSIS_BUILD_DIR

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

repo="$WORK/repo"
mkdir -p "$repo/tools/analysis" "$repo/src" "$repo/android"
git -C "$repo" init -q
cp "$ROOT_DIR/tools/analyze_units.sh" "$repo/tools/"
cp "$ROOT_DIR/tools/analysis/"{units,compile_db}.py "$repo/tools/analysis/"
printf 'int a;\n' | tee "$repo/src/a.c" > "$repo/android/main.cpp"
cat > "$repo/tools/clang_tidy.sh" << 'STUB'
#!/usr/bin/env bash
printf '%s %s\n' "$DSD_ANALYSIS_BUILD_DIR" "$*" >> "$CALLS"
STUB
chmod +x "$repo/tools/clang_tidy.sh"
database() {
  mkdir -p "$repo/$1"
  printf '[{"directory": "%s", "file": "%s", "command": "cc -c %s"}]\n' "$repo" "$2" "$2" > "$repo/$1/compile_commands.json"
}
database build/analysis src/a.c
database build/android-app android/main.cpp

rc=0
run() {
  : > "$WORK/calls"
  rc=0
  (cd "$repo" && CALLS="$WORK/calls" tools/analyze_units.sh --tool clang-tidy --no-prepare "$@") > "$WORK/out" 2>&1 || rc=$?
}

run --configs host -- src/a.c android/main.cpp
[[ $rc -eq 0 ]] || fail "the host files failed: $(cat "$WORK/out")"
grep -qx 'build/analysis --strict -- src/a.c' "$WORK/calls" || fail "wrong call: $(cat "$WORK/calls")"
run --configs ndk --build-dir build/android-app
[[ $rc -eq 0 ]] || fail "--build-dir failed: $(cat "$WORK/out")"
grep -qx 'build/android-app --strict -- android/main.cpp' "$WORK/calls" || fail "wrong call: $(cat "$WORK/calls")"
run --configs host,ndk --build-dir build/android-app
[[ $rc -eq 2 ]] || fail "one tree for two configurations exits $rc"
echo "PASS each file is analyzed in its configuration's tree"

: > "$WORK/none"
run --configs host --files-from "$WORK/none"
[[ $rc -eq 0 && ! -s "$WORK/calls" ]] || fail "an empty list analyzed something: $(cat "$WORK/calls")"
for list in "$WORK" "$WORK/absent"; do
  run --configs host --files-from "$list"
  [[ $rc -ne 0 ]] || fail "an unreadable list passed: $(cat "$WORK/out")"
done
printf 'int b;\n' > "$repo/src/b.c"
run --configs host --files-from "$WORK/none"
[[ $rc -eq 0 ]] || fail "a file this build leaves out failed: $(cat "$WORK/out")"
grep -q 'NOTE: 1 file.*src/b.c' "$WORK/out" || fail "a file this build leaves out is not named: $(cat "$WORK/out")"
CI=true run --configs host --files-from "$WORK/none"
[[ $rc -ne 0 ]] || fail "CI took a file no target compiles: $(cat "$WORK/out")"
rm "$repo/src/b.c"
rm -r "$repo/build/analysis"
run --configs host --files-from "$WORK/none"
[[ $rc -ne 0 ]] || fail "no database, and the configuration was called verified"
echo "PASS an empty list verifies only, and an unreadable one fails"

# A tree that is given is read as it is: the configuration's own is not made for it.
cat > "$repo/tools/analysis_db.sh" << 'STUB'
#!/usr/bin/env bash
echo prepared >> "$CALLS"
exit 1
STUB
chmod +x "$repo/tools/analysis_db.sh"
: > "$WORK/calls"
(cd "$repo" && CALLS="$WORK/calls" tools/analyze_units.sh --tool clang-tidy --configs ndk --build-dir build/android-app) \
  > "$WORK/out" 2>&1 || fail "--build-dir alone failed: $(cat "$WORK/out")"
grep -q prepared "$WORK/calls" && fail "--build-dir made another tree"
echo "PASS --build-dir prepares nothing"
