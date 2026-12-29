#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Configure the build the macOS DMG is packaged from, build/macos-arm64-release, with the desktop window, and check that
# it found what the DMG is to carry. DEPS_PREFIX is where the patched librtlsdr and libairspy are, VCPKG_TRIPLET_DIR
# what vcpkg installed.
set -euo pipefail

if [[ $# -ne 1 ]]; then
  echo "Usage: tools/macos/configure.sh <Qt kit>" >&2
  exit 2
fi
kit=$1
: "${DEPS_PREFIX:?}" "${VCPKG_TRIPLET_DIR:?}"
root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
cache=build/macos-arm64-release/CMakeCache.txt

log=$(mktemp)
trap 'rm -f "$log"' EXIT
# No curses overrides on purpose: this is the discovery path a user gets, and pinning it here is what kept issue #339
# out of CI. VCPKG_MANIFEST_INSTALL=OFF: the job installed the manifest with the plain compilers; installing again
# here, with ccache as CC, would give every port a new ABI hash and build them all again.
cmake --preset macos-arm64-release -G Ninja \
  -DVCPKG_MANIFEST_INSTALL=OFF \
  -DDSD_ENABLE_QT_UI=ON -DCMAKE_PREFIX_PATH="$kit" \
  -DDSD_ENABLE_LTO=OFF -DDSD_ENABLE_NATIVE=OFF 2>&1 | tee "$log"
# The preset requires these, so configure already failed if one was missing; assert the outcome a user hears and sees too.
for line in "Audio backend: PortAudio" "Codec2 available: ON (M17 voice)" "libcurl available: ON (rdio API uploads)" \
  "expat available: ON (RadioReference import)"; do
  grep -F "$line" "$log"
done

cached() {
  sed -n "s/^$1:[A-Z]*=//p" "$cache"
}

# A library must come from the tree the job built or installed it in, whatever a runner image happens to carry.
from() {
  local tree=$1
  local name=$2
  local path
  path=$(cached "$name")
  echo "$name=$path"
  case "$path" in
    "$tree"/*) ;;
    *)
      echo "ERROR: $name is '$path', not from $tree" >&2
      exit 1
      ;;
  esac
}
from "$DEPS_PREFIX" AIRSPY_LIBRARY
from "$DEPS_PREFIX" RTLSDR_LIBRARY
tools/check_patched_usb_libs.sh --airspy "$(cached AIRSPY_LIBRARY)" --rtlsdr "$(cached RTLSDR_LIBRARY)"
# Discovery is unpinned here on purpose: a silent fall-back to the SDK's narrow curses must not pass unnoticed.
from "$VCPKG_TRIPLET_DIR" CURSES_NCURSES_LIBRARY
from "$VCPKG_TRIPLET_DIR" CODEC2_LIBRARY
case "$(cached CURSES_NCURSES_LIBRARY)" in
  *ncursesw*) ;;
  *)
    echo "ERROR: expected a wide ncurses" >&2
    exit 1
    ;;
esac
from "$kit" Qt6_DIR
