#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/android_lint.sh judges the Gradle project an APK build left behind. With a stand-in gradlew this checks that it
# lints both package shapes and fails with the findings of either, and that it never passes without a check: no project,
# a project made from other sources than the tree's, or a Gradle run that wrote no report.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v git > /dev/null 2>&1 || ! command -v python3 > /dev/null 2>&1; then
  missing_tool "git or python3 not available"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
REPO=$WORK/repo
PACKAGE=$REPO/android/package
PROJECT=$REPO/build/android-app/android/android-build
mkdir -p "$REPO/tools" "$PACKAGE/src/app" "$PACKAGE/res/values" "$PACKAGE/sideload"
git -C "$REPO" init -q
cp "$ROOT_DIR/tools/android_lint.sh" "$ROOT_DIR/tools/check_android_gradle_project.py" "$REPO/tools/"

echo 'class App' > "$PACKAGE/src/app/App.kt"
echo '<resources/>' > "$PACKAGE/res/values/strings.xml"
echo '<manifest/>' > "$PACKAGE/sideload/AndroidManifest.xml"
echo 'android {}' > "$PACKAGE/build.gradle"
echo '-keep' > "$PACKAGE/proguard-rules.pro"
cat > "$PACKAGE/AndroidManifest.xml" << 'EOF_XML'
<manifest android:versionName="-- %%INSERT_VERSION_NAME%% --">
    <!-- %%INSERT_FEATURES -->

    <application android:label="-- %%INSERT_APP_NAME%% --" android:allowBackup="false" />
</manifest>
EOF_XML

failures=0
fail() {
  echo "FAIL: $*" >&2
  failures=$((failures + 1))
}

# The project as androiddeployqt makes it: a copy, two files of Qt's own, and the manifest filled in.
generate() {
  rm -rf "$PROJECT"
  mkdir -p "$PROJECT"
  cp -R "$PACKAGE/." "$PROJECT/"
  mkdir -p "$PROJECT/res/xml"
  echo '<resources/>' > "$PROJECT/res/values/libs.xml"
  echo '<paths/>' > "$PROJECT/res/xml/qtprovider_paths.xml"
  touch "$PROJECT/gradle.properties" "$PROJECT/local.properties" "$PROJECT/dsd-neo-app.apk" "$PROJECT/dsd-neo-app.d"
  cat > "$PROJECT/AndroidManifest.xml" << 'EOF_XML'
<manifest android:versionName="1.2.3">
    <application android:label="@string/app_name" android:allowBackup="false" />
</manifest>
EOF_XML
  # Logs its arguments; fails for the shape FAKE_FINDING names, and writes no report when FAKE_NO_REPORT is set.
  cat > "$PROJECT/gradlew" << 'EOF_GRADLE'
#!/usr/bin/env bash
echo "$*" >> "$FAKE_LOG"
shape=sideload
[[ " $* " == *" -PplayPackage "* ]] && shape=play
echo "gradle ran for $shape"
[[ -n "${FAKE_NO_REPORT:-}" ]] && exit "$FAKE_NO_REPORT"
mkdir -p build/reports
if [[ "${FAKE_FINDING:-}" == "$shape" ]]; then
  printf '%s\n' "App.kt:1: Error: a finding in $shape [Fake]" "1 errors, 0 warnings" > build/reports/lint-results-release.txt
  exit 1
fi
echo "No issues found." > build/reports/lint-results-release.txt
EOF_GRADLE
  chmod +x "$PROJECT/gradlew"
}

export FAKE_LOG=$WORK/log
run() { # run EXPECTED_STATUS [ARGS...]; the output goes to $WORK/out
  local expected=$1 status=0
  shift
  : > "$FAKE_LOG"
  (cd "$REPO" && tools/android_lint.sh "$@") > "$WORK/out" 2>&1 || status=$?
  if ((status != expected)); then
    fail "exited $status instead of $expected: ${CASE:-}"
    cat "$WORK/out" >&2
  fi
}
says() { grep -qF -- "$1" "$WORK/out" || fail "${CASE:-}: did not say: $1"; }
never_ran() { [[ ! -s "$FAKE_LOG" ]] || fail "${CASE:-}: Gradle ran"; }

CASE="no project"
run 1
says "nothing was checked"
never_ran

