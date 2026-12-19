# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
# shellcheck shell=bash
#
# Which scan-build reports tools/scan_build.sh --strict counts.
#
# scan-build's --exclude drops a report only when the file its bug ends in lies in an excluded directory; it still
# analyzes the excluded sources. A fetched dependency (pffft-neo) whose code reaches one of Clang's intrinsic headers
# can therefore leave a report that ends in that header, from code the build only compiles. Excluding Clang's include
# directory would also hide real bugs of project code that end there (a bad pointer reaching _mm256_loadu_ps()), so the
# reports left out of the count are matched narrowly; they stay in the HTML output.

# The two Clang header functions that pass an uninitialized value to their builtin on purpose (cetintrin.h's
# _rdsspd_i32() and _rdsspq_i64(); the header silences -Wuninitialized for it): every file that includes <immintrin.h>
# reports them as "Uninitialized argument value" under -analyze-headers.
scan_report_is_cet_header_false_positive() {
  local report=$1 resource_dir=$2
  [[ -n "$resource_dir" ]] &&
    grep -q -F -x "<!-- BUGFILE $resource_dir/include/cetintrin.h -->" "$report" &&
    grep -q -F -x "<!-- BUGTYPE Uninitialized argument value -->" "$report" &&
    grep -q -E -x "<!-- FUNCTIONNAME _rdssp(d_i32|q_i64) -->" "$report"
}

# Whether @p file lies inside one of the directories that follow it. A path with a "." or ".." component (a unit
# including "../project/caller.h" from a dependency directory) is in none of them: it is not resolved here, so it
# cannot be told apart from project code.
scan_path_is_under() {
  local file=$1 dir
  shift
  case "/$file/" in
    */./* | */../*) return 1 ;;
  esac
  for dir in "$@"; do
    dir=${dir%/}
    if [[ -n "$dir" && "$file" == "$dir/"* ]]; then
      return 0
    fi
  done
  return 1
}

# Prints @p path with every symlink resolved, and fails when it does not exist: GNU realpath -e, else Python (macOS's
# realpath has no -e); without either it fails, so the caller counts the report.
scan_canonical_path() {
  local path=$1
  if realpath -e -- / > /dev/null 2>&1; then
    realpath -e -- "$path" 2> /dev/null
    return
  fi
  if command -v python3 > /dev/null 2>&1; then
    python3 -c 'import os, sys
path = sys.argv[1]
if not os.path.exists(path):
    sys.exit(1)
print(os.path.realpath(path))' "$path" 2> /dev/null
    return
  fi
  return 1
}

# Whether @p file lies inside one of the directories that follow it both as written (scan_path_is_under) and with every
# symlink resolved, the directories resolved too (scan_canonical_path). A file that does not resolve is in none of them; so is one reached through a symlink that leads out of the directory (a dependency's header that
# links to project code).
scan_file_is_under() {
  local file=$1 resolved dir
  shift
  scan_path_is_under "$file" "$@" || return 1
  resolved=$(scan_canonical_path "$file") || return 1
  for dir in "$@"; do
    [[ -n "$dir" ]] || continue
    dir=$(scan_canonical_path "$dir") || continue
    if [[ "$resolved" == "$dir/"* ]]; then
      return 0
    fi
  done
  return 1
}

# A report that ends in Clang's own headers and whose every step lies in an excluded dependency source or in those
# headers, with at least one in a dependency: dependency code reaching an intrinsic. A report with any step in another
# file, or whose path names no file (a single-file report), counts. Arguments: the report, Clang's resource
# directory, then the excluded dependency directories.
scan_report_is_dependency_only() {
  local report=$1 resource_dir=$2 bug_file file in_dependency=0
  shift 2
  local -a files
  [[ -n "$resource_dir" ]] || return 1
  bug_file=$(sed -n 's/^<!-- BUGFILE \(.*\) -->$/\1/p' "$report" | head -n 1)
  scan_file_is_under "$bug_file" "$resource_dir/include" || return 1
  mapfile -t files < <(grep -o '<h4 class=FileName>[^<]*' "$report" | sed 's/^<h4 class=FileName>//')
  [[ ${#files[@]} -gt 0 ]] || return 1
  for file in "${files[@]}"; do
    if scan_file_is_under "$file" "$resource_dir/include"; then
      continue
    fi
    if scan_file_is_under "$file" "$@"; then
      in_dependency=1
      continue
    fi
    return 1
  done
  [[ $in_dependency -eq 1 ]]
}
