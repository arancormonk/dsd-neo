#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# .githooks/pre-push hands its checks one path per line, so a pushed name with a
# newline in it would split into two paths that do not exist: skipped with a
# warning for a ref that is not checked out, or reported as local deletions for
# the one that is. The hook must refuse the push and say why. It must also leave
# nothing behind in the temporary directory. A change to a pinned or vendored
# dependency, a deletion included, must run the per-TU analyzers over the whole
# tree, and reconfigure first so a changed pin is refetched. This runs the hook,
# with tools/push_changed_files.sh, in a throwaway repository; every case but the
# last two ends before the hook loads its check runner.
set -euo pipefail

ROOT_DIR=$(git rev-parse --show-toplevel)
# The default-tree cases must not inherit the caller's analysis tree; the one case
# that needs another sets it itself.
unset DSD_ANALYSIS_BUILD_DIR
# Nor its lane settings: serial mode stops at the first check, and none of them passes here.
unset DSD_HOOK_SERIAL DSD_HOOK_JOBS DSD_HOOK_FAIL_ON_MISSING_TOOLS DSD_HOOK_RUN_SCAN_BUILD
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

repo="$WORK/repo"
hook_tmp="$WORK/tmp"
mkdir -p "$repo/.githooks" "$repo/tools/lib" "$hook_tmp"
cp "$ROOT_DIR/.githooks/pre-push" "$repo/.githooks/pre-push"
cp "$ROOT_DIR/tools/push_changed_files.sh" "$repo/tools/push_changed_files.sh"
cp "$ROOT_DIR/tools/lib/analysis_scope.sh" "$ROOT_DIR/tools/lib/analysis_configs.sh" "$repo/tools/lib/"
cd "$repo"
git init -q .
git config user.email test@example.invalid
git config user.name test
git config commit.gpgsign false
printf 'int base;\n' > base.c
git add -A
git commit -q -m base
base=$(git rev-parse HEAD)

# run_hook LOCAL_SHA REMOTE_SHA: the hook's exit status, with its output in $WORK/out.
run_hook() {
  local status=0
  printf 'refs/heads/topic %s refs/heads/topic %s\n' "$1" "$2" |
    TMPDIR="$hook_tmp" bash .githooks/pre-push origin > "$WORK/out" 2>&1 || status=$?
  return "$status"
}

run_hook "$base" "$base" || fail "a push with nothing to check failed: $(cat "$WORK/out")"
[[ -z "$(ls -A "$hook_tmp")" ]] || fail "temporary files left behind: $(ls -A "$hook_tmp")"
echo "PASS a push with nothing to check passes and leaves no temporary file"

printf 'int newline;\n' > "line"$'\n'"break.c"
git add -A
git commit -q -m newline
if run_hook "$(git rev-parse HEAD)" "$base"; then
  fail "a pushed name with a newline went through: $(cat "$WORK/out")"
fi
grep -q 'path with a newline in it' "$WORK/out" || fail "newline not reported: $(cat "$WORK/out")"
[[ -z "$(ls -A "$hook_tmp")" ]] || fail "temporary files left behind: $(ls -A "$hook_tmp")"
echo "PASS a pushed name with a newline is refused"

# A change to a pinned or vendored dependency runs the per-TU analyzers over the
# whole tree, as tools/ci_changed_files.sh asks of CI; an ordinary source change
# does not. The hook prints its scope before it starts the checks, and this
# repository has no check runner, so it stops right after that line.
git checkout -q --detach "$base"
printf 'int edited;\n' > base.c
git commit -q -am 'ordinary source change'
run_hook "$(git rev-parse HEAD)" "$base" || true
grep -q 'analysis_full=0' "$WORK/out" || fail "a source change asked for the full tree: $(cat "$WORK/out")"
echo "PASS an ordinary source change keeps the analysis to the changed files"
for path in tools/ci-dependency-pins.env cmake/Pffft.cmake cmake/TetraCrypto.cmake src/third_party/sample/file.h \
  android/third_party/libusb/libusb.h android/third_party/librtlsdr/rtl-sdr.h \
  android/third_party/libairspy/airspy.h; do
  git checkout -q -f --detach "$base"
  mkdir -p "$(dirname "$path")"
  printf 'changed\n' > "$path"
  git add -A
  git commit -q -m "change $path"
  run_hook "$(git rev-parse HEAD)" "$base" || true
  grep -q 'analysis_full=1' "$WORK/out" || fail "$path did not ask for the full tree: $(cat "$WORK/out")"
  echo "PASS a change to $path analyzes the whole tree"
