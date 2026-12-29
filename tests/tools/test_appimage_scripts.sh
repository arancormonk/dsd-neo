#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# The scripts inside the AppImage. usr/bin/dsd-neo-gui must start the window of usr/gui from wherever the AppImage is
# mounted, in the same process and with the pipe dsd-neo hands it, say so when the system's glibc is too old, keep the
# host's Qt out and leave the environment of what the window starts as the user had it. AppRun's SoapySDR hook must add
# the host's module folders after the user's own.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

failures=0
fail() {
  echo "FAIL: $1" >&2
  failures=$((failures + 1))
}

# A mount point has no fixed name, and a user's folder can hold a space.
usr="$WORK/mount point/usr"
mkdir -p "$usr/bin" "$usr/gui/bin" "$WORK/bin"
sed 's/@GLIBC_MINOR@/35/' "$ROOT_DIR/packaging/appimage/dsd-neo-gui.sh.in" > "$usr/bin/dsd-neo-gui"
chmod +x "$usr/bin/dsd-neo-gui"
# In place of the window: what it was started with.
cat > "$usr/gui/bin/dsd-neo-gui" << 'FAKE'
#!/bin/sh
echo "process $$"
for argument in "$@"; do echo "argument $argument"; done
env | grep -E '^(QT_|QML|LD_)' | sort
echo word >&7
exit 7
FAKE
chmod +x "$usr/gui/bin/dsd-neo-gui"
# In place of the system's own: which glibc it has.
cat > "$WORK/bin/getconf" << 'FAKE'
#!/bin/sh
[ -n "$FAKE_GLIBC" ] || exit 1
echo "glibc $FAKE_GLIBC"
FAKE
chmod +x "$WORK/bin/getconf"

# start GLIBC [NAME=VALUE...] COMMAND...: with no variable but those named here. The exit status is left in rc, what it
# printed in out and err.
start() {
  local glibc=$1
  shift
  rc=0
  env -i PATH="$WORK/bin:$PATH" FAKE_GLIBC="$glibc" "$@" \
    > "$WORK/out" 2> "$WORK/err" 7> "$WORK/word" &
  started=$!
  wait "$started" || rc=$?
}
gui="$usr/bin/dsd-neo-gui"

start 2.35 "$gui" --launched=7
[[ "$rc" == 7 ]] || fail "the window's exit status is $rc, not the 7 it ended with: $(cat "$WORK/err")"
[[ "$(cat "$WORK/word")" == word ]] || fail "the window did not get the pipe"
grep -qx "process $started" "$WORK/out" || fail "the window is not the process that was started, so signals miss it"
arguments=$(sed -n 's/^argument //p' "$WORK/out" | paste -sd ' ')
[[ "$arguments" == "-platformtheme xdgdesktopportal --launched=7" ]] ||
  fail "the arguments are: $(cat "$WORK/out")"
grep -E '^(QT_|QML|LD_)' "$WORK/out" && fail "the script sets a variable that the window's children inherit"
[[ ! -s "$WORK/err" ]] || fail "a start that works says: $(cat "$WORK/err")"

# By way of a link in another folder.
ln -s "$gui" "$WORK/link"
start 2.35 "$WORK/link"
[[ "$rc" == 7 ]] || fail "a link to it does not start the window (rc=$rc): $(cat "$WORK/err")"

# The user's theme stays; the host's plugins and modules go.
# A library path the user set stays theirs: the window's files have a DT_RPATH, which goes before it.
start 2.35 QT_QPA_PLATFORMTHEME=kde QT_PLUGIN_PATH=/x QT_QPA_PLATFORM_PLUGIN_PATH=/x QML_IMPORT_PATH=/x \
  QML2_IMPORT_PATH=/x QML_PLUGIN_PATH=/x QT_SCALE_FACTOR=2 LD_LIBRARY_PATH=/none "$gui"
[[ "$(sed 1d "$WORK/out" | paste -sd ' ')" == "LD_LIBRARY_PATH=/none QT_QPA_PLATFORMTHEME=kde QT_SCALE_FACTOR=2" ]] ||
  fail "with a theme chosen the window gets: $(cat "$WORK/out")"

for glibc in 2.4 2.31 2.34; do
  start "$glibc" "$gui"
  [[ "$rc" == 1 && ! -s "$WORK/out" ]] || fail "with glibc $glibc the window was started (rc=$rc)"
  [[ "$(cat "$WORK/err")" == "dsd-neo: the window of this AppImage needs glibc 2.35 or newer, and this system has $glibc." ]] ||
    fail "with glibc $glibc it says: $(cat "$WORK/err")"
done
# A newer one, and one that does not read as 2.<number>, which is for the loader to judge.
for glibc in 2.36 2.100 3.0 2.35.1 2.x stable ""; do
  start "$glibc" "$gui"
  [[ "$rc" == 7 ]] || fail "with glibc '$glibc' the window was not started (rc=$rc): $(cat "$WORK/err")"
done

# The comparison needs none of the system's programs: a sort without -V told a new enough system it was too old.
printf '#!/bin/sh\nexit 2\n' > "$WORK/bin/sort"
chmod +x "$WORK/bin/sort"
start 2.39 "$gui"
[[ "$rc" == 7 ]] || fail "without a sort that knows versions the window was not started (rc=$rc): $(cat "$WORK/err")"
rm "$WORK/bin/sort"

hook="$WORK/hook.sh"
sed -e 's/@MULTIARCH@/x86_64-linux-gnu/g' -e 's/@ABI@/0.8/g' "$ROOT_DIR/packaging/appimage/soapy-module-path.sh.in" > "$hook"
# AppRun reads it with these options.
modules() {
  env -i PATH="$PATH" "$@" bash -euc 'source "$0"; echo "$SOAPY_SDR_PLUGIN_PATH ${soapy_module_paths:-}"' "$hook"
}
plain=$(modules)
[[ "$plain" == "/usr/lib/x86_64-linux-gnu/SoapySDR/modules0.8:"*":/usr/lib64/SoapySDR/modules0.8:"*" " ]] ||
  fail "the hook's folders are '$plain'"
[[ "$(modules SOAPY_SDR_PLUGIN_PATH=/mine)" == "/mine:$plain" ]] || fail "the user's own module folder is not first"
if grep -nE '@[A-Z]+@' "$hook"; then
  fail "the hook has a name nothing fills in"
fi

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
echo "OK"
