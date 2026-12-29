# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# What the two containers of packaging/appimage/build_appimage.sh share. Sourced, never run.
# Both see the repository at /work, and run as root.

# shellcheck source=tools/ci-dependency-pins.env
source /work/tools/ci-dependency-pins.env

arch=$(uname -m)
case "$arch" in
  x86_64 | aarch64) ;;
  *)
    echo "Unsupported arch: $arch" >&2
    exit 1
    ;;
esac

# The dependencies, built once in the terminal program's container and used by both programs.
DEPS="/work/.deps/appimage-$arch"
# Everything the two containers make: the AppDir, the build trees' side files, the notices.
OUT=/work/build/appimage-package
export APPIMAGE_TREE="$OUT/AppDir"
export CCACHE_BASEDIR=/work CCACHE_NOHASHDIR=true CCACHE_SLOPPINESS=time_macros
export DEBIAN_FRONTEND=noninteractive

die() {
  echo "ERROR: $*" >&2
  exit 1
}

# Bring the pinned image up to date, so that no library comes from it in an older version than from the archive, and
# get the lists of source packages, from which tools/appimage_libraries.py names the source files.
prepare_apt() {
  if [[ -f /etc/apt/sources.list.d/ubuntu.sources ]]; then
    sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
  else
    sed -i -E 's|^# (deb-src http://[a-z]+\.ubuntu\.com/)|\1|' /etc/apt/sources.list
  fi
  /work/tools/ci_apt_update.sh
  apt-get dist-upgrade -y --no-install-recommends
}

# Newer than either Ubuntu has.
install_cmake() {
  local url sha
  case "$arch" in
    x86_64)
      url=https://github.com/Kitware/CMake/releases/download/v4.4.5/cmake-4.4.5-linux-x86_64.sh
      sha="$CMAKE_LINUX_X86_64_SHA256"
      ;;
    aarch64)
      url=https://github.com/Kitware/CMake/releases/download/v4.4.5/cmake-4.4.5-linux-aarch64.sh
      sha="$CMAKE_LINUX_AARCH64_SHA256"
      ;;
  esac
  wget -qO /tmp/cmake.sh "$url"
  printf "%s  /tmp/cmake.sh\n" "$sha" | sha256sum -c -
  chmod +x /tmp/cmake.sh
  /tmp/cmake.sh --skip-license --prefix=/usr/local
  cmake --version
}

# use_ccache NAME: a cache of its own for each container, whose ccache versions keep different files.
use_ccache() {
  export CCACHE_DIR="/work/.ccache/appimage-$arch/$1"
  mkdir -p "$CCACHE_DIR"
  export CC="ccache gcc" CXX="ccache g++"
  ccache --version
  ccache --zero-stats
  ccache --set-config=max_size=1G
  ccache --set-config=compression=true
}

# Let the builds find the dependencies. No library path: the container's own programs would load this OpenSSL, which has
# no certificates.
use_dependencies() {
  export PKG_CONFIG_PATH="$DEPS/lib/pkgconfig:$DEPS/lib64/pkgconfig:${PKG_CONFIG_PATH:-}"
  export CMAKE_PREFIX_PATH="$DEPS:${CMAKE_PREFIX_PATH:-}"
}

# build_helper NAME REPOSITORY COMMIT [CMAKE_OPTION...]: configure a packaging tool from its pinned source in
# /tmp/NAME. Plain compilers: these projects have nested CMake runs of their own, which ccache's name confuses.
build_helper() {
  local name="$1" repo="$2" commit="$3"
  shift 3
  echo "Building $name from pinned source..."
  /work/tools/fetch-pinned-git.sh "$repo" "$commit" "/tmp/$name"
  git -C "/tmp/$name" submodule update --init --recursive
  if [[ "$name" == linuxdeploy ]]; then
    /work/tools/ci_pin_linuxdeploy_excludelist.sh /tmp/linuxdeploy
  fi
  # linuxdeploy declares CMake minimums that CMake 4 rejects.
  CC=gcc CXX=g++ cmake -S "/tmp/$name" -B "/tmp/$name/build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "$@"
  cmake --build "/tmp/$name/build" --target "$name"
  install -m0755 "$(find "/tmp/$name/build" -maxdepth 3 -type f -name "$name" -perm -u+x)" "/usr/local/bin/$name"
}

build_linuxdeploy() {
  # One header, for which apt would install OpenCV and what that needs.
  (cd /tmp && apt-get download cimg-dev && dpkg-deb --extract cimg-dev_*.deb /)
  build_helper linuxdeploy https://github.com/linuxdeploy/linuxdeploy.git "$LINUXDEPLOY_SHA" \
    -DBUILD_TESTING=OFF -DBUILD_TESTS=OFF -DENABLE_UNIT_TESTS=OFF -DENABLE_TESTS=OFF -DLINUXDEPLOY_BUILD_TESTS=OFF
}

# deploy FOLDER LINUXDEPLOY_OPTION...: copy the libraries that the programs of an AppDir load into it. They are looked for
# among the dependencies and in FOLDER before the system's own.
deploy() {
  local folder="$1"
  shift
  # Each library's copyright text goes into the package's own notices instead (tools/appimage_libraries.py).
  LD_LIBRARY_PATH="$DEPS/lib:$DEPS/lib64:$folder" DISABLE_COPYRIGHT_FILES_DEPLOYMENT=1 linuxdeploy "$@"
}

# linked_lib PROGRAM NAME: the library NAME that PROGRAM loads, which has to be the one built here.
linked_lib() {
  local path
  path=$(ldd "$1" | awk -v name="$2" 'index($1, name ".so") == 1 { print $3; exit }')
  [[ "$path" == "$DEPS"/* ]] || die "$1 loads $2 from \"$path\", not from $DEPS"
  echo "$path"
}

# bundled_lib FOLDER NAME: the one library NAME in FOLDER.
bundled_lib() {
  local found
  found=$(find "$1" -maxdepth 1 -type f -name "$2.so*")
  [[ -n "$found" && "$(wc -l <<< "$found")" -eq 1 ]] || die "$1 must hold exactly one $2, not: $found"
  echo "$found"
}

# The libairspy and librtlsdr that a program was built with, and those in the folder it is deployed to, are the patched
# builds.
check_linked_usb_libs() {
  local airspy rtlsdr
  airspy=$(linked_lib "$1" libairspy)
  rtlsdr=$(linked_lib "$1" librtlsdr)
  /work/tools/check_patched_usb_libs.sh --airspy "$airspy" --rtlsdr "$rtlsdr"
}
check_bundled_usb_libs() {
  local airspy rtlsdr
  airspy=$(bundled_lib "$1" libairspy)
  rtlsdr=$(bundled_lib "$1" librtlsdr)
  /work/tools/check_patched_usb_libs.sh --airspy "$airspy" --rtlsdr "$rtlsdr"
}