done

# A push that only deletes a dependency file asks for the full tree as well, where
# the per-ref path list (additions and changes) is empty.
git checkout -q -f --detach "$base"
mkdir -p src/third_party/sample
printf 'vendored\n' > src/third_party/sample/file.h
git add -A
git commit -q -m 'vendored file'
vendored=$(git rev-parse HEAD)
git rm -q src/third_party/sample/file.h
git commit -q -m 'drop vendored file'
run_hook "$(git rev-parse HEAD)" "$vendored" || true
grep -q 'analysis_full=1' "$WORK/out" || fail "deleting a vendored file did not ask for the full tree: $(cat "$WORK/out")"
echo "PASS deleting a vendored file analyzes the whole tree"

# The Semgrep that CI installs changes with its lockfile and overrides, deleted ones
# included, so each asks for the full Semgrep scan; an ordinary source change does not.
for path in semgrep/dsd-neo.yml .github/requirements/semgrep.in .github/requirements/semgrep.txt \
  .github/semgrep-overrides.txt; do
  git checkout -q -f --detach "$base"
  mkdir -p "$(dirname "$path")"
  printf 'changed\n' > "$path"
  git add -A
  git commit -q -m "change $path"
  semgrep_input=$(git rev-parse HEAD)
  run_hook "$semgrep_input" "$base" || true
  grep -q 'semgrep_full=1' "$WORK/out" || fail "$path did not ask for the full Semgrep scan: $(cat "$WORK/out")"
  git rm -q "$path"
  git commit -q -m "delete $path"
  run_hook "$(git rev-parse HEAD)" "$semgrep_input" || true
  grep -q 'semgrep_full=1' "$WORK/out" || fail "deleting $path did not ask for the full Semgrep scan: $(cat "$WORK/out")"
done
git checkout -q -f --detach "$base"
printf 'int unrelated;\n' > base.c
git commit -q -am 'source change without a Semgrep input'
run_hook "$(git rev-parse HEAD)" "$base" || true
grep -q 'semgrep_full=0' "$WORK/out" || fail "a source change asked for the full Semgrep scan: $(cat "$WORK/out")"
echo "PASS changing or deleting a Semgrep rule, lockfile or override asks for the full Semgrep scan"

# Moving a file out of a dependency removes it from the dependency, though git would
# call it a rename.
git checkout -q -f --detach "$vendored"
mkdir -p docs
git mv src/third_party/sample/file.h docs/file.h
git commit -q -m 'move vendored file out'
run_hook "$(git rev-parse HEAD)" "$vendored" || true
grep -q 'analysis_full=1' "$WORK/out" || fail "moving a vendored file out did not ask for the full tree: $(cat "$WORK/out")"
echo "PASS moving a file out of a vendored snapshot analyzes the whole tree"

# The rest runs the hook to the end, with its check runner and stand-ins for the
# scripts that make the databases and run the analyzers: they record how they were
# called. The other checks have no scripts here and fail, which is not tested.
if ! command -v python3 > /dev/null 2>&1 || ! command -v rg > /dev/null 2>&1; then
  echo "SKIP the analysis phase: python3 or rg not found"
  exit 0
fi
git checkout -q -f --detach "$base"
mkdir -p tools/lib tools/analysis
cp "$ROOT_DIR/tools/lib/check_runner.sh" tools/lib/
# units.py's rules name files this repository does not have, so its stand-in
# answers for the two configurations these cases use.
cat > tools/analysis/units.py << 'STUB'
import sys
args = sys.argv[1:]
with open(__import__("os").environ["CALLS"], "a") as calls:
    calls.write("units " + " ".join(args) + "\n")