CASE="a clean project"
generate
run 0
[[ $(grep -c lintRelease "$FAKE_LOG") -eq 2 ]] || fail "$CASE: not two lint runs"
[[ $(grep -c -- '-PplayPackage' "$FAKE_LOG") -eq 1 ]] || fail "$CASE: not one of the Play bundle's shape"

CASE="another build tree"
run 1 build/other
never_ran
mkdir -p "$REPO/build/other"
mv "$REPO/build/android-app/android" "$REPO/build/other/android"
run 0 build/other
mv "$REPO/build/other/android" "$REPO/build/android-app/android"

for shape in sideload play; do
  CASE="a finding in $shape"
  FAKE_FINDING=$shape run 1
  says "a finding in $shape"
  [[ $(wc -l < "$FAKE_LOG") -eq 2 ]] || fail "$CASE: the other shape was not checked"
done

# The report of the run before must not stand in for one that was not written.
for status in 0 1; do
  CASE="no report, Gradle exiting $status"
  FAKE_NO_REPORT=$status run 1
  says "wrote no report"
  says "gradle ran for sideload"
done

stale() { # stale CASE FILE, after the project or the tree was changed
  CASE=$1
  run 1
  says "$2"
  says "nothing was checked"
  never_ran
  generate
}
echo '// newer' >> "$PACKAGE/src/app/App.kt"
stale "a changed source" "src/app/App.kt: not the tree's version"
echo 'class New' > "$PACKAGE/src/app/New.kt"
stale "a new source" "src/app/New.kt: not the tree's version"
mkdir -p "$PACKAGE/kotlin/app"
echo 'class Other' > "$PACKAGE/kotlin/app/Other.kt"
stale "a source under another root" "kotlin/app/Other.kt: not the tree's version"
rm "$PACKAGE/src/app/New.kt"
stale "a removed source" "src/app/New.kt: no longer in the tree"
echo '// newer' >> "$PACKAGE/build.gradle"
stale "a changed build.gradle" "build.gradle: not the tree's version"
mv "$PACKAGE/build.gradle" "$WORK/build.gradle"
stale "a removed build.gradle" "build.gradle: no longer in the tree"
mv "$WORK/build.gradle" "$PACKAGE/build.gradle"
generate
echo '<lint/>' > "$PACKAGE/lint.xml"
generate
rm "$PACKAGE/lint.xml"
stale "a removed lint.xml" "lint.xml: no longer in the tree"
echo '-dontwarn' >> "$PACKAGE/proguard-rules.pro"
stale "changed keep rules" "proguard-rules.pro: not the tree's version"
echo '<!-- newer -->' >> "$PACKAGE/res/values/strings.xml"
stale "a changed resource" "res/values/strings.xml: not the tree's version"
echo '<!-- newer -->' >> "$PACKAGE/sideload/AndroidManifest.xml"
stale "a changed overlay" "sideload/AndroidManifest.xml: not the tree's version"
sed -i.bak 's/allowBackup="false"/allowBackup="true"/' "$PROJECT/AndroidManifest.xml"
stale "a changed manifest" "AndroidManifest.xml: not the tree's version"
sed -i.bak '$d' "$PROJECT/AndroidManifest.xml"
stale "a manifest with a line fewer" "AndroidManifest.xml: not the tree's version"

CASE="the project made again"
run 0

# What the stand-in decides for itself above, the real build.gradle must decide so.
GRADLE=$ROOT_DIR/android/package/build.gradle
lint_block=$(sed -n '/^    lint {$/,/^    }$/p' "$GRADLE")
overlay_block=$(sed -n '/^        if (!bundleBuild) {$/,/^        }$/p' "$GRADLE")
for setting in 'abortOnError = true' 'warningsAsErrors = true' 'textReport = true'; do
  grep -qE "^ +$setting\$" <<< "$lint_block" || fail "build.gradle's lint block lacks: $setting"
done
grep -qF "def bundleBuild = project.hasProperty('playPackage') ||" "$GRADLE" || fail "build.gradle does not take -PplayPackage"
grep -qF "release.manifest.srcFile 'sideload/AndroidManifest.xml'" <<< "$overlay_block" ||
  fail "build.gradle does not keep the sideload overlay out of the bundle's shape"

CASE="arguments"
run 2 --unknown
run 2 one two
run 2 ""

if ((failures > 0)); then
  exit 1
fi
echo "Android lint wrapper: OK"
