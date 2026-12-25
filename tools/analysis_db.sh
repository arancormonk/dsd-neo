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
Usage: tools/analysis_db.sh [--without-qt] [--jobs N] <host|headless|fuzz|ndk>

Configures the configuration's build tree from nothing and makes the generated
headers. The trees (build/analysis*) are this script's own: nothing else configures
them, and no setting of an earlier run stays in one.

Options:
  --without-qt
             The host configuration without the Qt frontend, in
             build/analysis-noqt, for a machine that has no Qt 6.
  --jobs N   Parallel jobs for the generated headers (default: CPU count).

Exit status: 0 when the database is ready, 77 when this machine lacks what the
configuration needs (the missing parts are named), anything else for a failure.

Environment:
  VCPKG_ROOT, ANDROID_SDK_ROOT, ANDROID_NDK_ROOT, QT_ANDROID_ROOT, QT_HOST_ROOT
                          The Android toolchain for ndk (defaults:
                          tools/lib/android_env.sh).
USAGE
}

WITHOUT_QT=0
JOBS=""
CONFIG=""
while [[ $# -gt 0 ]]; do
  case "$1" in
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

# configure DIR ARGS...: without the cache of an earlier run, so the settings, the
# defaults in the CMake files and the environment are today's. What was fetched and
# generated stays, and makes this take seconds. (It is what cmake --fresh does, which
# needs CMake 3.24.) The generated Qt headers need none of the targets their own target
# links, which would be built first otherwise.
configure() {
  local dir="$1"
  shift
  rm -rf "$dir/CMakeCache.txt" "$dir/CMakeFiles"
  quiet cmake "$@" -B "$dir" -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_AUTOGEN_ORIGIN_DEPENDS=OFF || {
    if grep -qF 'Unrecognized "version" field' "$LOG"; then
      unavailable "CMake 3.21, which reads the presets"
    fi
    return 1
  }
}

# moc_headers DIR [TARGET]: the generated headers of one target, or of every one.
moc_headers() {
  local dir="$1" listed="" targets=()
  if [[ $# -gt 1 ]]; then
    targets=("$2")
  else
    listed=$(ninja -C "$dir" -t targets all | sed -n 's/^\([^ :/]*_autogen\): phony.*/\1/p' | sort -u) || return $?
    if [[ -z "$listed" ]]; then
      echo "analysis-db: ${CONFIG}: $dir lists no generated Qt headers; its files could not be read." >&2
      return 1
    fi
    mapfile -t targets <<< "$listed"
  fi
  quiet cmake --build "$dir" --parallel "$JOBS" --target "${targets[@]}"
}

# The usual prefix of a mbe-neo built from source. A developer gives it to a configure
# of their own, and this one starts from nothing. (The Android toolchain drops it.)
export CMAKE_PREFIX_PATH="${CMAKE_PREFIX_PATH:-$HOME/.local}"

case "$CONFIG" in
  host)
    if [[ $WITHOUT_QT -eq 1 ]]; then
      configure build/analysis-noqt --preset dev-debug -DDSD_ENABLE_QT_UI=OFF
      exit
    fi
    configure build/analysis --preset dev-debug -DDSD_ENABLE_QT_UI=ON || {
      # Only Qt may be missing, whole or one of its modules: any other failure is one.
      if grep -qE 'Could not find a (package configuration file provided by|configuration file for package) "Qt6|Failed to find (required )?Qt component|Qt6[A-Za-z]*_FOUND to FALSE' "$LOG"; then
        unavailable "Qt 6 (qt6-base and qt6-declarative with their development files)"
      fi
      exit 1
    }
    moc_headers build/analysis
    ;;
  headless)
    configure build/analysis-headless --preset dev-debug -DDSD_AUDIO_BACKEND=none -DDSD_ENABLE_TERMINAL_UI=OFF \
      -DDSD_ENABLE_RTLSDR=OFF -DDSD_ENABLE_SOAPYSDR=OFF -DDSD_FORCE_RADIO_PIPELINE=ON \
      -DCMAKE_DISABLE_FIND_PACKAGE_EXPAT=ON
    ;;
  fuzz)
    command -v clang > /dev/null 2>&1 || unavailable "clang"
    configure build/analysis-fuzz --preset fuzz-asan-debug
    ;;
  ndk)
    # shellcheck source=tools/lib/android_env.sh
    source tools/lib/android_env.sh
    # Not in a command substitution: it exports what the configure reads.
    dsd_android_env > "$LOG" || unavailable "$(< "$LOG")"
    configure build/analysis-ndk --preset android-app
    moc_headers build/analysis-ndk dsd-neo-app_autogen
    ;;
esac
