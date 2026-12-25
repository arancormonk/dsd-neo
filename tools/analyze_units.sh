#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

# Runs a per-translation-unit analyzer over files, each in the configuration that
# compiles it (tools/analysis/units.py), and fails when one of them has none.

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/analyze_units.sh --tool <clang-tidy|iwyu|gcc-fanalyzer> [options] [--] [files...]

Options:
  --configs LIST  Comma-separated configurations to run (default: every one the
                  files need). Files that belong to others are left to them.
  --without-qt    The machine has no Qt 6: analyze what build/analysis-noqt compiles
                  and name the rest in a note.
  --no-prepare    The databases are ready; do not configure them.
  --files-from F  The changed files, one per line, from F. An empty list analyzes
                  nothing and still verifies the configurations; no list and no
                  arguments mean every translation unit.
  --jobs N        Parallel workers.

Arguments:
  files...        Changed files; those that are not translation units of the
                  project are ignored. When omitted, every translation unit.

Each configuration is first verified to compile all the files that belong to it,
changed or not. Logs: .<tool>[.<configuration>].local.out.
USAGE
}

TOOL=""
CONFIGS=""
PREPARE=1
WITHOUT_QT=0
FILES_FROM=""
JOBS_ARGS=()
FILES=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --tool | --configs | --jobs | --files-from)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      case "$1" in
        --tool) TOOL="$2" ;;
        --configs) CONFIGS="$2" ;;
        --jobs) JOBS_ARGS=(--jobs "$2") ;;
        --files-from) FILES_FROM="$2" ;;
      esac
      shift 2
      ;;
    --without-qt)
      WITHOUT_QT=1
      shift
      ;;
    --no-prepare)
      PREPARE=0
      shift
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    --)
      shift
      FILES+=("$@")
      break
      ;;
    -*)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      FILES+=("$1")
      shift
      ;;
  esac
done

case "$TOOL" in
  clang-tidy) runner=tools/clang_tidy.sh ;;
  iwyu) runner=tools/iwyu.sh ;;
  gcc-fanalyzer) runner=tools/gcc_fanalyzer.sh ;;
  *)
    echo "Unknown tool: ${TOOL:-none}" >&2
    usage >&2
    exit 2
    ;;
esac

VERIFY_ONLY=0
if [[ -n "$FILES_FROM" ]]; then
  mapfile -t listed_files < "$FILES_FROM"
  FILES+=("${listed_files[@]}")
  if [[ ${#FILES[@]} -eq 0 ]]; then
    VERIFY_ONLY=1
  fi
fi

# Each list goes through a variable, not a process substitution, so a failing
# selection stops the run instead of reading as an empty one.
if [[ -n "$CONFIGS" ]]; then
  IFS=, read -r -a configs <<< "$CONFIGS"
else
  listed=$(python3 tools/analysis/units.py configs --tool "$TOOL" -- "${FILES[@]}")
  configs=()
  [[ -z "$listed" ]] || mapfile -t configs <<< "$listed"
fi

rc=0
for config in "${configs[@]}"; do
  select_args=()
  prepare_args=()
  verify_args=()
  # CI installs every optional library, so nothing may be left out there.
  if [[ "${CI:-}" == true ]]; then
    verify_args=(--require-optional)
  fi
  case "$config" in
    host) dir="${DSD_ANALYSIS_BUILD_DIR:-build/analysis}" tag="" ;;
    headless) dir=build/analysis-headless tag=headless ;;
    fuzz) dir=build/fuzz-asan-debug tag=fuzz ;;
    ndk) dir=build/android-app tag=ndk ;;
    *)
      echo "Unknown configuration: $config" >&2
      exit 2
      ;;
  esac
  if [[ "$config" == host && $WITHOUT_QT -eq 1 ]]; then
    dir=build/analysis-noqt
    select_args=(--compiled-by "$dir")
    prepare_args=(--without-qt)
  fi
  echo "==> ${TOOL}: ${config} configuration (${dir})"
  if [[ $PREPARE -eq 1 ]]; then
    tools/analysis_db.sh "${JOBS_ARGS[@]}" "${prepare_args[@]}" "$config" || {
      rc=1
      continue
    }
  fi
  if [[ ${#select_args[@]} -eq 0 ]]; then
    python3 tools/analysis/units.py verify --config "$config" --build-dir "$dir" "${verify_args[@]}" || rc=1
    select_args=(--build-dir "$dir")
  fi
  if [[ $VERIFY_ONLY -eq 1 ]]; then
    echo "${TOOL}: no changed files; the ${config} configuration was only verified."
    continue
  fi
  selected=$(python3 tools/analysis/units.py select --tool "$TOOL" --config "$config" "${select_args[@]}" -- "${FILES[@]}")
  if [[ -z "$selected" ]]; then
    echo "${TOOL}: no changed translation unit belongs to the ${config} configuration."
    continue
  fi
  mapfile -t units <<< "$selected"
  DSD_ANALYSIS_BUILD_DIR="$dir" DSD_ANALYSIS_LOG_TAG="$tag" "$runner" --strict "${JOBS_ARGS[@]}" -- "${units[@]}" || rc=1
done
exit "$rc"
