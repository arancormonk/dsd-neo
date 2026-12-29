#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sign the macOS package's folder after its last change, ad hoc: Apple silicon runs nothing unsigned, and the project has
# no Apple developer certificate. From the inside out, since what holds other code signs over their signatures.
set -euo pipefail

if [[ $# -ne 1 ]]; then
  echo "Usage: tools/macos/sign_package.sh <package folder>" >&2
  exit 2
fi
stage=$1
contents="$stage/DSD-neo.app/Contents"

sign_libraries() {
  local library
  while IFS= read -r library; do
    codesign --force --sign - "$library"
  done < <(find "$@" -type f -name '*.dylib')
}

sign_libraries "$stage/lib"
codesign --force --sign - "$stage/bin/dsd-neo"

sign_libraries "$contents/Frameworks" "$contents/PlugIns"
for framework in "$contents"/Frameworks/*.framework; do
  codesign --force --sign - "$framework"
done
codesign --force --sign - "$stage/DSD-neo.app"
codesign --verify --deep --strict --verbose=2 "$stage/DSD-neo.app"
