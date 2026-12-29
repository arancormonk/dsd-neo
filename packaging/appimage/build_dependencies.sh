#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Build the libraries dsd-neo's AppImage takes from pinned source rather than from Ubuntu, in the terminal program's
# container (build_terminal.sh). Both programs use these builds: they run on every system either one does.
set -euo pipefail
# shellcheck source=packaging/appimage/container_lib.sh
source /work/packaging/appimage/container_lib.sh

manifest=$(/work/packaging/appimage/dependency_manifest.sh "$arch")
if [[ -f "$DEPS/.manifest" && "$(< "$DEPS/.manifest")" == "$manifest" ]]; then
  echo "The dependencies in $DEPS are current."
  exit 0
fi
rm -rf "$DEPS"
mkdir -p "$DEPS"
use_dependencies

# logged LOG COMMAND...: OpenSSL's steps print too much to keep unless one fails.
logged() {
  local log="$1"
  shift
  if ! "$@" > "$log" 2>&1; then
    tail -200 "$log" >&2
    exit 1
  fi
}

build_openssl() {
  /work/tools/fetch-pinned-git.sh https://github.com/openssl/openssl.git "$OPENSSL_SHA" /tmp/openssl
  (
    cd /tmp/openssl
    logged /tmp/openssl-configure.log ./Configure "linux-$arch" shared no-tests --prefix="$DEPS" --openssldir="$DEPS/ssl"
    logged /tmp/openssl-build.log make -s -j"${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"
    logged /tmp/openssl-install.log make -s install_sw
  )
}

# build_dep REPOSITORY COMMIT PATCHES [CMAKE_OPTION...]: PATCHES names dsd-neo's patch series for the library
# (tools/usb_dependency_patches.sh), or is empty.
build_dep() {
  local repo="$1" commit="$2" patches="$3" source
  shift 3
  source="/tmp/${repo##*/}"
  /work/tools/fetch-pinned-git.sh "$repo" "$commit" "$source"
  if [[ -n "$patches" ]]; then
    /work/tools/usb_dependency_patches.sh apply "$patches" "$source"
  fi
  cmake -S "$source" -B "$source/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON -DCMAKE_INSTALL_PREFIX="$DEPS" "$@"
  cmake --build "$source/build"
  cmake --install "$source/build"
}

# SoapySDR looks for the host's device modules below this folder, not below where it was built.
soapy_root=/usr
build_openssl
build_dep https://github.com/arancormonk/mbelib-neo "$MBELIB_NEO_SHA" "" -DMBELIB_ENABLE_NATIVE=OFF
build_dep https://github.com/arancormonk/codec2 "$CODEC2_SHA" ""
build_dep https://github.com/arancormonk/rtl-sdr "$RTL_SDR_SHA" librtlsdr -DDETACH_KERNEL_DRIVER=ON
build_dep https://github.com/airspy/airspyone_host "$AIRSPY_SHA" libairspy -DINSTALL_UDEV_RULES=OFF \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5
build_dep https://github.com/pothosware/SoapySDR "$SOAPY_SDR_SHA" "" -DENABLE_APPS=OFF -DENABLE_TESTS=OFF \
  -DENABLE_DOCS=OFF -DENABLE_PYTHON=OFF -DENABLE_PYTHON3=OFF -DSOAPY_SDR_ROOT="$soapy_root" \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5
grep -Fq "return \"$soapy_root\";" /tmp/SoapySDR/build/lib/Modules.cpp ||
  die "SoapySDR's generated module loader does not use the root $soapy_root"

printf '%s\n' "$manifest" > "$DEPS/.manifest"
