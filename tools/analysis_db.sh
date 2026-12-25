#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

# Makes the compilation database of one analysis configuration, with the
# generated headers (Qt's moc output) its translation units include. The
# configurations and the files each analyzes are in tools/analysis/units.py.

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

UNAVAILABLE=77

usage() {
  cat << 'USAGE'
Usage: tools/analysis_db.sh [--refresh] [--without-qt] [--jobs N] <host|headless|fuzz|ndk>

Configures the configuration's build tree when it has no compilation database,
brings an existing one up to date, and prints nothing else on success.

Options:
  --refresh  Configure again even over an existing database (a changed pin is
             fetched again).
  --without-qt
             The host configuration without the Qt frontend, in
             build/analysis-noqt, for a machine that has no Qt 6.
  --jobs N   Parallel jobs for the generated headers (default: CPU count).

Exit status: 0 when the database is ready, 77 when this machine lacks what the
configuration needs (the missing parts are named), anything else for a failure.

Environment:
  DSD_ANALYSIS_BUILD_DIR  The host configuration's build tree (default:
                          build/analysis).
  VCPKG_ROOT, ANDROID_SDK_ROOT, ANDROID_NDK_ROOT, QT_ANDROID_ROOT, QT_HOST_ROOT
                          The Android toolchain for ndk. Unset ones default to
                          ~/vcpkg, ANDROID_HOME or /opt/android-sdk, and the
                          versions in tools/ci-dependency-pins.env.
USAGE
}

REFRESH=0
WITHOUT_QT=0
JOBS=""
CONFIG=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --refresh)
      REFRESH=1
      shift
      ;;
    --without-qt)
      WITHOUT_QT=1
      shift
      ;;
    --jobs)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --jobs" >&2
        exit 2
      fi
      JOBS="$2"
      shift 2
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    host | headless | fuzz | ndk)
      CONFIG="$1"
      shift
      ;;
    *)
      echo "Unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done
if [[ -z "$CONFIG" ]]; then
  usage >&2
  exit 2
fi
if [[ -z "$JOBS" ]]; then
  JOBS=$(nproc 2> /dev/null || echo 4)
fi

unavailable() {
  echo "analysis-db: the ${CONFIG} configuration needs $*" >&2
  exit "$UNAVAILABLE"
}

for tool in cmake ninja; do
  command -v "$tool" > /dev/null 2>&1 || unavailable "$tool"
done

LOG=$(mktemp "${TMPDIR:-/tmp}/dsd-neo-analysis-db.XXXXXX")
trap 'rm -f "$LOG"' EXIT

# quiet COMMAND...: its output only when it fails.
quiet() {
  if ! "$@" > "$LOG" 2>&1; then
    echo "analysis-db: ${CONFIG}: '$*' failed:" >&2
    tail -n 60 "$LOG" >&2
    return 1
  fi
}

# configure DIR ARGS...: configures DIR, again when what it was configured from is
# not what it would be now: the arguments, the presets, the dependency pins or this
# script (a build tree keeps the cache values of its first configure). Otherwise the
# tree brings itself up to date with its CMake files. A tree someone configured with
# another generator (fuzz_smoke.sh, android/README.md) keeps it.
configure() {
  local dir="$1" inputs="" generator=()
  shift
  local stamp="$dir/.dsd-analysis-inputs"
  inputs=$(printf '%s\n' "$@" | cat - CMakePresets.json tools/ci-dependency-pins.env tools/analysis_db.sh | cksum)
  if [[ $REFRESH -eq 0 && -f "$dir/compile_commands.json" && -f "$stamp" && "$(< "$stamp")" == "$inputs" ]]; then
    quiet cmake -S . -B "$dir"
    return
  fi
  if [[ ! -f "$dir/CMakeCache.txt" ]]; then
    generator=(-G Ninja)
  fi
  quiet cmake "$@" -B "$dir" "${generator[@]}" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON || return $?
  printf '%s\n' "$inputs" > "$stamp"
}

