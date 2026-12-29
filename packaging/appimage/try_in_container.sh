#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Run by packaging/appimage/try_appimage.sh in a clean container: start /dsd-neo.AppImage in each way a user can. With
# "terminal" the system is too old for the window, with "window" it has to open.
set -euo pipefail
mode=$1

# What the AppImage leaves to the system: a desktop has these, a bare container has not. For "window" also a display
# server of each kind, and what draws without a graphics card.
install_system() {
  local packages
  # libX11-xcb is a part of libX11, in a package of its own on some systems.
  if command -v dnf > /dev/null; then
    packages=(libusb1 expat libgpg-error gmp libxcb libX11 util-linux shadow-utils)
    if [[ "$mode" == window ]]; then
      packages+=(fontconfig freetype libX11-xcb libwayland-client libglvnd-egl libglvnd-glx libglvnd-opengl
        mesa-dri-drivers mesa-libGL mesa-libEGL xorg-x11-server-Xvfb weston xwininfo procps-ng dejavu-sans-fonts)
    fi
    dnf install -y --setopt=install_weak_deps=False "${packages[@]}"
  elif command -v zypper > /dev/null; then
    packages=(libusb-1_0-0 libexpat1 libgpg-error0 libgmp10 libcom_err2 libxcb1 libX11-6 util-linux shadow gawk)
    if [[ "$mode" == window ]]; then
      packages+=(fontconfig libfreetype6 libX11-xcb1 libwayland-client0 libglvnd Mesa-dri Mesa-libGL1 Mesa-libEGL1
        xorg-x11-server-Xvfb weston xwininfo procps dejavu-fonts)
    fi
    zypper --non-interactive install --no-recommends "${packages[@]}"
  else
    packages=(libusb-1.0-0 libexpat1 libgpg-error0 libgmp10 libxcb1 libx11-6)
    if [[ "$mode" == window ]]; then
      packages+=(libfontconfig1 libfreetype6 libx11-xcb1 libwayland-client0 libegl1 libgl1 libopengl0
        libgl1-mesa-dri xvfb weston x11-utils procps fonts-dejavu-core)
    fi
    bash /apt_update.sh
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "${packages[@]}"
  fi
}
if [[ "$(id -u)" -eq 0 ]]; then
  if ! install_system > /tmp/install.log 2>&1; then
    tail -30 /tmp/install.log >&2
    exit 1
  fi
  # As somebody without rights, whose home is empty.
  useradd --create-home listener
  exec setpriv --reuid=listener --regid=listener --clear-groups \
    env -i HOME=/home/listener USER=listener PATH="$PATH" LC_ALL=C.UTF-8 bash "$0" "$mode"
fi

cd "$HOME"
export XDG_RUNTIME_DIR="$HOME/runtime"
mkdir -m 0700 "$XDG_RUNTIME_DIR"
if ldconfig -p | grep -F libQt; then
  echo "ERROR: this system has a Qt of its own, so it cannot show that the AppImage's is whole." >&2
  exit 1
fi

fail() {
  echo "FAIL: $1" >&2
  cat output >&2
  exit 1
}
# run EXPECTED_STATUS NAME COMMAND...: with no terminal, for at most a minute; what it prints is in ./output.
run() {
  local expected=$1 name=$2 status=0
  shift 2
  echo "-- $name"
  timeout 60 "$@" > output 2>&1 < /dev/null || status=$?
  [[ "$status" -eq "$expected" ]] || fail "$name: exit status $status, not $expected"
}
says() {
  grep -qF -- "$1" output || fail "it does not say \"$1\""
}
says_not() {
  ! grep -qF -- "$1" output || fail "it says \"$1\""
}

# The file itself, by its own runtime. A container has no FUSE, so the runtime unpacks it for each start.
appimage=(env APPIMAGE_EXTRACT_AND_RUN=1 /dsd-neo.AppImage)
# A start that decodes gets as far as the sound server, which this system has not, and ends there.
decodes=1
decoding="Failed to open audio input"
fallback="starting in the terminal instead"

run 0 "the terminal program's help" "${appimage[@]}" -h
says "Usage: dsd-neo"
run "$decodes" "no arguments, no display" "${appimage[@]}"
says "$decoding"
says_not "window"
run 1 "--frontend gui, no display" "${appimage[@]}" --frontend gui
says "this session shows no windows"

