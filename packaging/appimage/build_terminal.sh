#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# The first of the AppImage's two containers, Ubuntu 20.04 (packaging/appimage/build_appimage.sh): the dependencies built
# from pinned source and the terminal program with its libraries, in usr/bin and usr/lib of the AppDir. Its age is the
# point: what is built here runs on every system with glibc 2.31 or newer.
set -euo pipefail
# shellcheck source=packaging/appimage/container_lib.sh
source /work/packaging/appimage/container_lib.sh

prepare_apt
apt-get install -y --no-install-recommends \
  ca-certificates wget git build-essential ninja-build pkg-config ccache perl python3 \
  libsndfile1-dev libpulse-dev libusb-1.0-0-dev libncurses-dev \
  libcurl4-openssl-dev libexpat1-dev patchelf file \
  libpng-dev libjpeg-dev publicsuffix
install_cmake
use_ccache terminal
/work/packaging/appimage/build_dependencies.sh
use_dependencies

cd /work
build=/work/build/appimage
# Shipped binaries target the baseline CPU. This Ubuntu's libcurl is too old to say where it looks for certificates.
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DDSD_ENABLE_LTO=OFF \
  -DDSD_ENABLE_NATIVE=OFF -DDSD_ENABLE_QT_UI=OFF \
  -DDSD_REQUIRE_RTLSDR=ON -DDSD_REQUIRE_SOAPYSDR=ON -DDSD_REQUIRE_AIRSPY=ON \
  -DDSD_CURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt -DOPENSSL_ROOT_DIR="$DEPS" -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF
cmake --build "$build"
program="$build/apps/dsd-cli/dsd-neo"
"$program" -h > /dev/null
check_linked_usb_libs "$program"
/work/tools/check_release_hardening.sh "$program" "$build"

rm -rf "$OUT"
mkdir -p "$OUT"
cmake --install "$build" --prefix "$APPIMAGE_TREE/usr"

icons="$APPIMAGE_TREE/usr/share/icons/hicolor/256x256/apps"
mkdir -p "$icons" "$APPIMAGE_TREE/apprun-hooks"
cp apps/dsd-gui/dsd-neo.png "$icons/"

# The SoapySDR device modules are the host's. AppRun reads this, so both programs find them.
abi=$(sed -n 's/^#define SOAPY_SDR_ABI_VERSION "\([^"]*\)"/\1/p' "$DEPS/include/SoapySDR/Version.h")
[[ -n "$abi" ]] || die "could not read SoapySDR's ABI version"
sed -e "s/@MULTIARCH@/$(gcc -dumpmachine)/g" -e "s/@ABI@/$abi/g" \
  packaging/appimage/soapy-module-path.sh.in > "$APPIMAGE_TREE/apprun-hooks/10-soapy-module-path.sh"

build_linuxdeploy
deploy "$DEPS/lib" --appdir "$APPIMAGE_TREE" -e "$APPIMAGE_TREE/usr/bin/dsd-neo" -d packaging/appimage/dsd-neo.desktop \
  -i "$icons/dsd-neo.png"
check_bundled_usb_libs "$APPIMAGE_TREE/usr/lib"
python3 tools/appimage_libraries.py collect --program terminal --libraries "$APPIMAGE_TREE/usr/lib" --own "$DEPS" \
  --output "$OUT/terminal.json"
ccache -s
