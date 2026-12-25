#!/usr/bin/env bash
set -euo pipefail

# Run Lizard complexity checks for project-owned code.
# Strict mode fails when any Lizard threshold warning is emitted.

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/lizard.sh [--strict] [--ccn N] [--length N] [--arguments N] [--jobs N] [--] [paths...]

Options:
  --strict       Fail when threshold warnings are emitted.
  --ccn N        Cyclomatic complexity warning threshold (default: 15).
  --length N     Function length warning threshold (default: 1000; strict: 100).
  --arguments N  Parameter count warning threshold (default: 100; strict: 10).
  --jobs N       Number of Lizard worker processes (default: 1). Lizard keeps
                 its output in file order only while single-threaded, so the
                 default stays there and callers that do not need a stable
                 report ask for workers explicitly.

Arguments:
  paths...       Optional paths to scan. Default: src include apps android, C/C++
                 and Kotlin.
USAGE
}

STRICT=0
CCN=15
LENGTH=1000
ARGUMENTS=100
CCN_SET=0
LENGTH_SET=0
ARGUMENTS_SET=0
JOBS=""
TARGETS=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --strict)
      STRICT=1
      shift
      ;;
    --jobs)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --jobs" >&2
        exit 2
      fi
      JOBS="$2"
      shift 2
      ;;
    --ccn)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --ccn" >&2
        exit 2
      fi
      CCN="$2"
      CCN_SET=1
      shift 2
      ;;
    --length)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --length" >&2
        exit 2
      fi
      LENGTH="$2"
      LENGTH_SET=1
      shift 2
      ;;
    --arguments)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --arguments" >&2
        exit 2
      fi
      ARGUMENTS="$2"
      ARGUMENTS_SET=1
      shift 2
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    --)
      shift
      TARGETS+=("$@")
      break
      ;;
    -*)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      TARGETS+=("$1")
      shift
      ;;
  esac
done

if [[ $STRICT -eq 1 ]]; then
  # Keep the current maximum CCN as the strict ceiling, but make length and
  # parameter-count budgets useful enough to catch future growth.
  [[ $CCN_SET -eq 0 ]] && CCN=15
  [[ $LENGTH_SET -eq 0 ]] && LENGTH=100
  [[ $ARGUMENTS_SET -eq 0 ]] && ARGUMENTS=10
fi

if ! command -v lizard > /dev/null 2>&1; then
  echo "lizard not found. Install with: python -m pip install lizard." >&2
  exit 1
fi

if [[ ${#TARGETS[@]} -eq 0 ]]; then
  TARGETS=(src include apps android)
fi

# Lizard switches its pool from map to imap_unordered as soon as -t is above 1,
# which reorders the report. CI uploads that report as an artifact, so the
# default is one worker and parallelism is opt-in.
if [[ -z "$JOBS" ]]; then
  JOBS=1
fi
if [[ ! "$JOBS" =~ ^[1-9][0-9]*$ ]]; then
  echo "Invalid jobs value: $JOBS" >&2
  exit 2
fi

LOG_FILE=".lizard.local.out"
ARGS=(
  -l cpp
  -l kotlin
  -t "$JOBS"
  -C "$CCN"
  -L "$LENGTH"
  -a "$ARGUMENTS"
  -x "build/*"
  -x "./build/*"
  -x "src/third_party/*"
  -x "./src/third_party/*"
  -x "android/third_party/*"
  -x "./android/third_party/*"
)

if [[ $STRICT -eq 0 ]]; then
  ARGS+=(-i -1)
fi

# Honor local PFFFT and TETRA_crypto checkouts even when they live inside the source tree.
analysis_cache="${DSD_ANALYSIS_BUILD_DIR:-build/dev-debug}/CMakeCache.txt"
if [[ -f "$analysis_cache" ]]; then
  for dependency in DSD_PFFFT_SOURCE_DIR DSD_TETRA_CRYPTO_SOURCE_DIR; do
    dependency_source=$(sed -n "s/^$dependency:INTERNAL=//p" "$analysis_cache")
    if [[ -n "$dependency_source" ]]; then
      dependency_relative="${dependency_source#"$ROOT_DIR/"}"
      ARGS+=(-x "$dependency_source/*" -x "$dependency_relative/*" -x "./$dependency_relative/*")
    fi
  done
fi

set +e
lizard "${ARGS[@]}" "${TARGETS[@]}" 2>&1 | tee "$LOG_FILE"
rc=${PIPESTATUS[0]}
set -e

if [[ $rc -eq 0 ]]; then
  echo "Lizard completed. Full output in $LOG_FILE"
else
  echo "Lizard found threshold warnings or failed. See $LOG_FILE for details." >&2
fi

exit "$rc"
