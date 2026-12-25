#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/fuzz_smoke.sh runs every fuzz target in one piped loop. The loop's status
# was its last target's, so a crash in any earlier target passed the check. Fake
# targets in a throwaway repository take the real ones' place: a failure in any
# position fails the run and is named, and the targets after it still run.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v git > /dev/null 2>&1; then
  missing_tool "git not available"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

REPO="$WORK/repo"
FUZZ_DIR="$REPO/build/fuzz-asan-debug/tests/fuzz"
mkdir -p "$REPO/tools" "$FUZZ_DIR" "$REPO/tests/fuzz/corpus/first"
git -C "$REPO" init -q
cp "$ROOT_DIR/tools/fuzz_smoke.sh" "$REPO/tools/"

failures=0
fail() {
  echo "FAIL: $1" >&2
  cat "$WORK/out" >&2
  failures=$((failures + 1))
}

# run_case FIRST_STATUS SECOND_STATUS: two fake targets with those exit statuses,
# run in name order. The verdict is left in rc, the output in $WORK/out.
rc=0
run_case() {
  rm -f "$FUZZ_DIR"/dsd-neo_fuzz_*
  printf '#!/usr/bin/env bash\necho "first ran: $*"\nexit %s\n' "$1" > "$FUZZ_DIR/dsd-neo_fuzz_first"
  printf '#!/usr/bin/env bash\necho "second ran: $*"\nexit %s\n' "$2" > "$FUZZ_DIR/dsd-neo_fuzz_second"
  chmod +x "$FUZZ_DIR"/dsd-neo_fuzz_*
  rc=0
  (cd "$REPO" && ./tools/fuzz_smoke.sh --no-build) > "$WORK/out" 2>&1 || rc=$?
  if ! grep -q '^first ran: .*tests/fuzz/corpus/first$' "$WORK/out" || ! grep -q '^second ran: ' "$WORK/out"; then
    fail "statuses $1 $2: not every target ran, or the seed corpus was not passed"
  fi
}

run_case 0 0
if [[ $rc -ne 0 ]]; then
  fail "two passing targets failed the check"
fi

run_case 77 0
if [[ $rc -eq 0 ]]; then
  fail "a failure in the first target passed"
fi
if ! grep -qF 'FAILED: dsd-neo_fuzz_first (exit status 77)' "$WORK/out"; then
  fail "the first target's failure was not reported"
fi
if grep -qF 'FAILED: dsd-neo_fuzz_second' "$WORK/out"; then
  fail "a passing target was reported as failed"
fi

run_case 0 1
if [[ $rc -eq 0 ]]; then
  fail "a failure in the last target passed"
fi

run_case 77 1
if [[ $rc -eq 0 ]]; then
  fail "two failing targets passed"
fi
if ! grep -qF 'FAILED: dsd-neo_fuzz_first (exit status 77)' "$WORK/out" ||
  ! grep -qF 'FAILED: dsd-neo_fuzz_second (exit status 1)' "$WORK/out"; then
  fail "not every failure was reported"
fi

if [[ $failures -ne 0 ]]; then
  echo "TOOLS_FUZZ_SMOKE: $failures failure(s)" >&2
  exit 1
fi
echo "TOOLS_FUZZ_SMOKE: OK"
