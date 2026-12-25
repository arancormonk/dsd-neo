# SPDX-License-Identifier: GPL-3.0-or-later
# shellcheck shell=bash
#
# The toolchain of the android-app preset. dsd_android_env exports its variables,
# each unset one defaulting to the usual place and to the versions pinned in
# tools/ci-dependency-pins.env, and fails after naming what is not there. Run it
# from the repository root.
dsd_android_env() {
  local missing=()
  # shellcheck source=tools/ci-dependency-pins.env
  source tools/ci-dependency-pins.env
  export VCPKG_ROOT="${VCPKG_ROOT:-$HOME/vcpkg}"
  export ANDROID_SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/opt/android-sdk}}"
  # Qt reads the first, vcpkg the second.
  export ANDROID_NDK_ROOT="${ANDROID_NDK_ROOT:-${ANDROID_NDK_HOME:-$ANDROID_SDK_ROOT/ndk/$ANDROID_NDK_VERSION}}"
  export ANDROID_NDK_HOME="$ANDROID_NDK_ROOT"
  export QT_ANDROID_ROOT="${QT_ANDROID_ROOT:-$HOME/Qt/$ANDROID_QT_VERSION/android_arm64_v8a}"
  export QT_HOST_ROOT="${QT_HOST_ROOT:-$HOME/Qt/$ANDROID_QT_VERSION/gcc_64}"
  # A host-wide toolchain file or prefix breaks vcpkg's compiler checks.
  unset CMAKE_TOOLCHAIN_FILE CMAKE_PREFIX_PATH
  [[ -f "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" ]] || missing+=("vcpkg (VCPKG_ROOT=$VCPKG_ROOT)")
  [[ -d "$ANDROID_NDK_ROOT/toolchains" ]] || missing+=("the Android NDK (ANDROID_NDK_ROOT=$ANDROID_NDK_ROOT)")
  [[ -d "$QT_ANDROID_ROOT/lib/cmake/Qt6" ]] || missing+=("Qt for Android (QT_ANDROID_ROOT=$QT_ANDROID_ROOT)")
  [[ -d "$QT_HOST_ROOT/lib/cmake/Qt6" ]] || missing+=("the host Qt kit (QT_HOST_ROOT=$QT_HOST_ROOT)")
  if [[ ${#missing[@]} -gt 0 ]]; then
    printf '%s; ' "${missing[@]}"
    return 1
  fi
}
