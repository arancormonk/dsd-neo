#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/check_install_runtime_destinations.sh without arguments listed its files
# with the pathspec 'CMakeLists.txt', which names only the one at the root: an
# install rule in any nested CMakeLists.txt was never read. The script runs in a
# throwaway repository with one malformed rule at a time.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v git > /dev/null 2>&1 || ! command -v perl > /dev/null 2>&1; then
  missing_tool "git or perl not available"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

good='install(TARGETS demo RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)'
bad='install(TARGETS demo LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)'

failures=0
fail() {
  echo "FAIL: $1" >&2
  cat "$WORK/out" >&2
  failures=$((failures + 1))
}

# run_case BAD_PATH: a repository whose other CMake files are sound and whose
# BAD_PATH (none when empty) lacks a RUNTIME destination.
rc=0
run_case() {
  local bad_path="$1" repo="$WORK/repo" path
  rm -rf "$repo"
  mkdir -p "$repo/tools"
  git -C "$repo" init -q
  cp "$ROOT_DIR/tools/check_install_runtime_destinations.sh" "$repo/tools/"
  for path in CMakeLists.txt apps/demo/CMakeLists.txt cmake/Demo.cmake "$bad_path"; do
    [[ -n "$path" ]] || continue
    mkdir -p "$repo/$(dirname -- "$path")"
    printf '%s\n' "$good" > "$repo/$path"
  done
  if [[ -n "$bad_path" ]]; then
    printf '%s\n' "$bad" > "$repo/$bad_path"
  fi
  git -C "$repo" add -A
  rc=0
  (cd "$repo" && ./tools/check_install_runtime_destinations.sh) > "$WORK/out" 2>&1 || rc=$?
}

run_case ""
if [[ $rc -ne 0 ]]; then
  fail "sound install rules failed the check"
elif ! grep -qF 'Checked 3 CMake file(s)' "$WORK/out"; then
  fail "not every CMake file was read"
fi

for path in CMakeLists.txt apps/demo/CMakeLists.txt vcpkg-ports/demo/CMakeLists.txt cmake/Demo.cmake \
  android/third_party/CMakeLists.txt "apps/caf$(printf '\303\251') two/CMakeLists.txt"; do
  run_case "$path"
  if [[ $rc -eq 0 ]]; then
    fail "a rule without RUNTIME DESTINATION in $path passed"
  elif ! grep -qF "$path:1: install(TARGETS ...) has LIBRARY/ARCHIVE DESTINATION" "$WORK/out"; then
    fail "the malformed rule in $path was not reported"
  fi
done

for path in src/third_party/demo/CMakeLists.txt android/third_party/libusb/CMakeLists.txt; do
  run_case "$path"
  if [[ $rc -ne 0 ]]; then
    fail "vendored $path was checked"
  fi
done

if [[ $failures -ne 0 ]]; then
  echo "TOOLS_CHECK_INSTALL_RUNTIME_DESTINATIONS: $failures failure(s)" >&2
  exit 1
fi
echo "TOOLS_CHECK_INSTALL_RUNTIME_DESTINATIONS: OK"
