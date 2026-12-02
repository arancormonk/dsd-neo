#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/ci_apt_update.sh must survive an Ubuntu mirror that is part way through a
# sync: apt-get update exited 100 on an index file of unexpected size and failed a
# linux-ci job on main, and a manual re-run was the only recovery. Fake apt-get,
# sudo and id on PATH count the updates and record how each one was run, so the
# retry, the give-up and the root/non-root paths are observable without apt.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

cat > "$WORK/apt-get" << 'FAKE'
#!/usr/bin/env bash
# Fake apt-get: `update` fails until FAKE_APT_FAILURES updates have been refused,
# then succeeds. Each call appends "<via> <args>" to the log.
set -euo pipefail
log="$FAKE_APT_LOG"
echo "${FAKE_APT_VIA:-direct} $*" >> "$log.calls"
if [[ "$*" != "update" ]]; then
  echo "fake apt-get: unexpected arguments: $*" >&2
  exit 99
fi
n=$(($(wc -l < "$log.calls")))
if [[ "$n" -le "${FAKE_APT_FAILURES:-0}" ]]; then
  echo "E: Failed to fetch http://mirror.invalid/dists/x/main/binary-arm64/Packages.xz  File has unexpected size (1 != 2). Mirror sync in progress?" >&2
  exit 100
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
chmod +x "$WORK/apt-get" "$WORK/sudo" "$WORK/id"

failures=0
fail() {
  echo "FAIL: $1" >&2
  failures=$((failures + 1))
}

run_wrapper() {
  # Backoff pinned to zero so a five-attempt retry costs nothing here.
  rm -f "$WORK/log.calls"
  env PATH="$WORK:$PATH" FAKE_APT_LOG="$WORK/log" CI_APT_UPDATE_BACKOFF_S=0 "$@" \
    bash "$ROOT_DIR/tools/ci_apt_update.sh" > "$WORK/out" 2> "$WORK/err"
}

calls() {
  if [[ -f "$WORK/log.calls" ]]; then
    wc -l < "$WORK/log.calls" | tr -d ' '
  else
    echo 0
  fi
}

# --- Two transient failures, then success: the wrapper keeps updating and passes. ---
if ! run_wrapper env FAKE_UID=1001 FAKE_APT_FAILURES=2 CI_APT_UPDATE_ATTEMPTS=5; then
  fail "the wrapper gave up although the third update succeeded"
fi
[[ "$(calls)" == "3" ]] || fail "expected 3 update attempts, saw $(calls)"
if grep -qv '^sudo update$' "$WORK/log.calls"; then
  fail "a non-root runner ran apt-get update without sudo: $(tr '\n' ';' < "$WORK/log.calls")"
fi
grep -q "retrying" "$WORK/err" || fail "a retried update was not reported on stderr"
grep -q "Mirror sync in progress" "$WORK/err" || fail "apt's own error did not reach stderr"

# --- As root (the AppImage container), apt-get runs directly. ---
if ! run_wrapper env FAKE_UID=0 FAKE_APT_FAILURES=0; then
  fail "the wrapper failed as root although the update succeeded"
fi
[[ "$(cat "$WORK/log.calls" 2> /dev/null)" == "direct update" ]] ||
  fail "as root, expected one direct apt-get update, saw: $(tr '\n' ';' < "$WORK/log.calls")"

# --- Every update fails: the wrapper gives up after its attempt budget. ---
if run_wrapper env FAKE_UID=1001 FAKE_APT_FAILURES=99 CI_APT_UPDATE_ATTEMPTS=2; then
  fail "the wrapper reported success although every update failed"
fi
[[ "$(calls)" == "2" ]] || fail "expected exactly 2 update attempts before giving up, saw $(calls)"
grep -q "failed after 2 attempts" "$WORK/err" || fail "the give-up message is missing"

# --- A malformed budget is refused before apt-get runs. ---
for bad in "CI_APT_UPDATE_ATTEMPTS=0" "CI_APT_UPDATE_ATTEMPTS=x" "CI_APT_UPDATE_BACKOFF_S=-1"; do
  rc=0
  run_wrapper env FAKE_UID=1001 "$bad" || rc=$?
  [[ "$rc" == "2" ]] || fail "$bad: expected exit 2, got $rc"
  [[ "$(calls)" == "0" ]] || fail "$bad: apt-get ran $(calls) time(s) despite the bad setting"
done

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
echo "OK"
