#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/ci_changed_files.sh decides which files the pull-request jobs check, and a
# job whose list comes back empty skips its work and passes. Three ways the list
# came back wrong:
#  - git quotes a name with non-ASCII bytes, a quote or a tab unless asked for raw
#    (-z) output, and a quoted name matched no pattern and failed the existence
#    check, so the file dropped out of every list;
#  - a git diff that failed came back as an empty list with exit status 0;
#  - the lists were written to .ci/changed-files/ inside the checkout by
#    following any symlink the pull request had committed there, so a link to
#    /dev/null emptied a list (clang-format then checked nothing); and a
#    directory there must fail rather than swallow the list.
# A name with a newline in it cannot be carried by the line-based lists, so the
# helper must fail on it rather than drop it.
# This builds a throwaway repository and checks each case.
set -euo pipefail

ROOT_DIR=$(git rev-parse --show-toplevel)
SCRIPT="$ROOT_DIR/tools/ci_changed_files.sh"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cd "$WORK"
git init -q .
git config user.email test@example.invalid
git config user.name test
git config commit.gpgsign false
# The quoting case needs git's default quoting, whatever the global config says.
git config core.quotePath true

mkdir -p src/core docs
printf 'int base;\n' > src/core/base.c
printf 'notes\n' > docs/notes.md
git add -A
git commit -q -m base
base=$(git rev-parse HEAD)

# Odd names reach every list they belong to, raw.
odd=("src/core/caf"$'\xc3\xa9'".c" 'src/core/quote"name.c' "src/core/tab"$'\t'"name.c")
for name in "${odd[@]}"; do
  printf 'int x;\n' > "$name"
done
git add -A
git commit -q -m "odd names"
odd_head=$(git rev-parse HEAD)
GITHUB_OUTPUT="$WORK/odd.out" bash "$SCRIPT" --base "$base" --head "$odd_head" \
  --no-header-expansion --out-dir "$WORK/odd" > /dev/null
mapfile -t format_files < "$WORK/odd/format_files.txt"
mapfile -t semgrep_targets < "$WORK/odd/semgrep_targets.txt"
mapfile -t expected < <(printf '%s\n' "${odd[@]}" | sort -u)
[[ "${format_files[*]}" == "${expected[*]}" ]] || fail "format_files: ${format_files[*]}"
[[ "${semgrep_targets[*]}" == "${expected[*]}" ]] || fail "semgrep_targets: ${semgrep_targets[*]}"
grep -qx 'format_files=3' "$WORK/odd.out" || fail "format_files count: $(cat "$WORK/odd.out")"
echo "PASS raw names with non-ASCII, quote and tab"

# Planted symlinks in the default output directory do not empty the lists.
git checkout -q --detach "$base"
mkdir -p .ci/changed-files
for list in format_files.txt semgrep_targets.txt; do
  ln -s /dev/null ".ci/changed-files/$list"
done
printf 'int planted;\n' > src/core/base.c
git add -A
git commit -q -m "plant links"
planted=$(git rev-parse HEAD)
GITHUB_OUTPUT="$WORK/planted.out" bash "$SCRIPT" --base "$base" --head "$planted" \
  --no-header-expansion > /dev/null
for list in format_files.txt semgrep_targets.txt; do
  [[ ! -L ".ci/changed-files/$list" ]] || fail "$list is still a symlink"
  grep -qx 'src/core/base.c' ".ci/changed-files/$list" || fail "$list lost src/core/base.c"
done
echo "PASS symlinks planted in the output directory do not empty the lists"
git checkout -q -f --detach "$base"
git clean -q -fdx

# A file replaced by a symlink is a type change to git, and is still a changed file.
ln -sf ../../docs/notes.md src/core/base.c
git add -A
git commit -q -m "source replaced by a link"
[[ "$(git diff --name-status "$base" HEAD)" == T* ]] || fail "not a type change: $(git diff --name-status "$base" HEAD)"
GITHUB_OUTPUT="$WORK/type.out" bash "$SCRIPT" --base "$base" --head HEAD \
  --no-header-expansion --out-dir "$WORK/type" > /dev/null
for list in changed_paths.txt semgrep_targets.txt; do
  grep -qx 'src/core/base.c' "$WORK/type/$list" || fail "$list lost a file replaced by a symlink"
done
echo "PASS a file replaced by a symlink is listed"
git checkout -q -f --detach "$base"
git clean -q -fdx

