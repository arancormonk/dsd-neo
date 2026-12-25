#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/python_lint.sh [--] [files...]

Runs Ruff over the project's Python files with the rules and excludes in ruff.toml.
When no files are supplied, every .py file git does not ignore is checked.
USAGE
}

FILES=()
while [[ $# -gt 0 ]]; do
  case "$1" in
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

if ! command -v ruff > /dev/null 2>&1; then
  echo "ruff not found. Install with: python -m pip install --require-hashes -r .github/requirements/ruff.txt" >&2
  exit 1
fi

if [[ ${#FILES[@]} -eq 0 ]]; then
  # Git lists a file deleted and not staged, too.
  while IFS= read -r -d '' f; do
    if [[ -f "$f" ]]; then
      FILES+=("$f")
    fi
  done < <(git ls-files -z --cached --others --exclude-standard -- '*.py')
  wait "$!" || {
    echo "python-lint: git could not list the files." >&2
    exit 1
  }
  if [[ ${#FILES[@]} -eq 0 ]]; then
    echo "No Python files found in $ROOT_DIR." >&2
    exit 1
  fi
fi

# A change list also names the files the change deleted.
PRESENT=()
for f in "${FILES[@]}"; do
  if [[ -f "$f" ]]; then
    PRESENT+=("$f")
  fi
done

if [[ ${#PRESENT[@]} -eq 0 ]]; then
  echo "No Python files to lint."
  exit 0
fi

LOG_FILE=".python-lint.local.out"
set +e
{
  ruff --version &&
    echo "ruff files: ${#PRESENT[@]}" &&
    ruff check --config ruff.toml --no-cache --output-format concise -- "${PRESENT[@]}"
} 2>&1 | tee "$LOG_FILE"
rc=${PIPESTATUS[0]}
set -e

if [[ $rc -eq 0 ]]; then
  echo "Python lint completed. Full output in $LOG_FILE"
else
  echo "Python lint failed. See $LOG_FILE for details." >&2
fi
exit "$rc"
