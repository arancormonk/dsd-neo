#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

# Run every JVM suite of the Android app's Kotlin, in parallel groups. The
# suites come from tests/android/run_jvm_tests.py itself, so a new one is run
# without being named here. The tools are always required: a missing compiler is a
# failure, never a run that tested nothing and passed.

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

# shellcheck source=tools/lib/jobs.sh
source "$ROOT_DIR/tools/lib/jobs.sh"

RUNNER=tests/android/run_jvm_tests.py
GROUPS_WANTED=4
# One group's peak: a Kotlin compile (a 512 MB heap plus the compiler's own memory), then the tests' small JVMs.
MB_PER_GROUP=1200

usage() {
  cat << 'USAGE'
Usage: tools/android_jvm_tests.sh [--jobs N]

Runs all suites of tests/android/run_jvm_tests.py in four parallel groups (fewer
when memory is short), waits for every group, and prints the output of each one
that failed. Fails when Java or the Kotlin compiler is missing. --jobs N runs at
most N groups at once.
USAGE
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --jobs)
      if [[ ! "${2:-}" =~ ^[1-9][0-9]*$ ]]; then
        echo "--jobs needs a number of groups" >&2
        exit 2
      fi
      if [[ $2 -lt $GROUPS_WANTED ]]; then
        GROUPS_WANTED=$2
      fi
      shift 2
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if ! listed=$(python3 "$RUNNER" --list-suites); then
  echo "android-jvm-tests: $RUNNER could not list its suites." >&2
  exit 1
fi
mapfile -t SUITES <<< "${listed//$'\r'/}"
if [[ -z "${SUITES[0]}" ]]; then
  echo "android-jvm-tests: $RUNNER lists no suites; nothing was tested." >&2
  exit 1
fi

WORK=$(mktemp -d)
PIDS=()
cleanup() {
  local pid
  for pid in "${PIDS[@]}"; do
    # Negative: each group is a process group of its own, compilers and test JVMs included.
    kill -- "-$pid" 2> /dev/null || true
  done
  for pid in "${PIDS[@]}"; do
    wait "$pid" 2> /dev/null || true
  done
  rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

count=$(dsd_default_jobs "$MB_PER_GROUP")
if ((count > GROUPS_WANTED)); then
  count=$GROUPS_WANTED
fi
if ((count > ${#SUITES[@]})); then
  count=${#SUITES[@]}
fi
NAMES=()
set -m
for ((group = 0; group < count; group++)); do
  args=()
  names=""
  for ((index = group; index < ${#SUITES[@]}; index += count)); do
    args+=(--suite "${SUITES[index]}")
    names+=" ${SUITES[index]}"
  done
  NAMES+=("${names# }")
  python3 "$RUNNER" --require-tools "${args[@]}" < /dev/null > "$WORK/$group.log" 2>&1 &
  PIDS+=("$!")
done
set +m

failed=0
for ((group = 0; group < count; group++)); do
  rc=0
  wait "${PIDS[group]}" || rc=$?
  if ((rc != 0)); then
    failed=$((failed + 1))
    echo "android-jvm-tests: FAIL (rc=$rc): ${NAMES[group]}" >&2
    cat "$WORK/$group.log" >&2
  fi
done
PIDS=()

if ((failed > 0)); then
  echo "android-jvm-tests: $failed of $count groups failed." >&2
  exit 1
fi
echo "android-jvm-tests: ${#SUITES[@]} suites passed."
