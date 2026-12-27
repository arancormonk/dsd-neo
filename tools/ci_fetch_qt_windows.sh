#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Install the pinned Qt for Windows (MSVC 2022, x64) into a directory: the modules the Qt
# frontend and its tests use, from Qt's own archives, each checked against its SHA256 in
# tools/ci-dependency-pins.env before it is unpacked. The kit's root is the directory itself.
set -euo pipefail

if [[ $# -ne 1 || -z "$1" ]]; then
  echo "Usage: tools/ci_fetch_qt_windows.sh <destination>" >&2
  exit 2
fi
dest=$1
if [[ -e "$dest" ]]; then
  echo "the Qt destination already exists: $dest" >&2
  exit 2
fi

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$root/tools/ci-dependency-pins.env"

if [[ "$QT_WINDOWS_BUILD" != "$ANDROID_QT_VERSION"-* ]]; then
  echo "QT_WINDOWS_BUILD ($QT_WINDOWS_BUILD) is not a build of Qt $ANDROID_QT_VERSION." >&2
  exit 1
fi

id=${ANDROID_QT_VERSION//./}
base="https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_$id"
base="$base/qt6_${id}_msvc2022_64/qt.qt6.$id.win64_msvc2022_64"
platform=Windows-Windows_11_24H2-MSVC2022-Windows-Windows_11_24H2-X86_64

# Unpacked beside the destination and moved there whole, so a failure leaves no half-installed kit.
mkdir -p "$(dirname -- "$dest")"
work=$(mktemp -d "$dest.XXXXXX")
trap 'rm -rf "$work"' EXIT
for module in qtbase qtdeclarative qtsvg; do
  pin="QT_WINDOWS_${module^^}_SHA256"
  "$root/tools/fetch-pinned-file.sh" "$base/$QT_WINDOWS_BUILD$module-$platform.7z" "${!pin}" "$work/$module.7z"
  7z x -y -bso0 -bsp0 -o"$work/kit" "$work/$module.7z"
done
test -f "$work/kit/lib/cmake/Qt6/Qt6Config.cmake"
mv "$work/kit" "$dest"