if args[0] == "configs":
    files = args[args.index("--") + 1:] if "--" in args else []
    print("host")
    if not files or any(f.startswith("android/") for f in files):
        print("ndk")
STUB
cat > tools/analysis_db.sh << 'STUB'
#!/usr/bin/env bash
printf 'db %s\n' "$*" >> "$CALLS"
for config in ${UNAVAILABLE:-}; do
  if [[ " $* " == *" $config "* && (" $* " != *" --without-qt "* || -n "${NO_NINJA:-}") ]]; then
    echo "analysis-db: the $config configuration needs something"
    exit 77
  fi
done
[[ " $* " != *" ${BROKEN:-none} "* ]]
STUB
cat > tools/analyze_units.sh << 'STUB'
#!/usr/bin/env bash
printf 'analyze %s\n' "$*" >> "$CALLS"
STUB
chmod +x tools/analysis_db.sh tools/analyze_units.sh
# The hook asks for each analyzer before it starts one; whether this machine has them
# is not what these cases test.
mkdir -p "$WORK/bin"
for tool in clang-tidy include-what-you-use gcc cppcheck; do
  printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/$tool"
  chmod +x "$WORK/bin/$tool"
done
git add -A tools
git commit -q -m 'stand-ins'
base=$(git rev-parse HEAD)

# run_full_hook LOCAL_SHA REMOTE_SHA: the whole hook; the stand-ins' calls go to
# $WORK/calls.
run_full_hook() {
  : > "$WORK/calls"
  printf 'refs/heads/topic %s refs/heads/topic %s\n' "$1" "$2" |
    PATH="$WORK/bin:$PATH" CALLS="$WORK/calls" TMPDIR="$hook_tmp" bash .githooks/pre-push origin > "$WORK/out" 2>&1 || true
}
# commit_change MESSAGE: what the case changed, on top of the base.
commit_change() {
  git add -A
  git commit -q -m "$1"
}
called() { grep -qE -- "$1" "$WORK/calls"; }
show() { cat "$WORK/calls" "$WORK/out"; }

printf 'int scoped;\n' > base.c
commit_change 'scoped change'
run_full_hook "$(git rev-parse HEAD)" "$base"
called '^db --jobs [0-9]+ host$' || fail "a source change did not prepare the host database: $(show)"
called ' ndk$' && fail "a source change prepared a configuration it does not need: $(show)"
for tool in clang-tidy iwyu gcc-fanalyzer; do
  called "^analyze --tool $tool --configs host --no-prepare .*-- base\.c$" || fail "$tool did not get the changed file: $(show)"
done
grep -q 'analysis_full=0 analysis_policy=0 analysis_inventory=0' "$WORK/out" || fail "wrong scope: $(show)"
echo "PASS a source change is analyzed in the configuration it belongs to"

# A changed pin takes the whole tree: no file list, and every database.
git checkout -q -f --detach "$base"
printf 'PFFFT_SHA=changed\n' > tools/ci-dependency-pins.env
commit_change 'pin change'
run_full_hook "$(git rev-parse HEAD)" "$base"
called '^db --jobs [0-9]+ host$' || fail "a pin change made no database: $(show)"
called '^analyze --tool clang-tidy --configs host,ndk --no-prepare --jobs [0-9]+$' || fail "a pin change did not take the whole tree: $(show)"
echo "PASS a dependency change makes the databases and analyzes the whole tree"

# So does what the analyzers are configured with; a build file has the databases
# verified and runs no analyzer.
git checkout -q -f --detach "$base"
printf 'Checks: "*"\n' > .clang-tidy
commit_change 'policy change'
run_full_hook "$(git rev-parse HEAD)" "$base"
called '^analyze --tool iwyu --configs host --no-prepare --jobs [0-9]+$' || fail "a policy change did not take the whole tree: $(show)"
git checkout -q -f --detach "$base"
mkdir -p src/ui
printf 'add_library(x x.c)\n' > src/ui/CMakeLists.txt
commit_change 'build change'
run_full_hook "$(git rev-parse HEAD)" "$base"
called '^units verify --config host --build-dir build/analysis$' || fail "a build change did not verify the host database: $(show)"
called '^units verify --config ndk$' || fail "a build change did not verify the NDK database: $(show)"
called '^analyze ' && fail "a build change with no changed source ran an analyzer: $(show)"
echo "PASS policy changes analyze the whole tree and build changes verify the databases"

