#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# tools/analysis_db.sh against a stand-in cmake: when it configures again, which
# generator it asks for, and what it calls unavailable rather than failed. A tree
# that keeps the cache of an older configure gives a clean verdict on settings
# nobody asked about.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
unset DSD_ANALYSIS_BUILD_DIR

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

repo="$WORK/repo"
mkdir -p "$repo/tools" "$WORK/bin"
git -C "$repo" init -q
cp "$ROOT_DIR/tools/analysis_db.sh" "$repo/tools/"
printf 'PIN=1\n' > "$repo/tools/ci-dependency-pins.env"
printf '{}\n' > "$repo/CMakePresets.json"

# Records its arguments and makes what a configure leaves behind.
cat > "$WORK/bin/cmake" << 'STUB'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$CALLS"
if [[ -n "${CMAKE_SAYS:-}" && "$*" == *"$FAILS_ON"* ]]; then
  echo "$CMAKE_SAYS" >&2
  exit 1
fi
dir=""
while [[ $# -gt 0 ]]; do
  [[ "$1" == -B ]] && dir="$2"
  shift
done
if [[ -n "$dir" ]]; then
  mkdir -p "$dir"
  : > "$dir/CMakeCache.txt"
  : > "$dir/build.ninja"
  printf '[]\n' > "$dir/compile_commands.json"
fi
STUB
printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/ninja"
cp "$WORK/bin/ninja" "$WORK/bin/clang"
chmod +x "$WORK/bin/"*

rc=0
run() {
  : > "$WORK/calls"
  rc=0
  (cd "$repo" && PATH="$WORK/bin:$PATH" CALLS="$WORK/calls" tools/analysis_db.sh "$@") > "$WORK/out" 2>&1 || rc=$?
}
configured() { grep -qE -- "$1" "$WORK/calls"; }

run fuzz
[[ $rc -eq 0 ]] || fail "a first configure failed: $(cat "$WORK/out")"
configured '--preset fuzz-asan-debug -B build/fuzz-asan-debug -G Ninja' || fail "wrong configure: $(cat "$WORK/calls")"
run fuzz
configured '--preset' && fail "an up-to-date tree was configured again: $(cat "$WORK/calls")"
configured '^-S \. -B build/fuzz-asan-debug$' || fail "an existing tree was not brought up to date: $(cat "$WORK/calls")"
echo "PASS an existing tree is updated, not configured again"

for input in CMakePresets.json tools/ci-dependency-pins.env tools/analysis_db.sh; do
  printf '# changed\n' >> "$repo/$input"
  run fuzz
  configured '--preset fuzz-asan-debug' || fail "a change to $input kept the old cache: $(cat "$WORK/calls")"
done
run --refresh fuzz
configured '--preset fuzz-asan-debug' || fail "--refresh did not configure again"
echo "PASS a change to what a tree was configured from configures it again"

# tools/fuzz_smoke.sh and android/README.md configure the same trees with CMake's
# default generator, and CMake refuses to change a tree's.
rm -rf "$repo/build"
mkdir -p "$repo/build/fuzz-asan-debug"
: > "$repo/build/fuzz-asan-debug/CMakeCache.txt"
printf '[]\n' > "$repo/build/fuzz-asan-debug/compile_commands.json"
run fuzz
[[ $rc -eq 0 ]] || fail "a tree of another generator failed: $(cat "$WORK/out")"
configured '--preset fuzz-asan-debug' || fail "a tree this script did not configure was taken as it is"
configured '-G ' && fail "the tree's generator was changed: $(cat "$WORK/calls")"
echo "PASS a tree keeps the generator it was configured with"

for text in 'Could not find a package configuration file provided by "Qt6" with any of' \
  'Failed to find required Qt component "Qml".'; do
  FAILS_ON=DSD_ENABLE_QT_UI=ON CMAKE_SAYS="$text" run host
  [[ $rc -eq 77 ]] || fail "'$text' exits $rc, not 77"
done
FAILS_ON=DSD_ENABLE_QT_UI=ON CMAKE_SAYS='Could NOT find MBE' run host
[[ $rc -ne 0 && $rc -ne 77 ]] || fail "another configure error exits $rc"
echo "PASS only a missing Qt, whole or in part, makes the host configuration unavailable"
