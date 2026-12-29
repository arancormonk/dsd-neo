#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Stage the folder the macOS DMG holds from a finished build: the terminal program with its libraries, terminal
# database and notices, and DSD-neo.app, the desktop window (tools/macos/stage_app.sh). Unsigned: sign_package.sh is next.
#
# VCPKG_TRIPLET_DIR and DEPS_PREFIX are the trees the libraries come from, DSD_MACOS_DEPLOYMENT_TARGET the macOS they
# are built for, DSD_MACOS_INFOCMP the infocmp of the bundled ncurses.
set -euo pipefail

if [[ $# -ne 4 ]]; then
  echo "Usage: tools/macos/stage_package.sh <build folder> <package folder> <Qt kit> <DMG file name>" >&2
  exit 2
fi
build=$(cd "$1" && pwd)
stage=$2
kit=$3
dmg_name=$4
: "${VCPKG_TRIPLET_DIR:?}" "${DEPS_PREFIX:?}" "${DSD_MACOS_DEPLOYMENT_TARGET:?}" "${DSD_MACOS_INFOCMP:?}"
root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$root/tools/ci-dependency-pins.env"

rm -rf "$stage"
mkdir -p "$stage/bin" "$stage/lib" "$stage/share/terminfo"
stage=$(cd "$stage" && pwd)
cp -f "$build/apps/dsd-cli/dsd-neo" "$stage/bin/"
cp -f "$root/packaging/macos/README-macos.txt" "$root/packaging/macos/dsd-neo.sh" "$stage/"
chmod +x "$stage/dsd-neo.sh"

# The bundled ncurses reads its terminal database at runtime. The database is data rather than a dylib, so
# bundle_libraries.sh does not find it. vcpkg-ports/ncurses installs it from the same ncurses source, in the hexadecimal
# layout macOS uses.
terminfo="$VCPKG_TRIPLET_DIR/share/ncurses/terminfo"
if [[ ! -d "$terminfo" ]]; then
  echo "ERROR: vcpkg's ncurses installed no terminfo database at $terminfo" >&2
  exit 1
fi
cp -a "$terminfo"/. "$stage/share/terminfo"/
# -A reads only the staged database, with no fallback to macOS's own.
for term in xterm-256color tmux-256color; do
  if ! "$DSD_MACOS_INFOCMP" -A "$stage/share/terminfo" "$term" > /dev/null; then
    echo "ERROR: the staged terminfo database has no readable $term entry" >&2
    exit 1
  fi
done

# Where the source code of the bundled Qt is, for the package and, by the same text, beside the DMG.
revision=${GITHUB_SHA:-$(git -C "$root" rev-parse HEAD)}
mkdir -p "$build/qt-source"
python3 "$root/tools/qt_source_directions.py" directions --qt-version "$ANDROID_QT_VERSION" --qt-kit "$kit" \
  --system macos --package "$dmg_name" \
  --dsd-source "https://github.com/${GITHUB_REPOSITORY:-arancormonk/dsd-neo}/tree/$revision" \
  --output "$build/qt-source/qt-source.txt"

# The notices of every component the DMG carries, as each record's macos_release map in legal/components.json names
# them: repository files, the build tree's PFFFT and TETRA_crypto notices and Qt source directions, and the copyright
# file each vcpkg port installs. The app has its own copy, since it can be moved alone.
documents="$stage/share/doc/dsd-neo"
cmake --install "$build" --prefix "$stage" --component legal
mkdir -p "$documents/licenses"
cp -f "$root/LICENSE" "$root/COPYRIGHT" "$root/THIRD_PARTY.md" "$documents/"
cmake -DPLATFORM=macos -DREPO_DIR="$root" -DBUILD_DIR="$build" -DDOC_DIR="$documents" \
  -DVCPKG_SHARE_DIR="$VCPKG_TRIPLET_DIR/share" -P "$root/cmake/stage_release_notices.cmake"
python3 "$root/tools/write_notice_index.py" "$documents"

"$root/tools/macos/bundle_libraries.sh" "$stage/bin/dsd-neo" "$stage/lib" "@executable_path/../lib" \
  "$VCPKG_TRIPLET_DIR/lib" "$DEPS_PREFIX/lib"
find "$stage/lib" -maxdepth 1 -type f -name '*.dylib' -exec basename {} \; | sort -f > "$stage/dylibs-manifest.txt"

"$root/tools/macos/stage_app.sh" "$build" "$stage" "$kit"
