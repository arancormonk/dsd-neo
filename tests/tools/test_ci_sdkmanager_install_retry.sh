#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/ci_sdkmanager_install.sh must survive a download that dl.google.com ends
# early: sdkmanager failed to unzip the short NDK archive and exited 1, which failed
# android-ci's APK job twice in a row. A fake sdkmanager in a fake SDK root and a
# fake sleep on PATH record each run and each wait, so the retry, the give-up and
# the argument checks are observable without the Android SDK.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
# Each case sets the retry budget it asserts; a caller's own settings stay out.
unset CI_SDKMANAGER_ATTEMPTS CI_SDKMANAGER_BACKOFF_S

SDK="$WORK/sdk"
mkdir -p "$SDK/cmdline-tools/latest/bin" "$WORK/bin"
cat > "$SDK/cmdline-tools/latest/bin/sdkmanager" << 'FAKE'
#!/usr/bin/env bash
# Fake sdkmanager. Each call appends its arguments to the log, separated by '|' so
# two package arguments differ from one argument holding both. The first
# FAKE_SDK_FAILURES calls fail with exit 1, as a download cut short does.
set -euo pipefail
log="$FAKE_SDK_LOG"
(IFS='|' && echo "$*") >> "$log.calls"
n=$(($(wc -l < "$log.calls")))
if [[ "$n" -le "${FAKE_SDK_FAILURES:-0}" ]]; then
  echo "Warning: An error occurred while preparing SDK package NDK (Side by side) 28.2.13676358: Error reading Zip content from a SeekableByteChannel."
  exit 1
fi
FAKE
cat > "$WORK/bin/sleep" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
echo "$*" >> "$FAKE_SDK_LOG.sleeps"
FAKE
chmod +x "$SDK/cmdline-tools/latest/bin/sdkmanager" "$WORK/bin/sleep"

failures=0
fail() {
  echo "FAIL: $1" >&2
  failures=$((failures + 1))
}

PKGS="--install|ndk;28.2.13676358|platforms;android-36"
rc=0
# run_wrapper [VAR=value...]: runs the wrapper on two packages with the fake SDK.
run_wrapper() {
  rm -f "$WORK/log.calls" "$WORK/log.sleeps"
  rc=0
  env PATH="$WORK/bin:$PATH" FAKE_SDK_LOG="$WORK/log" ANDROID_SDK_ROOT="$SDK" "$@" \
    bash "$ROOT_DIR/tools/ci_sdkmanager_install.sh" "ndk;28.2.13676358" "platforms;android-36" \
    > "$WORK/out" 2> "$WORK/err" || rc=$?
}

# log NAME: the recorded calls or sleeps, joined with ';'.
log() {
  if [[ -f "$WORK/log.$1" ]]; then
    paste -sd ';' "$WORK/log.$1"
  fi
}

# --- Two cut-short downloads, then success: three installs of the same packages,
# --- with the default backoff doubling from 15 s.
run_wrapper FAKE_SDK_FAILURES=2
[[ "$rc" == 0 ]] || fail "the wrapper gave up (rc=$rc) although the third install succeeded"
[[ "$(log calls)" == "$PKGS;$PKGS;$PKGS" ]] || fail "expected three identical installs, saw: $(log calls)"
[[ "$(log sleeps)" == "15;30" ]] || fail "expected waits of 15 and 30 s, saw: $(log sleeps)"
grep -q "retrying" "$WORK/err" || fail "a retried install was not reported on stderr"
grep -q "SeekableByteChannel" "$WORK/out" || fail "sdkmanager's own message did not reach the log"

# --- A clean install runs once and never waits. ---
run_wrapper
[[ "$rc" == 0 && "$(log calls)" == "$PKGS" && -z "$(log sleeps)" ]] ||
  fail "a clean install: expected one run and no wait, rc=$rc, saw: $(log calls) / $(log sleeps)"

# --- Every install fails: the wrapper gives up after its budget with sdkmanager's status. ---
run_wrapper FAKE_SDK_FAILURES=99 CI_SDKMANAGER_ATTEMPTS=2
[[ "$rc" == 1 ]] || fail "expected sdkmanager's exit status 1 after giving up, got $rc"
[[ "$(log calls)" == "$PKGS;$PKGS" ]] || fail "expected two installs before giving up, saw: $(log calls)"
grep -q "failed after 2 attempts" "$WORK/err" || fail "the give-up message is missing"

# --- A zero-padded backoff is decimal: 08 doubles to 16 instead of failing as octal. ---
run_wrapper FAKE_SDK_FAILURES=2 CI_SDKMANAGER_BACKOFF_S=08
[[ "$rc" == 0 ]] || fail "a zero-padded backoff failed the wrapper (rc=$rc)"
[[ "$(log sleeps)" == "8;16" ]] || fail "expected waits of 8 and 16 s, saw: $(log sleeps)"

# --- A malformed budget or a missing SDK root is refused before sdkmanager runs. ---
for bad in "CI_SDKMANAGER_ATTEMPTS=0" "CI_SDKMANAGER_ATTEMPTS=05" "CI_SDKMANAGER_ATTEMPTS=x" \
  "CI_SDKMANAGER_BACKOFF_S=-1" "CI_SDKMANAGER_BACKOFF_S=1.5" "ANDROID_SDK_ROOT="; do
  run_wrapper "$bad"
  [[ "$rc" == 2 ]] || fail "$bad: expected exit 2, got $rc"
  [[ -z "$(log calls)" ]] || fail "$bad: sdkmanager ran despite the bad setting: $(log calls)"
done

# --- No package is a usage error. ---
rm -f "$WORK/log.calls"
rc=0
env PATH="$WORK/bin:$PATH" FAKE_SDK_LOG="$WORK/log" ANDROID_SDK_ROOT="$SDK" \
  bash "$ROOT_DIR/tools/ci_sdkmanager_install.sh" > "$WORK/out" 2> "$WORK/err" || rc=$?
[[ "$rc" == 2 && -z "$(log calls)" ]] || fail "no package: expected exit 2 without a run, rc=$rc, saw: $(log calls)"

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
echo "OK"
