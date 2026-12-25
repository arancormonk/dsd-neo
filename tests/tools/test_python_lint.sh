#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/python_lint.sh fails on a Ruff finding, whether it finds the files itself or is given them, leaves vendored
# code out, and fails when Ruff is missing or cannot run. The cases run the real script and the project's ruff.toml in
# a throwaway repository. A fake Ruff on PATH stands in for the script's own handling of files, status and version, so
# those cases run everywhere. The cases on what ruff.toml selects and leaves out need the real one: without it they are
# left out, unless --require-ruff, for the job that installs the pinned Ruff, makes that a failure.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v git > /dev/null 2>&1; then
  missing_tool "git not available"
fi

REQUIRE_RUFF=0
if [[ "${1:-}" == "--require-ruff" ]]; then
  REQUIRE_RUFF=1
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

REPO="$WORK/repo"
mkdir -p "$REPO/src/third_party" "$WORK/no-ruff" "$WORK/fake-ruff"
git -C "$REPO" init -q
cp "$ROOT_DIR/ruff.toml" "$REPO/ruff.toml"

failures=0
fail() {
  echo "FAIL: $1" >&2
  if [[ -f "$WORK/out" ]]; then
    cat "$WORK/out" >&2
  fi
  failures=$((failures + 1))
}

# Runs the script in the throwaway repository with PATH $1 and the arguments after it: status in $rc, output in
# $WORK/out.
run_lint() {
  local path="$1"
  shift
  rc=0
  (cd "$REPO" && PATH="$path" "$BASH" "$ROOT_DIR/tools/python_lint.sh" "$@") > "$WORK/out" 2>&1 || rc=$?
}

# A PATH with the commands the script needs and no Ruff.
for tool in git tee cat; do
  ln -s "$(command -v "$tool")" "$WORK/no-ruff/$tool"
done

printf 'def pairs(a, b):\n    return list(zip(a, b, strict=True))\n' > "$REPO/clean.py"
git -C "$REPO" add clean.py ruff.toml

run_lint "$WORK/no-ruff"
if [[ $rc -eq 0 ]]; then
  fail "a missing ruff passed"
fi
grep -qF "ruff not found" "$WORK/out" || fail "a missing ruff was not named"
run_lint "$WORK/no-ruff" gone.py
if [[ $rc -eq 0 ]]; then
  fail "a missing ruff passed with no file left to lint"
fi

# The fake reports a finding for a file that holds the word FINDING, as Ruff does with status 1, or does not run at all.
cat > "$WORK/fake-ruff/ruff" << FAKE
#!$BASH
if [[ -n "\${FAKE_RUFF_BROKEN:-}" ]]; then
  exit 127
fi
if [[ "\$1" == "--version" ]]; then
  echo "ruff 9.9.9"
  exit 0
fi
rc=0
while [[ "\$1" != "--" ]]; do shift; done
shift
for file in "\$@"; do
  echo "fake ruff read \$file"
  if [[ "\$(< "\$file")" == *FINDING* ]]; then
    rc=1
  fi
done
exit "\$rc"
FAKE
chmod +x "$WORK/fake-ruff/ruff"
fake_path="$WORK/fake-ruff:$WORK/no-ruff"

run_lint "$fake_path"
if [[ $rc -ne 0 ]]; then
  fail "a clean tree failed"
fi
grep -qF "ruff 9.9.9" "$WORK/out" || fail "ruff's version was not printed"
grep -qF "fake ruff read clean.py" "$WORK/out" || fail "the tracked file was not checked"

export FAKE_RUFF_BROKEN=1
run_lint "$fake_path"
unset FAKE_RUFF_BROKEN
if [[ $rc -eq 0 ]]; then
  fail "a ruff that does not run passed"
fi

printf '# FINDING\n' > "$REPO/finding.py"
run_lint "$fake_path" finding.py
if [[ $rc -eq 0 ]]; then
  fail "a finding in a named file passed"
fi
run_lint "$fake_path" clean.py
if [[ $rc -ne 0 ]]; then
  fail "a file that was not named failed the run"
fi
git -C "$REPO" add finding.py
run_lint "$fake_path"
if [[ $rc -eq 0 ]]; then
  fail "a finding in a tracked file passed"
fi
git -C "$REPO" rm -q --cached finding.py

# A change list names deleted files, too.
run_lint "$fake_path" gone.py clean.py
if [[ $rc -ne 0 ]]; then
  fail "a deleted file in the list failed the run"
fi

# A tree with no Python file means the listing went wrong.
mkdir "$WORK/aside"
mv "$REPO/clean.py" "$REPO/finding.py" "$WORK/aside/"
run_lint "$fake_path"
if [[ $rc -eq 0 ]] || ! grep -q "No Python files" "$WORK/out"; then
  fail "a run that found no file passed, or failed for another reason"
fi
mv "$WORK/aside/clean.py" "$REPO/clean.py"

# A listing that breaks off is not the list.
mkdir "$WORK/broken-git"
cat > "$WORK/broken-git/git" << FAKE
#!$BASH
if [[ "\$1" == ls-files ]]; then
  printf 'clean.py\\0'
  exit 1
fi
exec "$(command -v git)" "\$@"
FAKE
chmod +x "$WORK/broken-git/git"
run_lint "$WORK/broken-git:$fake_path"
if [[ $rc -eq 0 ]] || ! grep -q "could not list" "$WORK/out"; then
  fail "a listing that failed halfway passed"
fi

finish() {
  if [[ $failures -ne 0 ]]; then
    echo "TOOLS_PYTHON_LINT: $failures failure(s)" >&2
    exit 1
  fi
  echo "TOOLS_PYTHON_LINT: OK$1"
  exit 0
}

if ! command -v ruff > /dev/null 2>&1; then
  if [[ $REQUIRE_RUFF -eq 1 ]]; then
    fail "ruff not available (--require-ruff)"
  fi
  finish " (without the ruff.toml cases: ruff not available)"
fi

run_lint "$PATH"
if [[ $rc -ne 0 ]]; then
  fail "a clean file failed"
fi
grep -qF "$(ruff --version)" "$WORK/out" || fail "ruff's version was not printed"

# One finding per rule group: an unused import, a syntax error, a zip() that does not say what a length mismatch means.
printf 'import os\n' > "$REPO/unused.py"
printf 'def broken(:\n' > "$REPO/syntax.py"
printf 'def pairs(a, b):\n    return list(zip(a, b))\n' > "$REPO/zip.py"
while read -r file rule; do
  run_lint "$PATH" "$file"
  if [[ $rc -eq 0 ]]; then
    fail "$file passed when named"
  fi
  grep -qE "$file:.*$rule" "$WORK/out" || fail "$file: no $rule finding"
done << 'CASES'
unused.py F401
syntax.py syntax
zip.py B905
CASES

# A whole-tree run takes in a file git does not track yet: the preflight checks those.
run_lint "$PATH"
if [[ $rc -eq 0 ]]; then
  fail "a whole-tree run passed over untracked files"
fi

# Vendored code is left out, found or named.
mv "$REPO/unused.py" "$REPO/src/third_party/vendored.py"
rm "$REPO/syntax.py" "$REPO/zip.py"
git -C "$REPO" add src/third_party/vendored.py
run_lint "$PATH"
if [[ $rc -ne 0 ]]; then
  fail "a whole-tree run checked vendored code"
fi
run_lint "$PATH" src/third_party/vendored.py
if [[ $rc -ne 0 ]]; then
  fail "vendored code was checked when named"
fi

finish ""
