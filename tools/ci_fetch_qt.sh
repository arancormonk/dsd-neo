#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Install the pinned Qt for one desktop system into a directory: the modules the Qt frontend and
# its tests use, and on Linux the ICU that Qt is built with, from Qt's own archives, each checked
# against its SHA256 in tools/ci-dependency-pins.env before it is unpacked. The kit's root is the
# directory itself.
set -euo pipefail

usage="Usage: tools/ci_fetch_qt.sh <windows|linux-x86_64|linux-arm64|macos> <destination>"
if [[ $# -ne 2 || -z "$2" ]]; then
  echo "$usage" >&2
  exit 2
fi
system=$1
dest=$2
if [[ -e "$dest" ]]; then
  echo "the Qt destination already exists: $dest" >&2
  exit 2
fi

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$root/tools/ci-dependency-pins.env"

id=${ANDROID_QT_VERSION//./}
modules=(qtbase qtdeclarative qtsvg)
icu=""
case "$system" in
  windows)
    pins=QT_WINDOWS
    folder="windows_x86/desktop/qt6_$id/qt6_${id}_msvc2022_64/qt.qt6.$id.win64_msvc2022_64"
    platform=Windows-Windows_11_24H2-MSVC2022-Windows-Windows_11_24H2-X86_64
    ;;
  linux-x86_64)
    pins=QT_LINUX_X86_64
    folder="linux_x64/desktop/qt6_$id/qt6_$id/qt.qt6.$id.linux_gcc_64"
    platform=Linux-RHEL_9_6-GCC-Linux-RHEL_9_6-X86_64
    icu="icu-linux-Rhel8.6-x86_64"
    ;;
  linux-arm64)
    pins=QT_LINUX_ARM64
    folder="linux_arm64/desktop/qt6_$id/qt6_$id/qt.qt6.$id.linux_gcc_arm64"
    platform=Linux-Ubuntu_24_04-GCC-Linux-Ubuntu_24_04-AARCH64
    icu="icu-linux-Debian11.6-arm64"
    ;;
  macos)
    pins=QT_MACOS
    folder="mac_x64/desktop/qt6_$id/qt6_$id/qt.qt6.$id.clang_64"
    platform=MacOS-MacOS_15-Clang-MacOS-MacOS_15-X86_64-ARM64
    ;;
  *)
    echo "unknown system '$system'" >&2
    echo "$usage" >&2
    exit 2
    ;;
esac

build_pin="${pins}_BUILD"
build=${!build_pin}
if [[ "$build" != "$ANDROID_QT_VERSION"-* ]]; then
  echo "$build_pin ($build) is not a build of Qt $ANDROID_QT_VERSION." >&2
  exit 1
fi
base="https://download.qt.io/online/qtsdkrepository/$folder/$build"

# Unpacked beside the destination and moved there whole, so a failure leaves no half-installed kit.
mkdir -p "$(dirname -- "$dest")"
work=$(mktemp -d "$dest.XXXXXX")
work=$(CDPATH='' cd -- "$work" && pwd)
trap 'rm -rf "$work"' EXIT
install_archive() {
  local part=$1 archive=$2 into=$3 pin
  # Not ${part^^}: macOS runs this with its bash 3.2.
  pin="${pins}_$(tr '[:lower:]' '[:upper:]' <<< "$part")_SHA256"
  "$root/tools/fetch-pinned-file.sh" "$base$archive.7z" "${!pin}" "$work/$part.7z"
  # CMake's unpacker, not 7z: since 25.01 that refuses a link to another link, as Qt's Linux libraries have.
  mkdir -p "$into"
  (cd "$into" && cmake -E tar xf "$work/$part.7z")
}
for module in "${modules[@]}"; do
  install_archive "$module" "$module-$platform" "$work/kit"
done
if [[ -n "$icu" ]]; then
  # Qt's installer unpacks this one into the kit's library folder: it holds the libraries alone.
  install_archive icu "$icu" "$work/kit/lib"
fi
test -f "$work/kit/lib/cmake/Qt6/Qt6Config.cmake"
mv "$work/kit" "$dest"
