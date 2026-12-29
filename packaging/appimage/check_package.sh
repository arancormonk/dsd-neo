#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Check what is in a finished AppImage, unpacked as its own runtime unpacks it, against the Qt kit, the build tree and
# the component records it comes from. Runs in the container that wrote it; packaging/appimage/try_appimage.sh starts the
# programs on systems without any of these.
set -euo pipefail

if [[ $# -ne 3 ]]; then
  echo "usage: $0 <AppImage> <Qt kit> <terminal program's build tree>" >&2
  exit 2
fi
appimage=$(realpath "$1")
kit=$2
build=$3
repo=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$repo/tools/ci-dependency-pins.env"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
(cd "$work" && "$appimage" --appimage-extract > /dev/null)
root="$work/squashfs-root"
doc="$root/usr/share/doc/dsd-neo"
gui="$root/usr/gui"

python3 "$repo/tools/check_window_package.py" --system linux --root "$root" --plugins "$gui/plugins" \
  --qml "$gui/qml" --core "$gui/lib/libQt6Core.so.6" --kit "$kit" --qt-version "$ANDROID_QT_VERSION"
python3 "$repo/tools/check_release_notices.py" --platform linux --doc-dir "$doc" --build-dir "$build" \
  --index notice-index.txt --binary-tree "$root" \
  --require LICENSE COPYRIGHT THIRD_PARTY.md legal/status.md legal/components.json
cmp "$doc/licenses/Qt-SOURCE.txt" "$appimage.qt-source.txt"

# Nothing of the window's reaches the terminal program: no Qt, and nothing that asks for a newer glibc than 2.31.
newest=$(find "$root/usr/bin/dsd-neo" "$root/usr/lib" -type f -exec objdump -T {} + | grep -oE 'GLIBC_[0-9.]+' |
  sed 's/^GLIBC_//' | sort -uV | tail -n 1)
if [[ "$(printf '%s\n2.31\n' "$newest" | sort -V | tail -n 1)" != 2.31 ]]; then
  echo "ERROR: the terminal program or one of its libraries needs glibc $newest, not 2.31 or older." >&2
  exit 1
fi
if find "$root/usr/lib" "$root/usr/bin" -name '*Qt6*' | grep .; then
  echo "ERROR: Qt is among the terminal program's files." >&2
  exit 1
fi
echo "$(basename "$appimage") holds what it should."
