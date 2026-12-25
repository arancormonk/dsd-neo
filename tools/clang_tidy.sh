#!/usr/bin/env bash
set -euo pipefail

# Run clang-tidy locally in a way that mirrors CI:
# - Ensures a compile_commands.json database exists (dev-debug preset)
# - Analyzes translation units in the compilation database using the repo's .clang-tidy
# - Fails if any diagnostics are emitted as errors (WarningsAsErrors), or if clang-tidy can't process a file

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/clang_tidy.sh [--strict] [--all-commands] [--jobs N] [--] [files...]

Options:
  --strict        Fail when a requested file is not in the compilation database.
  --all-commands  Keep every compile command for each file rather than the single
                  best-scoring one. Note: if a source file appears multiple times
                  in the compilation database (e.g., built for multiple targets),
                  clang-tidy may process it multiple times and its progress
                  counter can exceed the unique file count.
  --jobs N        Number of translation units analyzed at once. Overrides
                  DSD_CLANG_TIDY_JOBS; without either, the CPU count, capped by
                  the available memory at about 1 GB per worker.

Arguments:
  files...        Optional list of translation units to analyze (e.g., src/foo.c).
                  When omitted, analyzes all translation units in the compilation
                  database. Non-translation-unit paths (e.g., headers) are ignored.

Environment:
  DSD_CLANG_TIDY_JOBS  Default parallelism when --jobs is not given (each
                       worker is one clang-tidy process, roughly 200 MB).
USAGE
}

STRICT=0
ALL_COMMANDS=0
JOBS="${DSD_CLANG_TIDY_JOBS:-}"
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

if ! command -v clang-tidy > /dev/null 2>&1; then
  echo "clang-tidy not found. Please install it (e.g., apt-get install clang-tidy)." >&2
  exit 1
fi
if ! command -v python3 > /dev/null 2>&1; then
  echo "python3 not found. Please install python3." >&2
  exit 1
fi
if ! command -v rg > /dev/null 2>&1; then
  echo "ripgrep (rg) not found. Please install it (e.g., apt-get install ripgrep)." >&2
  exit 1
fi

# Sized by memory as well as cores: a worker here holds a few hundred MB on an
# ordinary translation unit and close to a gigabyte on the Qt ones, and a worker
# the OOM killer takes now fails the run rather than passing quietly.
# shellcheck source=tools/lib/jobs.sh
source "$ROOT_DIR/tools/lib/jobs.sh"
if [[ -z "$JOBS" ]]; then
  JOBS=$(dsd_default_jobs 1024)
  dsd_report_jobs clang-tidy 1024 "$JOBS"
fi
if [[ ! "$JOBS" =~ ^[1-9][0-9]*$ ]]; then
  echo "Invalid jobs value: $JOBS" >&2
  exit 2
fi

# shellcheck source=tools/lib/compile_db_path.sh
source "$SCRIPT_DIR/lib/compile_db_path.sh"
dsd_find_compile_db

# Always analyze against a rewritten database (tools/analysis/clang_tidy_units.py).
TIDY_PDB_DIR=$(mktemp -d 2> /dev/null || mktemp -d -t dsd-neo-clang-tidy)
trap 'rm -rf "$TIDY_PDB_DIR" 2>/dev/null || true' EXIT

# The rewritten database and the file list come from the same python run; a
# process substitution would hide its exit status behind mapfile's, and an empty
# list then reads as "nothing to analyze" and exits 0.
TIDY_TU_LIST="$TIDY_PDB_DIR/translation-units.txt"
if ! python3 "$SCRIPT_DIR/analysis/clang_tidy_units.py" "$PDB_FILE" "$ROOT_DIR" "$TIDY_PDB_DIR" "$ALL_COMMANDS" \
  "$STRICT" "${REQUESTED_FILES[@]}" > "$TIDY_TU_LIST"; then
  echo "clang-tidy: failed to build the translation-unit list from $PDB_FILE." >&2
  exit 1
fi
mapfile -t FILES < "$TIDY_TU_LIST"
if [ ${#FILES[@]} -eq 0 ]; then
  if [[ ${#REQUESTED_FILES[@]} -gt 0 ]]; then
    echo "clang-tidy: NOTE: none of the requested paths are in the compilation database; nothing was analyzed."
  else
    echo "No source files found to analyze."
  fi
  exit 0
fi

echo "Using compilation database: $TIDY_PDB_DIR"
echo "Analyzing ${#FILES[@]} files with clang-tidy (${JOBS} at a time)..."
echo "clang-tidy version:"
clang-tidy --version | sed -n '1,2p'

# Run clang-tidy with project config and capture output
LOG_FILE=$(dsd_analysis_log .clang-tidy)
CONFIG_FILE=".clang-tidy"

if [[ -f "$CONFIG_FILE" ]]; then
  CFG_PATH=$(readlink -f "$CONFIG_FILE" 2> /dev/null || echo "$CONFIG_FILE")
  echo "Using config file: $CFG_PATH"
else
  echo "Config file not found: $CONFIG_FILE (clang-tidy will use built-in defaults)"
fi

# One clang-tidy process per translation unit, JOBS at a time. A single
# clang-tidy invocation works through its files one after another on one core,
# which is where the wall-clock time of a large change goes.
python3 "$SCRIPT_DIR/analysis/run_clang_tidy.py" "$TIDY_PDB_DIR" "$CONFIG_FILE" "$LOG_FILE" "$JOBS" "${FILES[@]}"

# Fail on error diagnostics (WarningsAsErrors) and on clang-tidy processing failures.
if rg -n "error:" "$LOG_FILE" > /dev/null; then
  echo "clang-tidy emitted diagnostics treated as errors. See $LOG_FILE for details." >&2
  echo "Summary (errors by check):" >&2
  # A header diagnostic now appears once per translation unit that includes
  # the header; count each distinct diagnostic once.
  rg --no-line-number "error:.*\\[[^]]+\\]$" "$LOG_FILE" | sort -u | sed -E 's/.*\[([^]]+)\]$/\1/' | awk -F',' '{print $1}' | sort | uniq -c | sort -nr >&2
  exit 1
fi
if rg -n "^Error while processing " "$LOG_FILE" > /dev/null; then
  echo "clang-tidy failed to process one or more files. See $LOG_FILE for details." >&2
  rg -n "^Error while processing " "$LOG_FILE" >&2 || true
  exit 1
fi
# The run has to have reached every translation unit it was given: a killed
# worker or an interrupted run leaves a log that is silent rather than wrong.
if ! rg -n "^clang-tidy summary: analyzed=${#FILES[@]} of ${#FILES[@]} " "$LOG_FILE" > /dev/null; then
  echo "clang-tidy did not analyze all ${#FILES[@]} translation unit(s). See $LOG_FILE for details." >&2
  rg -n "^clang-tidy summary: " "$LOG_FILE" >&2 || echo "clang-tidy: the run did not finish (no summary line)." >&2
  exit 1
fi

echo "clang-tidy clean for error diagnostics. Full output in $LOG_FILE"