# A push that only deletes a source still verifies that nothing else lost its target.
git checkout -q -f --detach "$base"
git rm -q base.c
git commit -q -m 'delete a source'
run_full_hook "$(git rev-parse HEAD)" "$base"
called '^units verify --config host ' || fail "a deletion skipped the verification: $(show)"
echo "PASS a push that only deletes a source verifies the databases"

# cppcheck reads the dependencies' headers in the host's analysis tree, also when the
# change needs only the Android one, and never in a tree the caller names.
git checkout -q -f --detach "$base"
sed -i.bak 's/^    print("host")$/    print("host") if not files or any(not f.startswith("android\/") for f in files) else None/' tools/analysis/units.py
rm tools/analysis/units.py.bak
cat > tools/cppcheck.sh << 'STUB'
#!/usr/bin/env bash
printf 'cppcheck %s\n' "${DSD_ANALYSIS_BUILD_DIR:-}" >> "$CALLS"
STUB
chmod +x tools/cppcheck.sh
commit_change 'stand-ins for an Android-only change'
android_base=$(git rev-parse HEAD)
mkdir -p android
printf 'int main_android;\n' > android/main.cpp
mkdir -p legal
printf '{}\n' > legal/android-runtime-lock.json
commit_change 'Android-only change'
DSD_ANALYSIS_BUILD_DIR=build/android-app run_full_hook "$(git rev-parse HEAD)" "$android_base"
called '^db --jobs [0-9]+ host$' || fail "cppcheck got no tree of its own: $(show)"
called '^cppcheck build/analysis$' || fail "cppcheck read another tree: $(show)"
echo "PASS cppcheck reads the host's analysis tree"
NO_NINJA=1 UNAVAILABLE="host ndk" run_full_hook "$(git rev-parse HEAD)" "$android_base"
called '^cppcheck' && fail "cppcheck ran without the analysis tree: $(show)"
grep -q 'cppcheck over .*could not be made' "$WORK/out" || fail "a cppcheck that did not run is not reported: $(show)"
echo "PASS without that tree cppcheck is reported as not run"

# A machine without Python: what needs it is named as missing, and nothing fails for it.
mkdir "$WORK/no-python"
for dir in ${PATH//:/ }; do
  for tool in "$dir"/*; do
    name=${tool##*/}
    if [[ -x "$tool" && "$name" != python* && ! -e "$WORK/no-python/$name" ]]; then
      ln -s "$tool" "$WORK/no-python/$name"
    fi
  done
done
: > "$WORK/calls"
printf 'refs/heads/topic %s refs/heads/topic %s\n' "$(git rev-parse HEAD)" "$android_base" |
  PATH="$WORK/bin:$WORK/no-python" CALLS="$WORK/calls" TMPDIR="$hook_tmp" bash .githooks/pre-push origin > "$WORK/out" 2>&1 || true
called '^cppcheck build/analysis$' || fail "cppcheck needs no Python: $(show)"
grep -qE '==> (FAIL|fail).*(redaction|translation unit|OSV)' "$WORK/out" && fail "a check that needs Python was started: $(show)"
grep -q 'python3 not found' "$WORK/out" || fail "the missing Python is not named: $(show)"
echo "PASS a machine without Python skips what needs it"

# Deleting what the OSV scan reads starts it, so it can say what is gone.
git checkout -q -f --detach "$base"
mkdir -p legal
printf '{}\n' > legal/android-runtime-lock.json
commit_change 'a lock'
with_lock=$(git rev-parse HEAD)
git rm -q legal/android-runtime-lock.json
git commit -q -m 'no lock'
printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/osv-scanner"
chmod +x "$WORK/bin/osv-scanner"
run_full_hook "$(git rev-parse HEAD)" "$with_lock"
grep -q -- '--> OSV dependency scan' "$WORK/out" || fail "a deleted lock skipped the OSV scan: $(show)"
echo "PASS deleting an input of the OSV scan starts it"

