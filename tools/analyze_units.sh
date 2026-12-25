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
  --without-qt    The machine has no Qt 6: read build/analysis-noqt for host. What
                  it leaves out is named in a note.
  --build-dir DIR Read this build tree, configured already, for the one
                  configuration --configs names.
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
BUILD_DIR=""
JOBS_ARGS=()
FILES=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --tool | --configs | --jobs | --files-from | --build-dir)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      case "$1" in
        --tool) TOOL="$2" ;;
        --configs) CONFIGS="$2" ;;
        --jobs) JOBS_ARGS=(--jobs "$2") ;;
        --files-from) FILES_FROM="$2" ;;
        --build-dir)
          BUILD_DIR="$2"
          PREPARE=0
          ;;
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
  # Not mapfile on the file: it takes one it cannot read for an empty list.
  if ! listed=$(cat -- "$FILES_FROM"); then
    echo "Cannot read the list of changed files: $FILES_FROM" >&2
    exit 2
  fi
  if [[ -n "$listed" ]]; then
    mapfile -t listed_files <<< "$listed"
    FILES+=("${listed_files[@]}")
  fi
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

if [[ -n "$BUILD_DIR" && ${#configs[@]} -ne 1 ]]; then
  echo "--build-dir needs --configs with one configuration" >&2
  exit 2
fi

rc=0
for config in "${configs[@]}"; do
  prepare_args=()
  verify_args=()
  # CI has every library, so its builds may leave nothing out.
  if [[ "${CI:-}" == true ]]; then
    verify_args=(--require-all)
  fi
  case "$config" in
    host) dir=build/analysis tag="" ;;
    headless) dir=build/analysis-headless tag=headless ;;
    fuzz) dir=build/analysis-fuzz tag=fuzz ;;
    ndk) dir=build/analysis-ndk tag=ndk ;;
    *)
      echo "Unknown configuration: $config" >&2
      exit 2
      ;;
  esac
  if [[ "$config" == host && $WITHOUT_QT -eq 1 ]]; then
    dir=build/analysis-noqt
    prepare_args=(--without-qt)
  fi
  dir="${BUILD_DIR:-$dir}"
  echo "==> ${TOOL}: ${config} configuration (${dir})"
  if [[ $PREPARE -eq 1 ]]; then
    tools/analysis_db.sh "${JOBS_ARGS[@]}" "${prepare_args[@]}" "$config" || {
      rc=1
      continue
    }
  fi
  python3 tools/analysis/units.py verify --config "$config" --build-dir "$dir" "${verify_args[@]}" || rc=1
  if [[ $VERIFY_ONLY -eq 1 ]]; then
    echo "${TOOL}: no changed files; the ${config} configuration was only verified."
    continue
  fi
  selected=$(python3 tools/analysis/units.py select --tool "$TOOL" --config "$config" --build-dir "$dir" -- "${FILES[@]}")
  if [[ -z "$selected" ]]; then
    echo "${TOOL}: no changed translation unit belongs to the ${config} configuration."
    continue
  fi
  mapfile -t units <<< "$selected"
  DSD_ANALYSIS_BUILD_DIR="$dir" DSD_ANALYSIS_LOG_TAG="$tag" "$runner" --strict "${JOBS_ARGS[@]}" -- "${units[@]}" || rc=1
done
exit "$rc"
