# SPDX-License-Identifier: GPL-3.0-or-later
# shellcheck shell=bash
#
# The compilation database a per-translation-unit analyzer reads. Sets PDB_DIR and
# PDB_FILE. DSD_ANALYSIS_BUILD_DIR names the build tree; a tree named there and
# not configured is an error, because analyzing another tree's database instead
# would report on a different set of files than the caller asked about.
dsd_find_compile_db() {
  PDB_DIR="${DSD_ANALYSIS_BUILD_DIR:-build/dev-debug}"
  PDB_FILE="$PDB_DIR/compile_commands.json"
  if [[ -f "$PDB_FILE" ]]; then
    return 0
  fi
  if [[ -n "${DSD_ANALYSIS_BUILD_DIR:-}" ]]; then
    echo "$PDB_FILE not found: configure $PDB_DIR first (tools/analysis_db.sh configures the analysis trees)." >&2
    return 1
  fi
  if [[ -f compile_commands.json ]]; then
    PDB_DIR="."
    PDB_FILE="compile_commands.json"
    return 0
  fi
  echo "Configuring CMake preset 'dev-debug' to generate compile_commands.json..."
  cmake --preset dev-debug > /dev/null
}

# The log of a run: LOG_BASE.local.out, with DSD_ANALYSIS_LOG_TAG before the
# suffix so the runs over several configurations each keep theirs.
dsd_analysis_log() {
  printf '%s%s.local.out\n' "$1" "${DSD_ANALYSIS_LOG_TAG:+.$DSD_ANALYSIS_LOG_TAG}"
}
