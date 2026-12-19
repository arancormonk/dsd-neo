#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/scan_build.sh --strict leaves two kinds of scan-build report out of its count
# (tools/lib/scan_build_reports.sh). scan-build's --exclude drops a report only by the file its bug ends in, so a
# fetched dependency's code that reaches one of Clang's intrinsic headers (pffft-neo's 8-lane backend reaching
# _mm256_broadcast_ss()) left a report that failed the run. Synthetic reports in scan-build's HTML shape check that
# such a report is left out, and that a report with any step in project code, or one that names no path, still counts.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
# shellcheck source=tools/lib/scan_build_reports.sh
source "$ROOT_DIR/tools/lib/scan_build_reports.sh"
# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! scan_canonical_path / > /dev/null; then
  missing_tool "neither GNU realpath nor python3 to resolve paths"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# The files the reports name exist, as they do after a run: the classification resolves them.
WORK=$(scan_canonical_path "$WORK")
RESOURCE=$WORK/llvm/lib/clang/99
DEP=$WORK/build/_deps/fft-src
OTHER_DEP=$WORK/build/_deps/tea-src
mkdir -p "$RESOURCE/include" "$DEP/src" "$OTHER_DEP" "$WORK/repo/src/dsp" "$WORK/build/_deps/fft"
touch "$RESOURCE/include/avxintrin.h" "$DEP/src/impl.h" "$DEP/src/wide_impl.h" "$WORK/repo/src/dsp/kernel.c" \
  "$WORK/repo/src/caller.h"
failures=0

# report NAME BUGFILE FUNCTION BUGTYPE [PATH FILE...]: a report whose path visits the given files.
report() {
  local name=$1 bug_file=$2 function=$3 type=$4 file
  shift 4
  {
    echo "<!-- BUGTYPE $type -->"
    echo "<!-- BUGFILE $bug_file -->"
    echo "<!-- FUNCTIONNAME $function -->"
    echo "<!-- BUGMETAEND -->"
    for file in "$@"; do
      echo "<div class=FileNav><a href=\"#File1\">&#x2190;</a></div><h4 class=FileName>$file</h4>"
    done
  } > "$WORK/$name.html"
}

expect() {
  local want=$1 check=$2 name=$3
  shift 3
  local got=counted
  if "$check" "$WORK/$name.html" "$RESOURCE" "$@"; then
    got=dropped
  fi
  if [[ "$got" != "$want" ]]; then
    echo "FAIL: $name with $check: got $got, want $want" >&2
    failures=$((failures + 1))
  fi
}

# Dependency code reaching an intrinsic: left out, also when the dependency is one of several.
report dep_only "$RESOURCE/include/avxintrin.h" _mm256_broadcast_ss "Assigned value is uninitialized" \
  "$DEP/src/impl.h" "$DEP/src/wide_impl.h" "$RESOURCE/include/avxintrin.h"
expect dropped scan_report_is_dependency_only dep_only "$DEP"
expect dropped scan_report_is_dependency_only dep_only "$OTHER_DEP" "$DEP/"
# Not without its directory among the excluded ones.
expect counted scan_report_is_dependency_only dep_only "$OTHER_DEP"
expect counted scan_report_is_dependency_only dep_only
# A directory that only shares a prefix with the dependency's is not it.
expect counted scan_report_is_dependency_only dep_only "$WORK/build/_deps/fft"
# A dependency header that is a symlink to project code is project code.
ln -s "$WORK/repo/src/caller.h" "$DEP/src/export.h"
report symlinked "$RESOURCE/include/avxintrin.h" _mm256_broadcast_ss "Assigned value is uninitialized" \
  "$DEP/src/export.h" "$DEP/src/impl.h" "$RESOURCE/include/avxintrin.h"
expect counted scan_report_is_dependency_only symlinked "$DEP"
# So is a file that no longer exists: it cannot be resolved.
report missing "$RESOURCE/include/avxintrin.h" _mm256_broadcast_ss "Assigned value is uninitialized" \
  "$DEP/src/gone.h" "$RESOURCE/include/avxintrin.h"
expect counted scan_report_is_dependency_only missing "$DEP"
# The directory must be named as the report names its files (the build's CMakeCache and the analyzer agree), not
# only resolve to the same place.
ln -s "$DEP" "$WORK/fft-link"
expect counted scan_report_is_dependency_only dep_only "$WORK/fft-link"

# Project code on the path counts, wherever the bug ends.
report project_step "$RESOURCE/include/avxintrin.h" _mm256_loadu_ps "Dereference of null pointer" \
  "$WORK/repo/src/dsp/kernel.c" "$DEP/src/impl.h" "$RESOURCE/include/avxintrin.h"
expect counted scan_report_is_dependency_only project_step "$DEP"
# A path in Clang's headers alone, with no dependency step, counts.
report header_only "$RESOURCE/include/avxintrin.h" _mm256_loadu_ps "Dereference of null pointer" \
  "$RESOURCE/include/avxintrin.h"
expect counted scan_report_is_dependency_only header_only "$DEP"
# A project header reached from a dependency directory through ".." is not dependency code.
report dotdot "$RESOURCE/include/avxintrin.h" _mm256_broadcast_ss "Assigned value is uninitialized" \
  "$DEP/src/impl.h" "$DEP/../../../repo/src/caller.h" "$RESOURCE/include/avxintrin.h"
expect counted scan_report_is_dependency_only dotdot "$DEP"
report dot "$RESOURCE/include/avxintrin.h" _mm256_broadcast_ss "Assigned value is uninitialized" \
  "$DEP/./src/impl.h" "$RESOURCE/include/avxintrin.h"
expect counted scan_report_is_dependency_only dot "$DEP"
# A report that names no path file counts.
report no_path "$RESOURCE/include/avxintrin.h" _mm256_loadu_ps "Dereference of null pointer"
expect counted scan_report_is_dependency_only no_path "$DEP"
# A bug that ends outside Clang's headers is not this rule's.
report ends_in_dep "$DEP/src/impl.h" w8_transform "Assigned value is uninitialized" "$DEP/src/impl.h"
expect counted scan_report_is_dependency_only ends_in_dep "$DEP"
# Without Clang's resource directory nothing is left out.
if scan_report_is_dependency_only "$WORK/dep_only.html" "" "$DEP"; then
  echo "FAIL: dep_only left out without a resource directory" >&2
  failures=$((failures + 1))
fi

# cetintrin.h's two deliberate uninitialized builtin arguments, and nothing else in that header.
report cet_d "$RESOURCE/include/cetintrin.h" _rdsspd_i32 "Uninitialized argument value"
report cet_q "$RESOURCE/include/cetintrin.h" _rdsspq_i64 "Uninitialized argument value"
report cet_other "$RESOURCE/include/cetintrin.h" _incsspd "Uninitialized argument value"
report cet_type "$RESOURCE/include/cetintrin.h" _rdsspd_i32 "Dereference of null pointer"
expect dropped scan_report_is_cet_header_false_positive cet_d
expect dropped scan_report_is_cet_header_false_positive cet_q
expect counted scan_report_is_cet_header_false_positive cet_other
expect counted scan_report_is_cet_header_false_positive cet_type

if [[ $failures -ne 0 ]]; then
  exit 1
fi
echo "scan-build report classification: OK"
