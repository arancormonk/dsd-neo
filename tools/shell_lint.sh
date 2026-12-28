#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/shell_lint.sh [--] [files...]

Runs shellcheck and shfmt in diff/check mode for repository shell scripts.
When no files are supplied, tracked shell scripts and git hooks are checked.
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

if ! command -v shellcheck > /dev/null 2>&1; then
  echo "shellcheck not found. Install shellcheck to run shell linting." >&2
  exit 1
fi
if ! command -v shfmt > /dev/null 2>&1; then
  echo "shfmt not found. Install shfmt to run shell formatting checks." >&2
  exit 1
fi

if [[ ${#FILES[@]} -eq 0 ]]; then
  # Raw names (-z): git otherwise quotes one with non-ASCII bytes, quotes or tabs, and a
  # quoted name is no file, so it would drop out below unchecked. Sorted as bytes: a locale can
  # hold two different names equal, and -u then drops one.
  mapfile -d '' -t FILES < <(
    {
      git ls-files -z '*.sh' '.githooks/*'
      git ls-files -z --others --exclude-standard -- '*.sh' '.githooks/*'
      git grep -zIl '^#!.*sh' -- ':!build/**' ':!src/third_party/**' ':!vcpkg_installed/**' || true
    } | LC_ALL=C sort -zu
  )
fi

FILTERED=()
for f in "${FILES[@]}"; do
  case "$f" in
    build/* | src/third_party/* | vcpkg_installed/*) continue ;;
  esac
  if [[ -f "$f" ]]; then
    FILTERED+=("$f")
  fi
done

if [[ ${#FILTERED[@]} -eq 0 ]]; then
  echo "No shell scripts to lint."
  exit 0
fi

LOG_FILE=".shell-lint.local.out"
set +e
# One brace group reports only its last command's status, so shellcheck's
# verdict was discarded and only shfmt could fail the lint. Run and score them
# separately.
{
  echo "shellcheck files: ${#FILTERED[@]}"
  # -x follows the `# shellcheck source=` directives. Without it a script is
  # clean only while whatever it sources happens to be in the same file list, so
  # changing one of these scripts alone failed the lint on SC1091.
  shellcheck -x "${FILTERED[@]}"
} 2>&1 | tee "$LOG_FILE"
shellcheck_rc=${PIPESTATUS[0]}
{
  echo "shfmt files: ${#FILTERED[@]}"
  shfmt -d -i 2 -ci -sr "${FILTERED[@]}"
} 2>&1 | tee -a "$LOG_FILE"
shfmt_rc=${PIPESTATUS[0]}
set -e
rc=0
if [[ $shellcheck_rc -ne 0 ]]; then
  rc=$shellcheck_rc
elif [[ $shfmt_rc -ne 0 ]]; then
  rc=$shfmt_rc
fi

if [[ $rc -eq 0 ]]; then
  echo "Shell lint completed. Full output in $LOG_FILE"
else
  echo "Shell lint failed. See $LOG_FILE for details." >&2
fi
exit "$rc"