# Without Qt the ordinary files are still analyzed, and the run says what was not.
git checkout -q -f --detach "$base"
printf 'int noqt;\n' > base.c
commit_change 'no qt'
UNAVAILABLE=host run_full_hook "$(git rev-parse HEAD)" "$base"
called '^db --jobs [0-9]+ --without-qt host$' || fail "no fallback without Qt: $(show)"
called '^analyze --tool clang-tidy --configs host .*--without-qt -- base\.c$' || fail "ordinary files went unanalyzed without Qt: $(show)"
grep -q 'analyses that did not run:' "$WORK/out" || fail "the missing Qt was not reported as skipped: $(show)"
# Without CMake or Ninja there is no fallback either: still a skip, which the hook's
# missing-tools setting judges, and not a failed check.
NO_NINJA=1 UNAVAILABLE=host run_full_hook "$(git rev-parse HEAD)" "$base"
grep -q 'analyses that did not run:' "$WORK/out" || fail "a missing Ninja was not reported as skipped: $(show)"
grep -q 'FAIL  compilation database (host)' "$WORK/out" && fail "a missing Ninja failed the push: $(show)"
# An Android configuration this machine lacks is a skip, a broken one a failure.
git checkout -q -f --detach "$base"
mkdir -p android
printf 'int host;\n' > android/host.cpp
commit_change 'android source'
UNAVAILABLE=ndk run_full_hook "$(git rev-parse HEAD)" "$base"
grep -q 'the changed files of the ndk configuration' "$WORK/out" || fail "a missing SDK was not reported: $(show)"
grep -q 'FAIL  compilation database (ndk)' "$WORK/out" && fail "a missing SDK failed the push: $(show)"
BROKEN=ndk run_full_hook "$(git rev-parse HEAD)" "$base"
grep -q 'FAIL  compilation database (ndk)' "$WORK/out" || fail "a failed configure passed: $(show)"
echo "PASS a configuration this machine lacks is reported as not run, a broken one fails"

# A changed header reaches its includers in android/ too, and the hook counts the
# same files tools/ci_changed_files.sh lists (they share tools/lib/analysis_scope.sh).
git checkout -q -f --detach "$base"
mkdir -p include/dsd-neo/core android
printf 'struct row;\n' > include/dsd-neo/core/widget.h
printf '#include <dsd-neo/core/widget.h>\n' > android/host.cpp
git add -A include android
git commit -q -m 'header and includer'
with_header=$(git rev-parse HEAD)
printf 'struct row2;\n' > include/dsd-neo/core/widget.h
git commit -q -am 'header change'
run_full_hook "$(git rev-parse HEAD)" "$with_header"
grep -q 'headers=1 tus=1 iwyu=1' "$WORK/out" || fail "an android/ includer of a changed header was missed: $(cat "$WORK/out")"
echo "PASS a changed header selects its includer in android/"

# What starts the Kotlin tests and the QML lint, by path: the first group reads its
# contracts in C++ it never compiles.
# shellcheck source=tools/lib/analysis_scope.sh
source "$ROOT_DIR/tools/lib/analysis_scope.sh"
for path in android/start_status.h android/package/src/x.kt tests/android/XTest.kt tools/ci-dependency-pins.env \
  src/ui/qt/qml_gc_policy.h src/ui/qt/decoder_host.cpp tests/ui/test_app_control_notification_status.c src/runtime/cli/args.c; do
  is_android_jvm_input "$path" || fail "$path does not start the Kotlin tests"
done
for path in android/third_party/libusb/core.c src/dsp/costas.cpp docs/testing.md; do
  is_android_jvm_input "$path" && fail "$path starts the Kotlin tests"
done
for path in src/ui/qt/qml/Main.qml src/ui/qt/qml/Util.js src/ui/qt/qml/qmldir src/ui/qt/key_gate.h tools/qmllint.sh; do
  is_qml_input "$path" || fail "$path does not start the QML lint"
done
is_qml_input src/ui/terminal/menus.c && fail "a terminal source starts the QML lint"
echo "PASS the Kotlin tests and the QML lint start for what they read"
