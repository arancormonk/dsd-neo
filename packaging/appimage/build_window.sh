#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# The second of the AppImage's two containers (packaging/appimage/build_appimage.sh): the desktop window with its Qt and
# its other libraries, in usr/gui of the AppDir that build_terminal.sh left, then the notices and the AppImage itself.
# Ubuntu 22.04 on x86_64 and 24.04 on aarch64, the oldest that each of Qt's own builds runs on.
#
#   APPIMAGE_VERSION, APPIMAGE_FILE  the version and the file to write, below /work
#   APPIMAGE_SOURCE                  where dsd-neo's source for this package is
set -euo pipefail
# shellcheck source=packaging/appimage/container_lib.sh
source /work/packaging/appimage/container_lib.sh
: "${APPIMAGE_VERSION:?}" "${APPIMAGE_FILE:?}" "${APPIMAGE_SOURCE:?}"

prepare_apt
# In turn: to build with, what dsd-neo links, linuxdeploy, appimagetool, and what Qt's libraries load, which usr/gui/lib
# gets from here or the system it runs on has.
apt-get install -y --no-install-recommends \
  ca-certificates wget git build-essential ninja-build pkg-config ccache python3 patchelf file libgl-dev libegl-dev \
  libsndfile1-dev libpulse-dev libusb-1.0-0-dev libncurses-dev libcurl4-openssl-dev libexpat1-dev \
  libpng-dev libjpeg-dev publicsuffix \
  libglib2.0-dev libgpgme-dev libgcrypt20-dev squashfs-tools desktop-file-utils zsync \
  libx11-xcb1 libfontconfig1 libfreetype6 libsm6 libice6 libdbus-1-3 libgssapi-krb5-2 libxkbcommon-x11-0 \
  libxcb-cursor0 libxcb-glx0 libxcb-icccm4 libxcb-image0 libxcb-keysyms1 libxcb-randr0 libxcb-render-util0 \
  libxcb-shape0 libxcb-sync1 libxcb-xfixes0 libxcb-xkb1 libwayland-client0 libwayland-cursor0 libwayland-egl1
install_cmake
use_ccache window
use_dependencies

kit="/work/.deps/$(/work/packaging/appimage/qt_kit.sh "$arch")"
if [[ ! -d "$kit" ]]; then
  /work/tools/ci_fetch_qt.sh "$(/work/packaging/appimage/qt_kit.sh "$arch" system)" "$kit"
fi

cd /work
build=/work/build/appimage-window
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DDSD_ENABLE_LTO=OFF \
  -DDSD_ENABLE_NATIVE=OFF -DDSD_ENABLE_QT_UI=ON -DCMAKE_PREFIX_PATH="$kit;$DEPS" \
  -DDSD_REQUIRE_RTLSDR=ON -DDSD_REQUIRE_SOAPYSDR=ON -DDSD_REQUIRE_AIRSPY=ON \
  -DOPENSSL_ROOT_DIR="$DEPS" -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF
cmake --build "$build" --target dsd-neo-gui
program="$build/apps/dsd-gui/dsd-neo-gui"
check_linked_usb_libs "$program"
/work/tools/check_release_hardening.sh "$program" "$build"

# linuxdeploy fills usr/bin and usr/lib of a folder, so the window gets one to itself, and only what is in its usr/
# moves on. The plugins and QML modules are the ones the package check asks for.
stage="$OUT/window"
rm -rf "$stage" "$APPIMAGE_TREE/usr/gui" "$OUT/window.json"
mkdir -p "$stage/usr/bin"
cp "$program" "$stage/usr/bin/"
python3 tools/appimage_qt_parts.py --kit "$kit" --to "$stage/usr"
printf '[Paths]\nPrefix = ..\nPlugins = plugins\nQmlImports = qml\n' > "$stage/usr/bin/qt.conf"
build_linuxdeploy
mapfile -t parts < <(find "$stage/usr/plugins" "$stage/usr/qml" -type f -name '*.so' -printf '--deploy-deps-only=%p\n')
# In this mode it leaves out the AppDir's root files, which are there already. Not every desktop has the libraries of the
# X session protocol, which the exclude list leaves to the system and Qt's XCB library loads on aarch64: named here, they
# are bundled, and removed again below where nothing asks for them.
system_libraries="/usr/lib/$(gcc -dumpmachine)"
LINUXDEPLOY_PLUGIN_MODE=1 deploy "$kit/lib" --appdir "$stage" -e "$stage/usr/bin/dsd-neo-gui" \
  --library="$system_libraries/libSM.so.6" --library="$system_libraries/libICE.so.6" "${parts[@]}"