if [[ "$mode" == terminal ]]; then
  export DISPLAY=:7
  run "$decodes" "no arguments, a display" "${appimage[@]}"
  says "the window of this AppImage needs glibc"
  says "$fallback"
  says "$decoding"
  run 1 "--frontend gui" "${appimage[@]}" --frontend gui
  says "the window of this AppImage needs glibc"
  says_not "$fallback"
  run "$decodes" "--frontend none" "${appimage[@]}" --frontend none
  says "$decoding"
  says_not "window"
  exit 0
fi

/dsd-neo.AppImage --appimage-extract > /dev/null
root="$HOME/squashfs-root"

# wait_for NAME COMMAND...: until COMMAND succeeds, for at most a minute.
wait_for() {
  local name=$1 i
  shift
  for ((i = 0; i < 300; i++)); do
    if "$@" > /dev/null 2>&1; then
      return
    fi
    sleep 0.2
  done
  fail "$name did not come"
}
# On Wayland no other program sees the window. What it says to the compositor is in ./output then (WAYLAND_DEBUG).
window_there() {
  if [[ -n "${WAYLAND_DISPLAY:-}" ]]; then
    grep -F 'set_title("DSD-neo")' output
  else
    xwininfo -root -tree | grep -F '"DSD-neo"'
  fi
}

# open_window NAME COMMAND...: the window opens, draws with the package's own Qt, and ends when it is asked to.
open_window() {
  local name=$1 start window
  shift
  echo "-- $name"
  "$@" > output 2>&1 < /dev/null &
  start=$!
  wait_for "the window" window_there
  window=$(pgrep -x dsd-neo-gui)
  # libSM and libICE too: this system has them for its own programs, and not every desktop does.
  if awk '$6 ~ /Qt6|\/qml\/|\/plugins\/|\/lib(SM|ICE)\.so/ { print $6 }' "/proc/$window/maps" | sort -u |
    grep -v '/usr/gui/'; then
    fail "$name: the window loaded these files, which are not the package's"
  fi
  grep -qF libqxdgdesktopportal.so "/proc/$window/maps" || fail "$name: the desktop's file dialogs are not asked for"
  if tr '\0' '\n' < "/proc/$window/environ" | grep -vxF "LD_LIBRARY_PATH=$HOME/other-qt" |
    grep -E '^(LD_LIBRARY_PATH|QT_[A-Z_]*|QML[A-Z0-9_]*)='; then
    fail "$name: the window hands these on to the programs it opens"
  fi
  says_not "$fallback"
  kill -TERM "$window"
  wait "$start" || fail "$name: exit status $? once the window was closed"
}

echo "== X11"
Xvfb :7 -screen 0 1280x900x24 > xvfb.log 2>&1 &
export DISPLAY=:7
wait_for "the X server" xwininfo -root
run 0 "the self-test" "$root/usr/bin/dsd-neo-gui" --self-test
says "drawn on platform 'xcb'"
# A Qt of this system's is not to be looked at, whatever the variables of its desktop say.
open_window "no arguments" env QT_PLUGIN_PATH=/usr/lib/qt6/plugins QML2_IMPORT_PATH=/usr/lib/qt6/qml "${appimage[@]}"
open_window "--frontend gui" "${appimage[@]}" --frontend gui
# Nor is one in the user's library or QML plugin path. A window that finds one of these files does not open.
mkdir other-qt
echo "not a library" | tee other-qt/libQt6Core.so.6 > other-qt/libqtquickcontrols2plugin.so
open_window "another Qt in LD_LIBRARY_PATH" env LD_LIBRARY_PATH="$HOME/other-qt" "${appimage[@]}" --frontend gui
open_window "another Qt in QML_PLUGIN_PATH" env QML_PLUGIN_PATH="$HOME/other-qt" "${appimage[@]}" --frontend gui
run "$decodes" "--frontend none" "${appimage[@]}" --frontend none
says "$decoding"
says_not "window"
unset DISPLAY

echo "== Wayland"
weston --backend=headless-backend.so --socket=wayland-try --idle-time=0 > weston.log 2>&1 &
wait_for "the compositor" test -S "$XDG_RUNTIME_DIR/wayland-try"
export WAYLAND_DISPLAY=wayland-try
run 0 "the self-test" "$root/usr/bin/dsd-neo-gui" --self-test
says "drawn on platform 'wayland'"
open_window "no arguments" env WAYLAND_DEBUG=client "${appimage[@]}"
echo "The AppImage starts as it should."
