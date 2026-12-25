#!/usr/bin/env bash
set -euo pipefail

# Run GCC's static analyzer (-fanalyzer) using compile_commands.json.
# - Supports targeted translation units
# - Excludes build/, src/third_party/, android/third_party/ and C++ translation units
# - By default, fails on analyzer diagnostics or compiler errors

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/gcc_fanalyzer.sh [--strict] [--all-commands] [--jobs N] [--] [files...]

Options:
  --strict        Add stricter GCC diagnostics and treat all compiler warnings as failures.
  --all-commands  Analyze every compile command entry (including duplicates).
  --jobs N        Number of parallel workers (default: the CPU count, capped by
                  the available memory at about 1 GB per worker).

Arguments:
  files...        Optional list of translation units to analyze (e.g., src/foo.c).
                  When omitted, analyzes all translation units in the compilation
                  database after filtering. C++ units are skipped: GCC supports
                  the analyzer on C only.
USAGE
}

STRICT=0
ALL_COMMANDS=0
JOBS=""
REQUESTED_FILES=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --strict)
      STRICT=1
      shift
      ;;
    --all-commands)
      ALL_COMMANDS=1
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
    -h | --help)
      usage
      exit 0
      ;;
    --)
      shift
      REQUESTED_FILES+=("$@")
      break
      ;;
    -*)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      REQUESTED_FILES+=("$1")
      shift
      ;;
  esac
done

if ! command -v gcc > /dev/null 2>&1; then
  echo "gcc not found. Please install GCC." >&2
  exit 1
fi
if ! command -v python3 > /dev/null 2>&1; then
  echo "python3 not found. Please install python3." >&2
  exit 1
fi

# shellcheck source=tools/lib/compile_db_path.sh
source "$SCRIPT_DIR/lib/compile_db_path.sh"
dsd_find_compile_db

# Sized by memory as well as cores: a worker here holds a few hundred MB on an
# ordinary translation unit and close to a gigabyte on the Qt ones, and a worker
# the OOM killer takes now fails the run rather than passing quietly.
# shellcheck source=tools/lib/jobs.sh
source "$ROOT_DIR/tools/lib/jobs.sh"
if [[ -z "$JOBS" ]]; then
  JOBS=$(dsd_default_jobs 1024)
  dsd_report_jobs gcc-fanalyzer 1024 "$JOBS"
fi

LOG_FILE=$(dsd_analysis_log .gcc-fanalyzer)

set +e
python3 "$SCRIPT_DIR/analysis/run_gcc_fanalyzer.py" "$PDB_FILE" "$ROOT_DIR" "$STRICT" "$ALL_COMMANDS" "$JOBS" \
  "${REQUESTED_FILES[@]}" 2>&1 | tee "$LOG_FILE"
rc=${PIPESTATUS[0]}
set -e

if [[ $rc -eq 0 ]]; then
  echo "GCC analyzer completed. Full output in $LOG_FILE"
else
  echo "GCC analyzer found issues. See $LOG_FILE for details." >&2
fi

exit "$rc"