python3 tools/appimage_libraries.py prune --root "$stage/usr" --libraries "$stage/usr/lib"
# linuxdeploy and Qt write DT_RUNPATH, which the loader reads after LD_LIBRARY_PATH: another Qt in that would be loaded
# instead. DT_RPATH goes before it.
while IFS= read -r file; do
  path=$(patchelf --print-rpath "$file")
  [[ -n "$path" ]] || die "$file has no library path"
  patchelf --force-rpath --set-rpath "$path" "$file"
done < <(find "$stage/usr" -type f \( -name '*.so*' -o -name dsd-neo-gui \))
check_bundled_usb_libs "$stage/usr/lib"
# Both from the one pinned OpenSSL: a libssl of the system's would meet the libcrypto of the package.
bundled_lib "$stage/usr/lib" libssl
bundled_lib "$stage/usr/lib" libcrypto
python3 tools/appimage_libraries.py collect --program window --libraries "$stage/usr/lib" --own "$DEPS" \
  --own "$kit/lib" --output "$OUT/window.json"
mkdir "$APPIMAGE_TREE/usr/gui"
mv "$stage/usr/bin" "$stage/usr/lib" "$stage/usr/plugins" "$stage/usr/qml" "$APPIMAGE_TREE/usr/gui/"

# The newest glibc that anything of the window asks for: what its start needs of a system.
glibc=$(find "$APPIMAGE_TREE/usr/gui" -type f \( -name '*.so*' -o -name dsd-neo-gui \) -exec objdump -T {} + |
  grep -oE 'GLIBC_[0-9.]+' | sed 's/^GLIBC_//' | sort -uV | tail -n 1)
[[ "$glibc" =~ ^2\.[0-9]+$ ]] || die "could not tell which glibc the window needs"
# What README.md and README-linux.txt promise. This Ubuntu can have a newer one.
case "$arch" in
  x86_64) promised=35 ;;
  aarch64) promised=38 ;;
esac
((${glibc#2.} <= promised)) || die "the window needs glibc $glibc, not 2.$promised or older"
sed "s/@GLIBC_MINOR@/${glibc#2.}/" packaging/appimage/dsd-neo-gui.sh.in > "$APPIMAGE_TREE/usr/bin/dsd-neo-gui"
chmod 0755 "$APPIMAGE_TREE/usr/bin/dsd-neo-gui"

# The notices: those each component's record names, and each Ubuntu package's own text.
terminal_build=/work/build/appimage
doc="$APPIMAGE_TREE/usr/share/doc/dsd-neo"
written="$terminal_build/appimage-notices"
rm -rf "$written" "$doc/licenses/ubuntu" "$doc/notice-index.txt"
mkdir -p "$written"
python3 tools/appimage_libraries.py notices --collected "$OUT/terminal.json" --collected "$OUT/window.json" \
  --doc-dir "$doc" --overview "$written/Ubuntu-libraries.txt" --sources "$OUT/sources.json" \
  --further-sources packaging/appimage/runtime-sources.json
python3 tools/qt_source_directions.py directions --qt-version "$ANDROID_QT_VERSION" --qt-kit "$kit" --system linux \
  --package "$(basename "$APPIMAGE_FILE")" --dsd-source "$APPIMAGE_SOURCE" --other-sources "$OUT/sources.json" \
  --output "$written/Qt-SOURCE.txt"
cmake -DPLATFORM=linux -DREPO_DIR=/work -DBUILD_DIR="$terminal_build" -DDOC_DIR="$doc" \
  -P cmake/stage_release_notices.cmake
python3 tools/write_notice_index.py "$doc"

# The runtime the AppImage starts with. Without a file, appimagetool downloads the current one unchecked.
runtimePin="APPIMAGE_RUNTIME_${arch^^}_SHA256"
/work/tools/fetch-pinned-file.sh "https://github.com/AppImage/type2-runtime/releases/download/continuous/runtime-$arch" "${!runtimePin}" /tmp/appimage-runtime
build_helper appimagetool https://github.com/AppImage/appimagetool.git "$APPIMAGETOOL_SHA"
file="/work/$APPIMAGE_FILE"
mkdir -p "$(dirname "$file")"
rm -f "$file"
ARCH="$arch" VERSION="$APPIMAGE_VERSION" \
  appimagetool --runtime-file /tmp/appimage-runtime "$APPIMAGE_TREE" "$file"
cp "$written/Qt-SOURCE.txt" "$file.qt-source.txt"

/work/packaging/appimage/check_package.sh "$file" "$kit" "$terminal_build" /tmp/appimage-runtime \
  "$OUT/terminal.json" "$OUT/window.json"
ccache -s