# moc_headers DIR [TARGET]: the generated headers of one target, or of every one.
moc_headers() {
  local dir="$1"
  local targets=()
  if [[ $# -gt 1 ]]; then
    targets=("$2")
  elif [[ ! -f "$dir/build.ninja" ]]; then
    echo "analysis-db: $dir was not configured with Ninja, which lists the generated headers: remove it or name another tree." >&2
    return 1
  else
    mapfile -t targets < <(ninja -C "$dir" -t targets all | sed -n 's/^\([^ :/]*_autogen\): phony.*/\1/p' | sort -u)
  fi
  if [[ ${#targets[@]} -gt 0 ]]; then
    quiet cmake --build "$dir" --parallel "$JOBS" --target "${targets[@]}"
  fi
}

case "$CONFIG" in
  host)
    if [[ $WITHOUT_QT -eq 1 ]]; then
      configure build/analysis-noqt --preset dev-debug -DDSD_ENABLE_QT_UI=OFF
      exit
    fi
    dir="${DSD_ANALYSIS_BUILD_DIR:-build/analysis}"
    configure "$dir" --preset dev-debug -DDSD_ENABLE_QT_UI=ON || {
      # Only Qt may be missing, whole or one of its modules: any other failure is one.
      if grep -qE 'Could not find a (package configuration file provided by|configuration file for package) "Qt6|Failed to find (required )?Qt component|Qt6[A-Za-z]*_FOUND to FALSE' "$LOG"; then
        unavailable "Qt 6 (qt6-base and qt6-declarative with their development files)"
      fi
      exit 1
    }
    moc_headers "$dir"
    ;;
  headless)
    configure build/analysis-headless --preset dev-debug -DDSD_AUDIO_BACKEND=none -DDSD_ENABLE_TERMINAL_UI=OFF \
      -DDSD_ENABLE_RTLSDR=OFF -DDSD_ENABLE_SOAPYSDR=OFF -DDSD_FORCE_RADIO_PIPELINE=ON \
      -DCMAKE_DISABLE_FIND_PACKAGE_EXPAT=ON
    ;;
  fuzz)
    command -v clang > /dev/null 2>&1 || unavailable "clang"
    configure build/fuzz-asan-debug --preset fuzz-asan-debug
    ;;
  ndk)
    # shellcheck source=tools/ci-dependency-pins.env
    source tools/ci-dependency-pins.env
    export VCPKG_ROOT="${VCPKG_ROOT:-$HOME/vcpkg}"
    export ANDROID_SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/opt/android-sdk}}"
    export ANDROID_NDK_ROOT="${ANDROID_NDK_ROOT:-$ANDROID_SDK_ROOT/ndk/$ANDROID_NDK_VERSION}"
    export QT_ANDROID_ROOT="${QT_ANDROID_ROOT:-$HOME/Qt/$ANDROID_QT_VERSION/android_arm64_v8a}"
    export QT_HOST_ROOT="${QT_HOST_ROOT:-$HOME/Qt/$ANDROID_QT_VERSION/gcc_64}"
    missing=()
    [[ -f "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" ]] || missing+=("vcpkg (VCPKG_ROOT=$VCPKG_ROOT)")
    [[ -d "$ANDROID_NDK_ROOT/toolchains" ]] || missing+=("the Android NDK (ANDROID_NDK_ROOT=$ANDROID_NDK_ROOT)")
    [[ -d "$QT_ANDROID_ROOT/lib/cmake/Qt6" ]] || missing+=("Qt for Android (QT_ANDROID_ROOT=$QT_ANDROID_ROOT)")
    [[ -d "$QT_HOST_ROOT/lib/cmake/Qt6" ]] || missing+=("the host Qt kit (QT_HOST_ROOT=$QT_HOST_ROOT)")
    if [[ ${#missing[@]} -gt 0 ]]; then
      unavailable "$(printf '%s; ' "${missing[@]}")"
    fi
    # A host-wide toolchain file or prefix breaks vcpkg's compiler checks.
    unset CMAKE_TOOLCHAIN_FILE CMAKE_PREFIX_PATH
    configure build/android-app --preset android-app
    moc_headers build/android-app dsd-neo-app_autogen
    ;;
esac
