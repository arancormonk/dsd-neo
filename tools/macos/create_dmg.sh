#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Make the DMG from the signed package's folder, which is the one thing in it, and put the directions to Qt's source
# beside it (<DMG>.qt-source.txt, legal/source-delivery.md).
set -euo pipefail

if [[ $# -ne 3 ]]; then
  echo "Usage: tools/macos/create_dmg.sh <package folder> <build folder> <DMG>" >&2
  exit 2
fi
package=$1
build=$2
dmg=$3
image=$(mktemp -d)
trap 'rm -rf "$image"' EXIT

mkdir -p "$(dirname "$dmg")"
rm -f "$dmg"
cp -a "$package" "$image/"
hdiutil create -fs HFS+ -volname "dsd-neo" -srcfolder "$image" -format UDZO -imagekey zlib-level=9 "$dmg"
cp -f "$build/qt-source/qt-source.txt" "$dmg.qt-source.txt"
