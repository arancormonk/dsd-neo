#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

usage() {
  cat << 'USAGE'
Usage: packaging/appimage/build_appimage.sh <version> <file>

Build dsd-neo's AppImage for this machine's processor (x86_64 or aarch64) in two pinned Ubuntu
containers, check it and try it on clean systems. <file> is where it goes, below the repository;
<file>.qt-source.txt beside it says where the source code of its Qt and other libraries is.

The build keeps what it can use again in .deps/ and .ccache/, and its trees in build/. The
containers run as root, so these files belong to root.

Environment:
  APPIMAGE_SOURCE              where dsd-neo's own source for this package is, for the file above.
  CMAKE_BUILD_PARALLEL_LEVEL   how many files are compiled at a time (default: one per processor).
USAGE
}

if [[ $# -ne 2 ]]; then
  usage >&2
  exit 2
fi
version=$1
file=$2
if [[ "$file" == /* || "$file" == *..* || "$file" != *.AppImage ]]; then
  echo "the AppImage has to be a path below the repository: $file" >&2
  exit 2
fi

repo=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$repo/tools/ci-dependency-pins.env"
case "$(uname -m)" in
  x86_64)
    terminal_image=$APPIMAGE_UBUNTU_2004_AMD64_IMAGE
    window_image=$APPIMAGE_UBUNTU_2204_AMD64_IMAGE
    ;;
  aarch64)
    terminal_image=$APPIMAGE_UBUNTU_2004_ARM64_IMAGE
    window_image=$APPIMAGE_UBUNTU_2404_ARM64_IMAGE
    ;;
  *)
    echo "there is no AppImage for $(uname -m)" >&2
    exit 1
    ;;
esac

pull() {
  local attempt
  for attempt in 1 2 3; do
    if docker pull "$1"; then
      return
    fi
    echo "docker pull failed (attempt $attempt)." >&2
    sleep 5
  done
  exit 1
}

in_container() {
  local image=$1
  shift
  docker run --rm -e CMAKE_BUILD_PARALLEL_LEVEL -e APPIMAGE_VERSION="$version" -e APPIMAGE_FILE="$file" \
    -e APPIMAGE_SOURCE="${APPIMAGE_SOURCE:-https://github.com/arancormonk/dsd-neo (the revision it was built from is not recorded)}" \
    -v "$repo":/work -w /work "$image" bash "$@"
}

pull "$terminal_image"
pull "$window_image"
in_container "$terminal_image" /work/packaging/appimage/build_terminal.sh
in_container "$window_image" /work/packaging/appimage/build_window.sh
"$repo/packaging/appimage/try_appimage.sh" "$repo/$file" "$terminal_image" "$window_image"
