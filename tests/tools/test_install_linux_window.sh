#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# When tools/install_linux.sh brings in Qt for the desktop window, over package managers that only answer questions.
# Everything up to the first download runs for real; `git` ends it there.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

fail() {
  cat "$WORK/output" >&2
  echo "$1" >&2
  exit 1
}

# One folder a package manager. The installer takes the first it finds, so PATH holds no other.
tools_for() {
  mkdir -p "$WORK/$1"
  local name
  for name in sh bash env dirname sed grep head cat mkdir rm getconf uname; do
    ln -s "$(type -P "$name")" "$WORK/$1/$name"
  done
  printf '#!/bin/sh\necho 0\n' > "$WORK/$1/id"
  printf '#!/bin/sh\nexit 98\n' > "$WORK/$1/git"
  cat > "$WORK/$1/fake" << 'FAKE'
#!/bin/sh
echo "${0##*/} $*" >> "$ASKED"
last=
for arg; do last=$arg; done
case "${0##*/} $*" in
  "apt-cache --no-all-versions show "* | "apt-cache show "* | *" info -t package "* | "pacman -Si "* | *" repoquery "* | "apk search "* | "apk policy "*)
    [ "$last" != "${MISSING:-}" ] || exit 1
    ;;
esac
case "${0##*/} $*" in
  # Asked for them all, it also names a newer one that it would not install.
  "apt-cache show "*) printf 'Version: 6.99.0-1\n\nVersion: %s+dfsg-3\n' "$QT" ;;
  "apt-cache --no-all-versions show "*) printf 'Package: %s\nVersion: %s+dfsg-3\n' "$last" "$QT" ;;
  "dnf "*"%{version}"*) printf '\n%s\n' "$QT" ;;
  "dnf "*"%{name}"*) echo "$last" ;;
  "zypper "*" info "*) printf 'Name           : %s\nVersion        : %s-160100.2.1\n' "$last" "$QT" ;;
  "apk policy "*) printf '%s policy:\n  %s-r0:\n    a repository\n' "$last" "$QT" ;;
  "apk search "*) echo "$last" ;;
  "pacman -Si "*) printf 'Name            : %s\nVersion         : %s-1\n' "$last" "$QT" ;;
esac
FAKE
  chmod +x "$WORK/$1/id" "$WORK/$1/git" "$WORK/$1/fake"
  shift
  for name; do
    ln -s fake "$WORK/$name"
  done
}

tools_for apt apt/apt-get apt/apt-cache
tools_for dnf dnf/dnf
tools_for zypper zypper/zypper
tools_for apk apk/apk
tools_for pacman pacman/pacman

# try MANAGER QT_VERSION MISSING_PACKAGE OPTION...; leaves the script's exit in rc.
try() {
  local manager=$1 qt=$2 missing=$3
  shift 3
  : > "$WORK/asked"
  rc=0
  env -i PATH="$WORK/$manager" HOME="$WORK/home" ASKED="$WORK/asked" DSD_NEO_BUILD_JOBS=1 QT="$qt" MISSING="$missing" \
    sh "$ROOT_DIR/tools/install_linux.sh" --yes --build-dir "$WORK/build" "$@" > "$WORK/output" 2>&1 || rc=$?
}

installed() {
  grep -E '(install|add|-S) .*qt6-' "$WORK/asked" > /dev/null
}

for entry in apt:qml6-module-qtquick-dialogs dnf:qt6-qtdeclarative-devel zypper:qt6-declarative-imports \
  apk:qt6-qtdeclarative-dev pacman:qt6-declarative; do
  manager=${entry%%:*}
  package=${entry#*:}
  for version in 6.10.0 6.12.1 7.0.0; do
    try "$manager" "$version" ""
    [[ "$rc" -eq 98 ]] || fail "$manager with Qt $version: ended with $rc before the first download"
    installed || fail "$manager with Qt $version: the window's packages were not installed"
    grep -E "(install|add|-S) .*$package" "$WORK/asked" > /dev/null || fail "$manager: $package was not installed"
  done
  for version in 5.15.2 6.4.2 6.9.3; do
    try "$manager" "$version" ""
    [[ "$rc" -eq 98 ]] || fail "$manager with Qt $version: ended with $rc before the first download"
    ! installed || fail "$manager with Qt $version: installed a Qt the window cannot use"
    grep -F "needs Qt 6.10 or newer; this distribution has ${version%.*}." "$WORK/output" > /dev/null ||
      fail "$manager with Qt $version: did not say why there is no window"
  done
  try "$manager" 6.12.1 "$package"
  [[ "$rc" -eq 98 ]] || fail "$manager without $package: ended with $rc before the first download"
  ! installed || fail "$manager without $package: installed part of the packages"
  try "$manager" 6.12.1 "" --window off
  ! installed || fail "$manager with --window off: installed Qt"
  try "$manager" 6.8.2 "" --window required
  [[ "$rc" -eq 1 ]] || fail "$manager with --window required and an old Qt: ended with $rc"
done

try apt 6.12.1 "" --window maybe
[[ "$rc" -eq 2 ]] || fail "--window maybe: ended with $rc"

for choice in off:OFF auto:AUTO required:ON; do
  try apt 6.12.1 "" --dry-run --window "${choice%%:*}"
  [[ "$rc" -eq 0 ]] || fail "--dry-run --window ${choice%%:*}: ended with $rc"
  grep -F -- "-DDSD_ENABLE_QT_UI=${choice#*:}" "$WORK/output" > /dev/null || fail "--window ${choice%%:*}: wrong build option"
done

echo "Installer brings in Qt only where the window can use it."