# A directory, or a link to one, where a list goes fails the helper: the rename
# would put the list inside it, and the path would read as an empty list.
expect_refused() {
  local label="$1"
  local head="$2"
  if GITHUB_OUTPUT="$WORK/refused.out" bash "$SCRIPT" --base "$base" --head "$head" \
    --no-header-expansion > /dev/null 2> "$WORK/refused.err"; then
    fail "$label: exited 0"
  fi
  [[ ! -s "$WORK/refused.out" ]] || fail "$label: outputs written: $(cat "$WORK/refused.out")"
  echo "PASS $label"
}
mkdir -p .ci/changed-files/format_files.txt
printf 'x\n' > .ci/changed-files/format_files.txt/keep
printf 'int dir_case;\n' > src/core/base.c
git add -A
git commit -q -m "directory at a list path"
expect_refused "a directory at a list path fails the helper" "$(git rev-parse HEAD)"
grep -q 'is a directory' "$WORK/refused.err" || fail "directory not reported: $(cat "$WORK/refused.err")"
git checkout -q -f --detach "$base"
git clean -q -fdx
mkdir -p .ci/changed-files elsewhere
printf 'x\n' > elsewhere/keep
ln -s ../../elsewhere .ci/changed-files/format_files.txt
printf 'int dir_link_case;\n' > src/core/base.c
git add -A
git commit -q -m "link to a directory at a list path"
expect_refused "a link to a directory at a list path fails the helper" "$(git rev-parse HEAD)"
git checkout -q -f --detach "$base"
git clean -q -fdx

# A changed name with a newline in it fails the helper.
newline_name="src/core/line"$'\n'"break.c"
printf 'int newline;\n' > "$newline_name"
git add -A
git commit -q -m "newline name"
expect_refused "a changed name with a newline fails the helper" "$(git rev-parse HEAD)"
grep -q 'contains a newline' "$WORK/refused.err" || fail "newline not reported: $(cat "$WORK/refused.err")"
git checkout -q -f --detach "$base"
git clean -q -fdx

# Pin/integration changes and deletion must keep the dependency scan enabled.
mkdir -p cmake tools
printf 'pin\n' > tools/ci-dependency-pins.env
printf 'module\n' > cmake/Pffft.cmake
printf 'module\n' > cmake/TetraCrypto.cmake
printf 'tool\n' > tools/update_tetra_crypto.py
git add -A
git commit -q -m 'FFT and TEA pins'
pins_head=$(git rev-parse HEAD)
bash "$SCRIPT" --base "$base" --head "$pins_head" --out-dir "$WORK/pins" > /dev/null
for path in tools/ci-dependency-pins.env cmake/Pffft.cmake cmake/TetraCrypto.cmake tools/update_tetra_crypto.py; do
  grep -qx "$path" "$WORK/pins/dependency_scan_targets.txt" || fail "pin input omitted: $path"
done
git rm -q cmake/Pffft.cmake cmake/TetraCrypto.cmake
git commit -q -m 'remove FFT and TEA integration'
bash "$SCRIPT" --base "$pins_head" --head HEAD --out-dir "$WORK/deleted" > /dev/null
grep -qx 'cmake/Pffft.cmake' "$WORK/deleted/dependency_scan_targets.txt" || fail 'deleted FFT input omitted'
grep -qx 'cmake/TetraCrypto.cmake' "$WORK/deleted/dependency_scan_targets.txt" || fail 'deleted TEA input omitted'
echo 'PASS FFT and TEA changes and deletions trigger dependency scanning'
git checkout -q -f --detach "$base"
git clean -q -fdx

# A pinned or vendored dependency can move a finding into a file the pull request
# did not touch (#690: the forked PFFFT's const setup made an unchanged header a
# cppcheck finding, reported only on main), so it asks for a full-tree analysis.
# An ordinary source change does not.
expect_full_scan() {
  local label="$1"
  local from="$2"
  local want="$3"
  GITHUB_OUTPUT="$WORK/full.out" bash "$SCRIPT" --base "$from" --head HEAD \
    --out-dir "$WORK/full" > /dev/null
  grep -qx "analysis_full_scan=$want" "$WORK/full.out" || fail "$label: $(cat "$WORK/full.out")"
  rm -f "$WORK/full.out"
  echo "PASS $label"
}
printf 'int edited;\n' > src/core/base.c
git commit -q -am 'ordinary source change'
expect_full_scan "an ordinary source change keeps the analysis to the changed files" "$base" 0
for path in tools/ci-dependency-pins.env cmake/Pffft.cmake cmake/TetraCrypto.cmake src/third_party/sample/file.h \
  android/third_party/libusb/libusb.h android/third_party/librtlsdr/rtl-sdr.h \
  android/third_party/libairspy/airspy.h; do
  git checkout -q -f --detach "$base"
  mkdir -p "$(dirname "$path")"
  printf 'changed\n' > "$path"
  git add -A
  git commit -q -m "change $path"
  expect_full_scan "a change to $path analyzes the whole tree" "$base" 1
done
git rm -q "$path"
git commit -q -m "remove $path"
expect_full_scan "deleting a vendored file analyzes the whole tree" "HEAD~1" 1
git checkout -q -f --detach "$base"
mkdir -p src/third_party/sample
printf 'vendored\n' > src/third_party/sample/file.h
git add -A
git commit -q -m 'vendored file'
git mv src/third_party/sample/file.h docs/file.h
git commit -q -m 'move vendored file out'
expect_full_scan "moving a file out of a vendored snapshot analyzes the whole tree" "HEAD~1" 1
git checkout -q -f --detach "$base"
git clean -q -fdx
printf 'glue\n' > CMakeLists.txt
mkdir -p android/third_party
printf 'glue\n' > android/third_party/CMakeLists.txt
git add -A
git commit -q -m 'build glue'
expect_full_scan "the build glue beside the vendored snapshots keeps the scoped analysis" "$base" 0
git checkout -q -f --detach "$base"
git clean -q -fdx

