# SPDX-License-Identifier: GPL-3.0-or-later
# shellcheck shell=bash
#
# The pre-push hook's checks over the analysis configurations. They run as
# run_check commands (tools/lib/check_runner.sh, sourced before this).

# What the hook prepared: the configurations with a database, whether the host's
# was made without Qt, and the host's build tree.
analysis_configs=()
analysis_without_qt=0
analysis_build_dir="${DSD_ANALYSIS_BUILD_DIR:-build/analysis}"

# prepare_config CONFIG JOBS REFRESH: makes the database, again when REFRESH is 1. Leaves "ready", "noqt" or "unavailable" in the state file.
prepare_config() {
  local config="$1" jobs="$2" refresh="$3" out="" rc=0
  local state="${RUNNER_DIR}/config-${config}"
  local args=(--jobs "$jobs")
  if [[ $refresh -eq 1 ]]; then
    args+=(--refresh)
  fi
  out=$(tools/analysis_db.sh "${args[@]}" "$config" 2>&1) || rc=$?
  if [[ $rc -eq 0 ]]; then
    echo ready > "$state"
    return 0
  fi
  printf '%s\n' "$out"
  if [[ $rc -ne 77 ]]; then
    return "$rc"
  fi
  runner_note_skipped "the changed files of the ${config} configuration: ${out}"
  echo unavailable > "$state"
  if [[ "$config" == host ]]; then
    # CMake or Ninja may be what is missing, and then this is unavailable too.
    rc=0
    tools/analysis_db.sh "${args[@]}" --without-qt host || rc=$?
    case $rc in
      0) echo noqt > "$state" ;;
      77) ;;
      *) return "$rc" ;;
    esac
  fi
}

# run_units TOOL JOBS FILES...: the tool in the prepared configurations it runs in.
run_units() {
  local tool="$1" jobs="$2" config="" list=""
  shift 2
  for config in "${analysis_configs[@]}"; do
    case "$tool:$config" in
      iwyu:ndk | gcc-fanalyzer:ndk | gcc-fanalyzer:fuzz) ;;
      *) list+="${list:+,}$config" ;;
    esac
  done
  if [[ -z "$list" ]]; then
    echo "${tool}: no prepared configuration runs it."
    return 0
  fi
  local args=(--tool "$tool" --configs "$list" --no-prepare --jobs "$jobs")
  if [[ $analysis_without_qt -eq 1 ]]; then
    args+=(--without-qt)
  fi
  tools/analyze_units.sh "${args[@]}" "$@"
}

# The rules and exceptions hold, and each prepared configuration compiles every
# file that belongs to it, changed or not.
verify_configs() {
  local config="" rc=0
  python3 tools/analysis/units.py inventory || rc=1
  for config in "${analysis_configs[@]}"; do
    if [[ "$config" == host && $analysis_without_qt -eq 1 ]]; then
      continue
    fi
    if [[ "$config" == host ]]; then
      python3 tools/analysis/units.py verify --config host --build-dir "$analysis_build_dir" || rc=1
    else
      python3 tools/analysis/units.py verify --config "$config" || rc=1
    fi
  done
  return "$rc"
}
