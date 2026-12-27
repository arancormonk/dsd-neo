#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/cppcheck.sh without file arguments scans every tree that holds production
# C and C++: the command-line program under apps/ was missing from its targets. A
# fake cppcheck on PATH records the arguments it was called with.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v git > /dev/null 2>&1; then
  missing_tool "git not available"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

REPO="$WORK/repo"
mkdir -p "$REPO/tools" "$WORK/bin" "$WORK/pffft/include/pffft" "$WORK/tetra"
git -C "$REPO" init -q
cp "$ROOT_DIR/tools/cppcheck.sh" "$REPO/tools/"
: > "$WORK/pffft/include/pffft/pffft.h"
: > "$WORK/tetra/tea1.h"
cat > "$WORK/bin/cppcheck" << 'FAKE'
#!/usr/bin/env bash
printf '%s\n' "$@" > "$FAKE_CPPCHECK_ARGS"
FAKE
chmod +x "$WORK/bin/cppcheck"

# run_case ARGS...: the targets cppcheck was given (its trailing arguments, which
# are paths and not options or their values) are left in $WORK/targets.
run_case() {
  if ! (cd "$REPO" && PATH="$WORK/bin:$PATH" FAKE_CPPCHECK_ARGS="$WORK/args" CPPCHECK_BUILD_DIR="$WORK/cache" \
    DSD_PFFFT_SOURCE_DIR="$WORK/pffft" DSD_TETRA_CRYPTO_SOURCE_DIR="$WORK/tetra" \
    ./tools/cppcheck.sh "$@") > "$WORK/out" 2>&1; then
    cat "$WORK/out" >&2
    exit 1
  fi
  sed '1,/^--template=/d' "$WORK/args" | sort | paste -sd ' ' - > "$WORK/targets"
}

failures=0
expect_targets() {
  local got
  got=$(< "$WORK/targets")
  if [[ "$got" != "$2" ]]; then
    echo "FAIL: $1: cppcheck was given '$got', expected '$2'" >&2
    failures=$((failures + 1))
  fi
}

for mode in "" --strict; do
  run_case ${mode:+"$mode"}
  expect_targets "full tree ${mode:-default}" "android/ apps/ include/ src/"
done

run_case --strict -- apps/dsd-cli/main.c src/third_party/x/x.c
expect_targets "named files" "apps/dsd-cli/main.c"

if [[ $failures -ne 0 ]]; then
  echo "TOOLS_CPPCHECK_TARGETS: $failures failure(s)" >&2
  exit 1
fi
echo "TOOLS_CPPCHECK_TARGETS: OK"
