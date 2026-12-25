#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/android_jvm_tests.sh runs every suite tests/android/run_jvm_tests.py lists, once each, in parallel groups that
# always require the tools. With a stand-in runner this checks the grouping, that a failing group fails the run with its
# output and only its output, that every group is waited for, and that a run that tested nothing never passes. The real
# runner's list is checked against its own table at the end.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v git > /dev/null 2>&1 || ! command -v python3 > /dev/null 2>&1; then
  missing_tool "git or python3 not available"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
REPO=$WORK/repo
mkdir -p "$REPO/tools/lib" "$REPO/tests/android"
git -C "$REPO" init -q
cp "$ROOT_DIR/tools/android_jvm_tests.sh" "$REPO/tools/"
cp "$ROOT_DIR/tools/lib/jobs.sh" "$REPO/tools/lib/"

# The stand-in logs each call's arguments. FAKE_SUITES is its list; the suite FAKE_FAIL names fails after the others are
# done, with FAKE_RC.
cat > "$REPO/tests/android/run_jvm_tests.py" << 'EOF_FAKE'
import os
import sys
import time

if "--list-suites" in sys.argv:
    print(os.environ["FAKE_SUITES"].replace(" ", "\n"))
    sys.exit(int(os.environ.get("FAKE_LIST_RC", "0")))
suites = [value for flag, value in zip(sys.argv, sys.argv[1:]) if flag == "--suite"]
print("output of", *suites)
failing = os.environ.get("FAKE_FAIL") in suites
if failing:
    time.sleep(0.5)
with open(os.environ["FAKE_LOG"], "a", encoding="utf-8") as log:
    log.write(" ".join(sys.argv[1:]) + "\n")
sys.exit(int(os.environ.get("FAKE_RC", "1")) if failing else 0)
EOF_FAKE

failures=0
fail() {
  echo "FAIL: $*" >&2
  failures=$((failures + 1))
}

export FAKE_LOG=$WORK/log
run() { # run EXPECTED_STATUS [ARGS...]; the output goes to $WORK/out
  local expected=$1 status=0
  shift
  : > "$FAKE_LOG"
  (cd "$REPO" && tools/android_jvm_tests.sh "$@") > "$WORK/out" 2>&1 || status=$?
  if ((status != expected)); then
    fail "exited $status instead of $expected ($*)"
    cat "$WORK/out" >&2
  fi
}
suites_run() { grep -o -- '--suite [a-z]*' "$FAKE_LOG" | cut -d' ' -f2 | sort | tr '\n' ' '; }

export FAKE_SUITES="a b c d e f g h i"
run 0
[[ $(suites_run) == "a b c d e f g h i " ]] || fail "not every suite ran once: $(suites_run)"
groups=$(wc -l < "$FAKE_LOG")
((groups >= 1 && groups <= 4)) || fail "$groups groups"
[[ $(grep -c -- '--require-tools' "$FAKE_LOG") -eq $groups ]] || fail "a group did not require the tools"
grep -q '9 suites passed' "$WORK/out" || fail "no count of what passed"

# Fewer suites than groups: no empty group, which the runner would read as every suite.
run 0 --jobs 1
[[ $(wc -l < "$FAKE_LOG") -eq 1 ]] || fail "--jobs 1 ran more than one group"
[[ $(suites_run) == "a b c d e f g h i " ]] || fail "--jobs 1 left suites out: $(suites_run)"
run 2 --jobs 0

FAKE_SUITES="a b" run 0
[[ $(suites_run) == "a b " ]] || fail "two suites ran as: $(suites_run)"

# A failure in any group fails the run; the other groups still finish, and only the failing one's output is shown.
for suite in a d i; do
  FAKE_FAIL=$suite run 1
  [[ $(suites_run) == "a b c d e f g h i " ]] || fail "a failure in $suite cut the run short: $(suites_run)"
  [[ $(grep -c '^output of' "$WORK/out") -eq 1 ]] || fail "a failure in $suite printed other groups too"
  grep -q "^output of.* $suite\b" "$WORK/out" || fail "a failure in $suite did not print its group's output"
done

# The runner's "tools missing" status is a failure here, never a skip that reads as a pass.
FAKE_FAIL=a FAKE_RC=77 run 1

FAKE_SUITES="" run 1
grep -q 'lists no suites' "$WORK/out" || fail "an empty suite list was not named"
FAKE_LIST_RC=3 run 1
run 2 --unknown

listed=$(python3 "$ROOT_DIR/tests/android/run_jvm_tests.py" --list-suites | tr -d '\r')
known=$(cd "$ROOT_DIR/tests/android" && python3 -B -c 'import run_jvm_tests; print("\n".join(run_jvm_tests.SUITES))' | tr -d '\r')
[[ -n "$listed" && "$listed" == "$known" ]] || fail "--list-suites does not list the runner's suites"

if ((failures > 0)); then
  exit 1
fi
echo "Android JVM test groups: OK"
