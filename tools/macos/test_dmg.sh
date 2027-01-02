#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Use the macOS DMG as a user does, on this Mac's desktop: mount it, check what is on it, copy the folder to a place whose
# path has spaces, run the terminal program and the window there, then the window's app moved away from the folder.
# The Qt kit is out of the way meanwhile.
#
# One part opens the window as its user does, and macOS gives it that user's own folders: it makes the shared lists
# there if there are none. So that part runs on a runner of GitHub alone, or with DSD_NEO_DMG_USES_MY_LISTS=1.
set -euo pipefail

if [[ $# -ne 3 ]]; then
  echo "Usage: tools/macos/test_dmg.sh <DMG> <build folder> <Qt kit>" >&2
  exit 2
fi
dmg=$1
build=$2
kit=$3
tools=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
work=$(mktemp -d)
work=$(cd "$work" && pwd -P)
mounted=0
terminal=0
window=""
cleanup() {
  if [[ "$terminal" -ne 0 ]]; then
    kill -KILL "$terminal" ${window:+"$window"} 2> /dev/null || true
  fi
  if [[ "$mounted" -eq 1 ]]; then
    hdiutil detach "$work/image" -force || true
  fi
  if [[ -d "$kit.away" ]]; then
    mv "$kit.away" "$kit"
  fi
  rm -rf "$work"
}
trap cleanup EXIT

fail() {
  echo "ERROR: $*" >&2
  exit 1
}

mkdir "$work/image"
hdiutil attach "$dmg" -nobrowse -noverify -mountpoint "$work/image"
mounted=1
"$tools/check_package.sh" "$work/image/dsd-neo-macos" "$build" "$kit"
folder="$work/A copy of it/dsd-neo-macos"
mkdir "$work/A copy of it" "$work/Other applications"
cp -a "$work/image/dsd-neo-macos" "$work/A copy of it/"
hdiutil detach "$work/image" -force
mounted=0
mv "$kit" "$kit.away"

# A login's environment and no more: nothing of the build reaches the programs. The variables stand after env, so macOS,
# which takes DYLD_* from its own programs, does not take one from here.
login=(env -i HOME="$HOME" TMPDIR="${TMPDIR:-/tmp}" PATH=/usr/bin:/bin:/usr/sbin:/sbin LANG=en_US.UTF-8)

"${login[@]}" "$folder/dsd-neo.sh" -h > /dev/null
"${login[@]}" "$folder/bin/dsd-neo" -h > /dev/null

# The window draws, with Qt and every other library from the app or from macOS.
draws() {
  local app=$1
  local log="$work/self-test.log"
  local tries
  "${login[@]}" DYLD_PRINT_LIBRARIES=1 "$app/Contents/MacOS/dsd-neo-gui" --self-test > "$log" 2>&1 || {
    cat "$log" >&2
    fail "the window of $app does not draw"
  }
  grep '^self-test: ' "$log"
  sed -n 's/^dyld\[[0-9]*\]: <[^>]*> //p' "$log" > "$work/loaded"
  grep -Fq "$app/Contents/Frameworks/QtCore.framework/" "$work/loaded" || fail "no list of what the window loaded"
  # Of /Library only Apple's own folder comes with macOS; the rest is what this Mac had installed.
  if grep -v -e '^/usr/lib/' -e '^/System/' -e '^/Library/Apple/' "$work/loaded" | grep -Fv "$app/Contents/"; then
    fail "the window loaded these from outside $app"
  fi
  # As the Finder opens it, which reads the app's Info.plist.
  : > "$log"
  open -n --stdout "$log" --stderr "$log" "$app" --args --self-test
  for ((tries = 0; tries < 90; tries++)); do
    grep -q '^self-test: ' "$log" && break
    sleep 1
  done
  grep '^self-test: drawn' "$log" || fail "macOS does not open $app: $(cat "$log")"
}

draws "$folder/DSD-neo.app"

# dsd-neo without arguments opens the window, and passes the request to end on to it.
opens_and_ends() {
  local tries
  local code=0
  "${login[@]}" "$folder/bin/dsd-neo" < /dev/null > "$work/start.log" 2>&1 &
  terminal=$!
  for ((tries = 0; tries < 60; tries++)); do
    window=$(pgrep -P "$terminal" || true)
    [[ -n "$window" && "$(osascript -l JavaScript "$tools/windows_of.js" "$window")" -gt 0 ]] && break
    sleep 1
  done
  if [[ "$tries" -eq 60 ]]; then
    cat "$work/start.log" >&2
    fail "dsd-neo without arguments opened no window"
  fi
  kill -TERM "$terminal"
  for ((tries = 0; tries < 60; tries++)); do
    kill -0 "$terminal" 2> /dev/null || break
    sleep 1
  done
  [[ "$tries" -lt 60 ]] || fail "the window did not close when dsd-neo was asked to end"
  wait "$terminal" || code=$?
  terminal=0
  if [[ "$code" -ne 0 ]] || grep -q 'in the terminal instead' "$work/start.log"; then
    cat "$work/start.log" >&2
    fail "the start of the window ended with $code"
  fi
  echo "dsd-neo without arguments opened the window and ended it."
}
if [[ "${GITHUB_ACTIONS:-}" == true || "${DSD_NEO_DMG_USES_MY_LISTS:-}" == 1 ]]; then
  opens_and_ends
else
  echo "SKIPPED: dsd-neo without arguments, which would open the window on your own lists. To run it too, set" \
    "DSD_NEO_DMG_USES_MY_LISTS=1."
fi

# The app alone, in another place; the folder then has a terminal program and says where its window went.
mv "$folder/DSD-neo.app" "$work/Other applications/"
draws "$work/Other applications/DSD-neo.app"
"${login[@]}" "$folder/bin/dsd-neo" -h > /dev/null
if "${login[@]}" "$folder/bin/dsd-neo" --frontend gui 2> "$work/start.log"; then
  fail "dsd-neo --frontend gui found a window in a folder without one"
fi
grep -F "DSD-neo.app is not in $folder" "$work/start.log"
