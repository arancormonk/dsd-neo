#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/ci_apt_update.sh must survive an Ubuntu mirror that is part way through a
# sync: apt-get update exited 100 on an index file of unexpected size and failed a
# linux-ci job on main, and a manual re-run was the only recovery. Fake apt-get,
# sudo, id and sleep on PATH record each update and each wait, so the retry, the
# give-up, the error mode and the root/non-root paths are observable without apt.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
# Each case sets the retry budget it asserts; a caller's own settings stay out.
unset CI_APT_UPDATE_ATTEMPTS CI_APT_UPDATE_BACKOFF_S

cat > "$WORK/apt-get" << 'FAKE'
#!/usr/bin/env bash
# Fake apt-get update. Each call appends "<via> <args>" to the log. The first
# FAKE_APT_FAILURES calls fail with exit 100, as a mirror caught mid-sync does.
# FAKE_APT_WARN_ONLY=1 models an unreachable source: apt's default mode warns and
# exits 0, APT::Update::Error-Mode=any makes it exit 100.
set -euo pipefail
log="$FAKE_APT_LOG"
echo "${FAKE_APT_VIA:-direct} $*" >> "$log.calls"
case "$*" in
  "update") strict=0 ;;
  "-o APT::Update::Error-Mode=any update") strict=1 ;;
  *)
    echo "fake apt-get: unexpected arguments: $*" >&2
    exit 99
    ;;
esac
n=$(($(wc -l < "$log.calls")))
if [[ "$n" -le "${FAKE_APT_FAILURES:-0}" ]]; then
  echo "E: Failed to fetch http://mirror.invalid/dists/x/main/binary-arm64/Packages.xz  File has unexpected size (1 != 2). Mirror sync in progress?" >&2
  exit 100
fi
if [[ "${FAKE_APT_WARN_ONLY:-0}" == 1 ]]; then
  if [[ "$strict" == 1 ]]; then
    echo "E: Failed to fetch http://unreachable.invalid/dists/x/InRelease  Could not resolve 'unreachable.invalid'" >&2
    exit 100
  fi
  echo "W: Failed to fetch http://unreachable.invalid/dists/x/InRelease  Could not resolve 'unreachable.invalid'" >&2
fi
FAKE
cat > "$WORK/sudo" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
FAKE_APT_VIA=sudo exec "$@"
FAKE
cat > "$WORK/id" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
if [[ "$*" == "-u" ]]; then
  echo "$FAKE_UID"
  exit 0
fi
echo "fake id: unexpected arguments: $*" >&2
exit 99
FAKE
cat > "$WORK/sleep" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
echo "$*" >> "$FAKE_APT_LOG.sleeps"
FAKE
chmod +x "$WORK/apt-get" "$WORK/sudo" "$WORK/id" "$WORK/sleep"

failures=0
fail() {
  echo "FAIL: $1" >&2
  failures=$((failures + 1))
}

STRICT="-o APT::Update::Error-Mode=any update"
rc=0
run_wrapper() {
  rm -f "$WORK/log.calls" "$WORK/log.sleeps"
  rc=0
  env PATH="$WORK:$PATH" FAKE_APT_LOG="$WORK/log" "$@" \
    bash "$ROOT_DIR/tools/ci_apt_update.sh" > "$WORK/out" 2> "$WORK/err" || rc=$?
}

# log NAME: the recorded calls or sleeps, joined with ';'.
log() {
  if [[ -f "$WORK/log.$1" ]]; then
    paste -sd ';' "$WORK/log.$1"
  fi
}

# --- Two mirror-sync failures, then success: three strict updates through sudo,
# --- with the default backoff doubling from 15 s.
run_wrapper env FAKE_UID=1001 FAKE_APT_FAILURES=2
[[ "$rc" == 0 ]] || fail "the wrapper gave up (rc=$rc) although the third update succeeded"
[[ "$(log calls)" == "sudo $STRICT;sudo $STRICT;sudo $STRICT" ]] ||
  fail "expected three strict updates through sudo, saw: $(log calls)"
[[ "$(log sleeps)" == "15;30" ]] || fail "expected waits of 15 and 30 s, saw: $(log sleeps)"
grep -q "retrying" "$WORK/err" || fail "a retried update was not reported on stderr"
grep -q "Mirror sync in progress" "$WORK/err" || fail "apt's own error did not reach stderr"

# --- As root (the AppImage container), apt-get runs directly. ---
run_wrapper env FAKE_UID=0
[[ "$rc" == 0 ]] || fail "the wrapper failed as root (rc=$rc) although the update succeeded"
[[ "$(log calls)" == "direct $STRICT" ]] || fail "as root, expected one direct strict update, saw: $(log calls)"

# --- Every update fails: the wrapper gives up after its budget with apt's status,
# --- and the last attempt runs in apt's default mode.
run_wrapper env FAKE_UID=1001 FAKE_APT_FAILURES=99 CI_APT_UPDATE_ATTEMPTS=2
[[ "$rc" == 100 ]] || fail "expected apt's exit status 100 after giving up, got $rc"
[[ "$(log calls)" == "sudo $STRICT;sudo update" ]] ||
  fail "expected a strict update, then a default-mode last one, saw: $(log calls)"
grep -q "failed after 2 attempts" "$WORK/err" || fail "the give-up message is missing"

# --- An unreachable source is retried, and the default-mode last attempt still
# --- passes as plain apt-get update did.
run_wrapper env FAKE_UID=1001 FAKE_APT_WARN_ONLY=1 CI_APT_UPDATE_ATTEMPTS=3
[[ "$rc" == 0 ]] || fail "a warning-only last attempt failed the wrapper (rc=$rc)"
[[ "$(log calls)" == "sudo $STRICT;sudo $STRICT;sudo update" ]] ||
  fail "expected two strict retries of the unreachable source, saw: $(log calls)"

# --- A single attempt is plain apt-get update. ---
run_wrapper env FAKE_UID=1001 CI_APT_UPDATE_ATTEMPTS=1
[[ "$rc" == 0 && "$(log calls)" == "sudo update" ]] ||
  fail "one attempt: expected one default-mode update, rc=$rc, saw: $(log calls)"

# --- A zero-padded backoff is decimal: 08 doubles to 16 instead of failing as octal. ---
run_wrapper env FAKE_UID=1001 FAKE_APT_FAILURES=2 CI_APT_UPDATE_BACKOFF_S=08
[[ "$rc" == 0 ]] || fail "a zero-padded backoff failed the wrapper (rc=$rc)"
[[ "$(log sleeps)" == "8;16" ]] || fail "expected waits of 8 and 16 s, saw: $(log sleeps)"

# --- A malformed budget is refused before apt-get runs. ---
for bad in "CI_APT_UPDATE_ATTEMPTS=0" "CI_APT_UPDATE_ATTEMPTS=05" "CI_APT_UPDATE_ATTEMPTS=x" \
  "CI_APT_UPDATE_BACKOFF_S=-1" "CI_APT_UPDATE_BACKOFF_S=1.5"; do
  run_wrapper env FAKE_UID=1001 "$bad"
  [[ "$rc" == 2 ]] || fail "$bad: expected exit 2, got $rc"
  [[ -z "$(log calls)" ]] || fail "$bad: apt-get ran despite the bad setting: $(log calls)"
done

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
echo "OK"
