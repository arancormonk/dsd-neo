#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Start an AppImage the way its users do, in clean containers that hold nothing of the build: the first image has too
# old a glibc for the window, so only the terminal program can run there; on every further one the window has to open,
# under X11 and under Wayland. Any Debian, Ubuntu, Fedora or openSUSE image will do (packaging/appimage/try_in_container.sh).
set -euo pipefail

if [[ $# -lt 2 ]]; then
  echo "usage: $0 <AppImage> <image without a window> [<image with one>...]" >&2
  exit 2
fi
appimage=$(realpath "$1")
repo=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
shift

try() {
  echo "== $(basename "$appimage") on $1: $2"
  docker run --rm -v "$appimage":/dsd-neo.AppImage:ro -v "$repo/packaging/appimage":/try:ro \
    -v "$repo/tools/ci_apt_update.sh":/apt_update.sh:ro "$1" bash /try/try_in_container.sh "$2"
}
try "$1" terminal
shift
for image in "$@"; do
  try "$image" window
done
