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

tree="$repo/build/analysis-fuzz"
run fuzz
[[ $rc -eq 0 ]] || fail "a first configure failed: $(cat "$WORK/out")"
configured '--preset fuzz-asan-debug -B build/analysis-fuzz -G Ninja' || fail "wrong configure: $(cat "$WORK/calls")"
: > "$tree/kept"
run fuzz
configured '--preset fuzz-asan-debug' || fail "the settings were not applied again: $(cat "$WORK/calls")"
[[ -f "$tree/kept" ]] || fail "an unchanged tree was made again"
echo "PASS an unchanged tree is kept, with the settings applied again"

# A setting an earlier configure left in the cache stays there, so a tree made from
# other settings goes.
made_again() {
  run "${@:2}"
  [[ $rc -eq 0 && ! -f "$tree/kept" ]] || fail "$1 kept the old tree"
  : > "$tree/kept"
}
for input in CMakePresets.json tools/ci-dependency-pins.env tools/analysis_db.sh; do
  printf '# changed\n' >> "$repo/$input"
  made_again "a change to $input" fuzz
done
CC=other-cc made_again "another compiler in the environment" fuzz
rm "$tree/.dsd-analysis-inputs"
made_again "a tree this script did not finish" fuzz
made_again "--refresh" --refresh fuzz
echo "PASS a tree made from other settings is made again"

# The developer's own trees are left alone.
mkdir -p "$repo/build/android-app" "$repo/build/fuzz-asan-debug" "$repo/build/dev-debug"
for own in android-app fuzz-asan-debug dev-debug; do : > "$repo/build/$own/CMakeCache.txt"; done
DSD_ANALYSIS_BUILD_DIR=build/dev-debug run host
for own in android-app fuzz-asan-debug dev-debug; do
  configured "build/$own" && fail "build/$own was configured: $(cat "$WORK/calls")"
done
echo "PASS the build trees of the presets are not touched"

# The generated headers are found by asking Ninja: no answer is a failure, or the
# analyzers would read stale ones.
printf '#!/bin/sh\nexit 1\n' > "$WORK/bin/ninja"
run host
[[ $rc -ne 0 && $rc -ne 77 ]] || fail "a Ninja that cannot read the tree exits $rc"
printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/ninja"
run host
[[ $rc -ne 0 && $rc -ne 77 ]] || fail "a Qt tree with no generated headers exits $rc"
printf '#!/bin/sh\necho "x_autogen: phony"\n' > "$WORK/bin/ninja"
run host
[[ $rc -eq 0 ]] || fail "the host configuration failed: $(cat "$WORK/out")"
configured '--target x_autogen' || fail "the generated headers were not made: $(cat "$WORK/calls")"
echo "PASS a failed search for the generated headers fails"

for text in 'Could not find a package configuration file provided by "Qt6" with any of' \
  'Failed to find required Qt component "Qml".'; do
  FAILS_ON=DSD_ENABLE_QT_UI=ON CMAKE_SAYS="$text" run host
  [[ $rc -eq 77 ]] || fail "'$text' exits $rc, not 77"
done
FAILS_ON=DSD_ENABLE_QT_UI=ON CMAKE_SAYS='Could NOT find MBE' run host
[[ $rc -ne 0 && $rc -ne 77 ]] || fail "another configure error exits $rc"
echo "PASS only a missing Qt, whole or in part, makes the host configuration unavailable"
