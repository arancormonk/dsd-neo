#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Print what the AppImage's dependencies are built from, one name=value a line. The build keeps it beside them
# (.deps/appimage-<arch>/.manifest) and builds them again when it changes; a workflow keys its cache by its digest.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$root/tools/ci-dependency-pins.env"

case "${1:-}" in
  x86_64)
    image=$APPIMAGE_UBUNTU_2004_AMD64_IMAGE
    cmake=$CMAKE_LINUX_X86_64_SHA256
    ;;
  aarch64)
    image=$APPIMAGE_UBUNTU_2004_ARM64_IMAGE
    cmake=$CMAKE_LINUX_AARCH64_SHA256
    ;;
  *)
    echo "usage: $0 <x86_64|aarch64>" >&2
    exit 2
    ;;
esac

# macOS, where the tests run this too, has shasum.
digest_of() {
  if command -v sha256sum > /dev/null 2>&1; then
    sha256sum "$1" | cut -d' ' -f1
  else
    shasum -a 256 "$1" | cut -d' ' -f1
  fi
}
airspy_patches=$("$root/tools/usb_dependency_patches.sh" digest libairspy)
rtlsdr_patches=$("$root/tools/usb_dependency_patches.sh" digest librtlsdr)
recipe=$(digest_of "$root/packaging/appimage/build_dependencies.sh")
cat << MANIFEST
image_ref=$image
cmake_sha=$cmake
openssl_sha=$OPENSSL_SHA
mbe_sha=$MBELIB_NEO_SHA
codec2_sha=$CODEC2_SHA
rtlsdr_sha=$RTL_SDR_SHA
rtlsdr_patches=$rtlsdr_patches
airspy_sha=$AIRSPY_SHA
airspy_patches=$airspy_patches
soapy_sdr_sha=$SOAPY_SDR_SHA
recipe=$recipe
MANIFEST
