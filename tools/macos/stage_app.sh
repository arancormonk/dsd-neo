#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Make DSD-neo.app, the desktop window, in the macOS package's folder, and bin/dsd-neo-gui, by which the dsd-neo there
# starts it. The app needs nothing outside itself: it has its own copy of the libraries and of the notices already staged
# in the folder. Called by stage_package.sh, with its environment.
set -euo pipefail

if [[ $# -ne 3 ]]; then
  echo "Usage: tools/macos/stage_app.sh <build folder> <package folder> <Qt kit>" >&2
  exit 2
fi
build=$1
stage=$(cd "$2" && pwd)
kit=$3
: "${VCPKG_TRIPLET_DIR:?}" "${DEPS_PREFIX:?}" "${DSD_MACOS_DEPLOYMENT_TARGET:?}"
root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
app="$stage/DSD-neo.app"
contents="$app/Contents"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

rm -rf "$app"
mkdir -p "$contents/MacOS" "$contents/Frameworks" "$contents/PlugIns/platforms" "$contents/Resources/doc"
cp -f "$build/apps/dsd-gui/dsd-neo-gui" "$contents/MacOS/"
cp -R "$stage/share/doc/dsd-neo" "$contents/Resources/doc/"

# The oldest macOS is that of the program and its libraries. Qt's own is older (check_macos_portable_deps.sh).
version=$(sed -n 's/^CMAKE_PROJECT_VERSION:STATIC=//p' "$build/CMakeCache.txt")
if [[ ! "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "ERROR: $build/CMakeCache.txt names no project version: '$version'" >&2
  exit 1
fi
sed -e "s/@VERSION@/$version/" -e "s/@MINIMUM_MACOS@/$DSD_MACOS_DEPLOYMENT_TARGET/" \
  "$root/packaging/macos/Info.plist.in" > "$contents/Info.plist"

# Every size macOS asks for up to that of the picture, each also as the double of the one below.
icon="$root/apps/dsd-gui/dsd-neo.png"
mkdir "$work/dsd-neo.iconset"
for size in 16 32 128; do
  sips -z "$size" "$size" "$icon" --out "$work/dsd-neo.iconset/icon_${size}x${size}.png" > /dev/null
  sips -z "$((size * 2))" "$((size * 2))" "$icon" --out "$work/dsd-neo.iconset/icon_${size}x${size}@2x.png" > /dev/null
done
cp -f "$icon" "$work/dsd-neo.iconset/icon_256x256.png"
iconutil --convert icns --output "$contents/Resources/dsd-neo.icns" "$work/dsd-neo.iconset"

"$root/tools/macos/bundle_libraries.sh" --leave-qt "$contents/MacOS/dsd-neo-gui" "$contents/Frameworks" \
  "@executable_path/../Frameworks" "$VCPKG_TRIPLET_DIR/lib" "$DEPS_PREFIX/lib"

# macdeployqt brings the frameworks and QML modules. Its own choice of plugins would add Qt Widgets, database drivers and
# picture formats the window does not use, so the one it needs is put here first and -no-plugins leaves out the rest.
# With them goes the qt.conf that tells Qt where its parts are.
cp -f "$kit/plugins/platforms/libqcocoa.dylib" "$contents/PlugIns/platforms/"
printf '[Paths]\nPlugins = PlugIns\nQmlImports = Resources/qml\n' > "$contents/Resources/qt.conf"
# It reports what it could not do and still ends with success.
"$kit/bin/macdeployqt" "$app" -no-plugins -no-codesign "-qmldir=$root/src/ui/qt/qml" 2>&1 | tee "$work/macdeployqt.log"
if grep -q 'ERROR' "$work/macdeployqt.log"; then
  echo "ERROR: macdeployqt did not finish" >&2
  exit 1
fi

# Qt's files are for both processors. The rest of the package is for Apple silicon alone, so half of them is of no use.
while IFS= read -r file; do
  processors=$(lipo -archs "$file" | awk '{ $1 = $1; print }') # without the space at its end
  case " $processors " in
    " arm64 ") ;;
    *" arm64 "*)
      lipo "$file" -thin arm64 -output "$work/thin"
      cat "$work/thin" > "$file"
      ;;
    *)
      echo "ERROR: $file is for $processors, not for arm64" >&2
      exit 1
      ;;
  esac
done < <(find "$contents/Frameworks" "$contents/PlugIns" -type f \( -name '*.dylib' -o -path '*.framework/Versions/*/Qt*' \))

# In the kit a plugin finds Qt by a path that leads out of the app from here.
while IFS= read -r file; do
  while IFS= read -r rpath; do
    install_name_tool -delete_rpath "$rpath" "$file"
  done < <(otool -l "$file" | awk '/cmd LC_RPATH/ { r = 1; next } r && /^[[:space:]]*path / { print $2; r = 0 }')
  install_name_tool -add_rpath "@loader_path/../../Frameworks" "$file"
done < <(find "$contents/PlugIns" -mindepth 2 -maxdepth 2 -type f -name '*.dylib')

cp -f "$root/packaging/macos/dsd-neo-gui.sh" "$stage/bin/dsd-neo-gui"
chmod +x "$stage/bin/dsd-neo-gui"