# The Semgrep job checks the versions its lockfile installs, and skips unless a
# scanned path or this flag asks for it: a lockfile bump on its own must start it.
expect_semgrep_full_scan() {
  local path="$1"
  local want="$2"
  git checkout -q -f --detach "$base"
  mkdir -p "$(dirname "$path")"
  printf 'changed\n' > "$path"
  git add -A
  git commit -q -m "change $path"
  GITHUB_OUTPUT="$WORK/semgrep.out" bash "$SCRIPT" --base "$base" --head HEAD \
    --out-dir "$WORK/semgrep-lists" > /dev/null
  grep -qx "semgrep_full_scan=$want" "$WORK/semgrep.out" || fail "$path: $(cat "$WORK/semgrep.out")"
  rm -f "$WORK/semgrep.out"
}
expect_semgrep_full_scan_when_deleted() {
  local path="$1"
  git checkout -q -f --detach "$base"
  mkdir -p "$(dirname "$path")"
  printf 'present\n' > "$path"
  git add -A
  git commit -q -m "add $path"
  git rm -q "$path"
  git commit -q -m "delete $path"
  GITHUB_OUTPUT="$WORK/semgrep.out" bash "$SCRIPT" --base HEAD~1 --head HEAD \
    --out-dir "$WORK/semgrep-lists" > /dev/null
  grep -qx 'semgrep_full_scan=1' "$WORK/semgrep.out" || fail "deleted $path: $(cat "$WORK/semgrep.out")"
  rm -f "$WORK/semgrep.out"
}
for path in semgrep/rules.yml .github/requirements/semgrep.in .github/requirements/semgrep.txt .github/semgrep-overrides.txt; do
  expect_semgrep_full_scan "$path" 1
  expect_semgrep_full_scan_when_deleted "$path"
done
for path in .github/requirements/lizard.txt src/core/base.c; do
  expect_semgrep_full_scan "$path" 0
done
expect_semgrep_full_scan .github/semgrep-overrides.txt 1
grep -qx '.github/semgrep-overrides.txt' "$WORK/semgrep-lists/dependency_scan_targets.txt" ||
  fail 'the Semgrep overrides do not start the dependency scan'
git checkout -q -f --detach "$base"
git clean -q -fdx
echo 'PASS a Semgrep rule or version change or deletion starts the full Semgrep scan'

# Only known prose-only changes can skip native jobs before runner allocation.
# Deleting or renaming a source, changing a fixture, or editing unknown inputs
# must keep native coverage; matching only the surviving paths is unsafe.
expect_native() {
  local want="$1"
  rm -f "$WORK/.git/native.out"
  GITHUB_OUTPUT="$WORK/.git/native.out" bash "$SCRIPT" --base HEAD~1 --head HEAD \
    --no-header-expansion --out-dir "$WORK/.git/native" > /dev/null
  grep -qx "native_needed=$want" "$WORK/.git/native.out" || fail "native_needed=$want: $(cat "$WORK/.git/native.out")"
}
printf 'updated prose\n' > docs/notes.md
git commit -q -am 'docs only'
expect_native false
git rm -q docs/notes.md
git commit -q -m 'delete documentation'
expect_native false
for path in src/core/base.c tests/fixtures/input.bin .github/workflows/test.yml tools/check.sh unknown-input android/third_party/libusb/README.md; do
  mkdir -p "$(dirname "$path")"
  printf 'changed\n' > "$path"
  git add -A
  git commit -q -m "change $path"
  expect_native true
done
mkdir -p docs
git mv src/core/base.c docs/former-source.md
git commit -q -m 'rename source to documentation'
expect_native true
git checkout -q -f --detach "$base"
git clean -q -fdx
echo 'PASS only known prose-only changes skip native jobs'

# A diff that fails fails the helper. Both commits resolve, so it gets past its ref
# checks, but git diff rejects an invalid diff setting.
git config diff.context notanumber
if GITHUB_OUTPUT="$WORK/broken.out" bash "$SCRIPT" --base "$base" --head "$odd_head" \
  --no-header-expansion --out-dir "$WORK/broken" > /dev/null 2> "$WORK/broken.err"; then
  fail "a failing git diff exited 0: $(cat "$WORK/broken.out" 2> /dev/null)"
fi
grep -q 'git diff between' "$WORK/broken.err" || fail "no diff error reported: $(cat "$WORK/broken.err")"
[[ ! -s "$WORK/broken.out" ]] || fail "outputs written after a failing diff: $(cat "$WORK/broken.out")"
echo "PASS a failing diff fails the helper instead of reporting no changes"
