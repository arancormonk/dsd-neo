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
printf 'prefix %s\n' "${CMAKE_PREFIX_PATH:-}" >> "$CALLS"
if [[ "$*" == *analysis-ndk* ]]; then
  printf 'ndk %s %s\n' "$ANDROID_NDK_ROOT" "$ANDROID_NDK_HOME" >> "$CALLS"
fi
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

# Every run starts from an empty cache: the presets, the defaults in the CMake files
# and the environment may all have changed since the last one. What was fetched stays.
tree="$repo/build/analysis-fuzz"
mkdir -p "$tree/CMakeFiles" "$tree/_deps"
touch "$tree/CMakeFiles/old" "$tree/_deps/kept"
printf 'OLD\n' > "$tree/CMakeCache.txt"
run fuzz
[[ $rc -eq 0 ]] || fail "a configure failed: $(cat "$WORK/out")"
configured '^--preset fuzz-asan-debug -B build/analysis-fuzz -G Ninja' || fail "wrong configure: $(cat "$WORK/calls")"
[[ ! -s "$tree/CMakeCache.txt" && ! -e "$tree/CMakeFiles/old" ]] || fail "the old cache was kept"
[[ -e "$tree/_deps/kept" ]] || fail "what was fetched is gone"
echo "PASS every run configures its tree without the old cache"

# mbe-neo is often in the user's prefix, which only a configure of their own was told.
(unset CMAKE_PREFIX_PATH && HOME="$WORK/home" run headless && cp "$WORK/calls" "$WORK/calls.home")
grep -qx "prefix $WORK/home/.local" "$WORK/calls.home" || fail "the user's prefix was not searched: $(cat "$WORK/calls.home")"
CMAKE_PREFIX_PATH=/elsewhere run headless
grep -qx "prefix /elsewhere" "$WORK/calls" || fail "a given prefix was replaced: $(cat "$WORK/calls")"
echo "PASS the user's prefix is searched unless another is given"

# The Android toolchain in one place: Qt reads ANDROID_NDK_ROOT, vcpkg ANDROID_NDK_HOME.
mkdir -p "$repo/tools/lib" "$WORK/sdk/ndk/1.2/toolchains" "$WORK/vcpkg/scripts/buildsystems" \
  "$WORK/qt/lib/cmake/Qt6" "$WORK/other-ndk/toolchains"
cp "$ROOT_DIR/tools/lib/android_env.sh" "$repo/tools/lib/"
printf 'ANDROID_NDK_VERSION=1.2\n' >> "$repo/tools/ci-dependency-pins.env"
: > "$WORK/vcpkg/scripts/buildsystems/vcpkg.cmake"
unset ANDROID_NDK_ROOT ANDROID_NDK_HOME ANDROID_HOME
export ANDROID_SDK_ROOT="$WORK/sdk" VCPKG_ROOT="$WORK/vcpkg" QT_ANDROID_ROOT="$WORK/qt" QT_HOST_ROOT="$WORK/qt"
run ndk
[[ $rc -eq 0 ]] || fail "the ndk configuration failed: $(cat "$WORK/out")"
grep -qx "ndk $WORK/sdk/ndk/1.2 $WORK/sdk/ndk/1.2" "$WORK/calls" || fail "the NDK was not exported: $(cat "$WORK/calls")"
ANDROID_NDK_HOME="$WORK/other-ndk" run ndk
grep -qx "ndk $WORK/other-ndk $WORK/other-ndk" "$WORK/calls" || fail "ANDROID_NDK_HOME was not followed: $(cat "$WORK/calls")"
QT_ANDROID_ROOT="$WORK/none" run ndk
[[ $rc -eq 77 ]] || fail "a machine without Qt for Android exits $rc"
echo "PASS the Android toolchain is found, exported for Qt and vcpkg, or named as missing"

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
FAILS_ON=--preset CMAKE_SAYS='CMake Error: Could not read presets: Unrecognized "version" field' run headless
[[ $rc -eq 77 ]] || fail "a CMake that cannot read the presets exits $rc, not 77"
FAILS_ON=DSD_ENABLE_QT_UI=ON CMAKE_SAYS='Could NOT find MBE' run host
[[ $rc -ne 0 && $rc -ne 77 ]] || fail "another configure error exits $rc"
echo "PASS only a missing Qt, whole or in part, makes the host configuration unavailable"
