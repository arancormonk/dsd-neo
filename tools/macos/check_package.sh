#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Check the macOS package's folder, staged and signed or on the mounted DMG, without starting anything in it: what it
# carries of Qt, its notices, its libraries, and how the programs were built.
set -euo pipefail

if [[ $# -ne 3 ]]; then
  echo "Usage: tools/macos/check_package.sh <package folder> <build folder> <Qt kit>" >&2
  exit 2
fi
package=$1
build=$2
kit=$3
: "${VCPKG_TRIPLET_DIR:?}" "${DSD_MACOS_DEPLOYMENT_TARGET:?}"
root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$root/tools/ci-dependency-pins.env"
app="$package/DSD-neo.app"
contents="$app/Contents"

python3 "$root/tools/check_window_package.py" --system macos --root "$package" --plugins "$contents/PlugIns" \
  --qml "$contents/Resources/qml" --core "$contents/Frameworks/QtCore.framework/Versions/A/QtCore" \
  --kit "$kit" --qt-version "$ANDROID_QT_VERSION"

# Both copies of the notices, and a record for every file of code. The general legal files are no component's.
for documents in "$package/share/doc/dsd-neo" "$contents/Resources/doc/dsd-neo"; do
  python3 "$root/tools/check_release_notices.py" --platform macos --doc-dir "$documents" --index notice-index.txt \
    --build-dir "$build" --vcpkg-share "$VCPKG_TRIPLET_DIR/share" \
    --require LICENSE COPYRIGHT THIRD_PARTY.md legal/status.md legal/components.json \
    --binary-dir "$package/bin" "$package/lib" --binary-tree "$app"
done

"$root/tools/check_macos_portable_deps.sh" "$package" "$DSD_MACOS_DEPLOYMENT_TARGET" "$kit"

for libraries in "$package/lib" "$contents/Frameworks"; do
  usb=()
  for name in libairspy librtlsdr; do
    found=$(find "$libraries" -maxdepth 1 -type f -name "$name*.dylib")
    if [[ -z "$found" || "$found" == *$'\n'* ]]; then
      echo "ERROR: $libraries must hold exactly one $name, not: $found" >&2
      exit 1
    fi
    usb+=("--${name#lib}" "$found")
  done
  "$root/tools/check_patched_usb_libs.sh" "${usb[@]}"
done

while IFS= read -r file; do
  "$root/tools/check_release_hardening.sh" "$file" "$build"
done < <(
  echo "$package/bin/dsd-neo"
  echo "$contents/MacOS/dsd-neo-gui"
  find "$package/lib" "$contents/Frameworks" -maxdepth 1 -type f -name '*.dylib'
)
