#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/fetch-pinned-file.sh must ride out a failed download and must never hand on a
# file whose SHA256 is not the pinned one: a single empty answer failed the AppImage
# build on main. Fake wget and sleep on PATH record each download and each wait, so the
# retry, the give-up and the checksum are observable without a network.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
# Each case sets the retry budget it asserts; a caller's own settings stay out.
unset CI_FETCH_ATTEMPTS CI_FETCH_BACKOFF_S

mkdir -p "$WORK/bin"
echo "the pinned bytes" > "$WORK/good"
if command -v sha256sum > /dev/null 2>&1; then
  digest=$(sha256sum "$WORK/good" | cut -d' ' -f1)
else
  digest=$(shasum -a 256 "$WORK/good" | cut -d' ' -f1)
fi

cat > "$WORK/bin/wget" << 'FAKE'
#!/usr/bin/env bash
# Fake wget. Each call appends its URL to the log. The first FAKE_WGET_FAILURES calls
# fail with FAKE_WGET_STATUS: 0 models an answer with the wrong bytes.
set -euo pipefail
out=
url=
while [[ $# -gt 0 ]]; do
  case "$1" in
    -O)
      out=$2
      shift
      ;;
    https://*) url=$1 ;;
    -*) ;;
    *)
      echo "fake wget: unexpected argument: $1" >&2
      exit 99
      ;;
  esac
  shift
done
echo "$url" >> "$FAKE_LOG.calls"
if [[ $(wc -l < "$FAKE_LOG.calls") -le "${FAKE_WGET_FAILURES:-0}" ]]; then
  echo "partial" > "$out"
  exit "${FAKE_WGET_STATUS:-4}"
fi
cat "$FAKE_FILE" > "$out"
ln -f "$out" "$FAKE_LOG.staged"
FAKE
cat > "$WORK/bin/sleep" << 'FAKE'
#!/usr/bin/env bash
set -euo pipefail
echo "$*" >> "$FAKE_LOG.sleeps"
FAKE
chmod +x "$WORK/bin/wget" "$WORK/bin/sleep"

failures=0
fail() {
  echo "FAIL: $1" >&2
  failures=$((failures + 1))
}

URL="https://files.invalid/pinned"
rc=0
# run_fetch SHA256 [VAR=VALUE...]
run_fetch() {
  local sha=$1
  shift
  rm -f "$WORK/log.calls" "$WORK/log.sleeps" "$WORK/dest"
  rc=0
  env PATH="$WORK/bin:$PATH" FAKE_LOG="$WORK/log" FAKE_FILE="$WORK/good" "$@" \
    bash "$ROOT_DIR/tools/fetch-pinned-file.sh" "$URL" "$sha" "$WORK/dest" > "$WORK/out" 2> "$WORK/err" || rc=$?
}

# log NAME: the recorded calls or sleeps, joined with ';'.
log() {
  if [[ -f "$WORK/log.$1" ]]; then
    paste -sd ';' "$WORK/log.$1"
  fi
}

# --- A good download is fetched once and installed. ---
run_fetch "$digest"
[[ "$rc" == 0 && "$(log calls)" == "$URL" ]] || fail "a good download: rc=$rc, calls: $(log calls)"
cmp -s "$WORK/good" "$WORK/dest" || fail "a good download was not installed"

for status in 4 0; do
  # --- A failed download and one with the wrong bytes are retried, with a doubling wait. ---
  run_fetch "$digest" FAKE_WGET_FAILURES=2 FAKE_WGET_STATUS="$status"
  [[ "$rc" == 0 ]] || fail "wget status $status: gave up (rc=$rc) although the third download was good"
  [[ "$(log calls)" == "$URL;$URL;$URL" ]] || fail "wget status $status: expected three downloads, saw: $(log calls)"
  [[ "$(log sleeps)" == "5;10" ]] || fail "wget status $status: expected waits of 5 and 10 s, saw: $(log sleeps)"
  cmp -s "$WORK/good" "$WORK/dest" || fail "wget status $status: the file was not installed"

  # --- One that never matches fails by name and installs nothing. ---
  run_fetch "$digest" FAKE_WGET_FAILURES=99 FAKE_WGET_STATUS="$status" CI_FETCH_ATTEMPTS=2
  [[ "$rc" == 1 ]] || fail "wget status $status: expected exit 1 after giving up, got $rc"
  [[ "$(log calls)" == "$URL;$URL" ]] || fail "wget status $status: expected two downloads, saw: $(log calls)"
  grep -qF "Could not get the pinned $URL after 2 attempts" "$WORK/err" ||
    fail "wget status $status: the give-up message is missing"
  [[ ! -e "$WORK/dest" ]] || fail "wget status $status: a bad file was installed"
done
grep -qF "not the pinned $digest" "$WORK/err" || fail "a wrong digest was not explained"

# --- The checked file itself is renamed over an old one. A copy could stop part way when the
# --- disk fills, and would be another file than the one the fake wget kept a link to.
mkdir -p "$WORK/dir"
echo "old" > "$WORK/dir/dest"
env PATH="$WORK/bin:$PATH" FAKE_LOG="$WORK/log" FAKE_FILE="$WORK/good" \
  bash "$ROOT_DIR/tools/fetch-pinned-file.sh" "$URL" "$digest" "$WORK/dir/dest" > "$WORK/out" 2>&1 ||
  fail "replacing an existing file failed: $(cat "$WORK/out")"
cmp -s "$WORK/good" "$WORK/dir/dest" || fail "an existing file was not replaced"
[[ "$WORK/dir/dest" -ef "$WORK/log.staged" ]] || fail "the checked file was copied, not renamed"
[[ "$(ls "$WORK/dir")" == "dest" ]] || fail "a temporary file was left behind: $(ls "$WORK/dir")"

# --- A directory as the destination is refused: a rename would move the file into it. ---
rc=0
env PATH="$WORK/bin:$PATH" FAKE_LOG="$WORK/log" FAKE_FILE="$WORK/good" \
  bash "$ROOT_DIR/tools/fetch-pinned-file.sh" "$URL" "$digest" "$WORK/dir" > "$WORK/out" 2>&1 || rc=$?
[[ "$rc" == 2 && "$(ls "$WORK/dir")" == "dest" ]] || fail "a directory destination: rc=$rc, holds $(ls "$WORK/dir")"

# --- A malformed pin or retry budget is refused before anything is downloaded. ---
for bad in "" "${digest%?}" "${digest%?}G"; do
  run_fetch "$bad"
  [[ "$rc" == 2 && -z "$(log calls)" ]] || fail "pin '$bad': rc=$rc, calls: $(log calls)"
done
for bad in "CI_FETCH_ATTEMPTS=0" "CI_FETCH_ATTEMPTS=x" "CI_FETCH_BACKOFF_S=-1"; do
  run_fetch "$digest" "$bad"
  [[ "$rc" == 2 && -z "$(log calls)" ]] || fail "$bad: rc=$rc, calls: $(log calls)"
done

if [[ "$failures" -ne 0 ]]; then
  echo "$failures failure(s)" >&2
  exit 1
fi
echo "OK"
