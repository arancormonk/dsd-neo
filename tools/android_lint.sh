#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

# Run Android lint over the app's Kotlin, manifests and resources, in the two
# shapes android/package/build.gradle builds: the side-loaded APK and the Play
# bundle. Which findings fail is set there (lint {}).

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/android_lint.sh [--build] [build-dir]

Runs lintRelease in the Gradle project an android-app build generated, once for
the side-loaded APK and once for the Play bundle, and prints the findings.

Options:
  --build     Configure build/android-app and build the APK first. Exits 77 when
              this machine lacks the Android toolchain.

Arguments:
  build-dir   The android-app build tree. Default: build/android-app

Fails when the project does not exist or was made from other sources than
android/package holds now: build the APK first.
USAGE
}

BUILD_DIR=build/android-app
if [[ "${1:-}" == "--build" ]]; then
  shift
  if [[ $# -gt 0 ]]; then
    echo "--build always uses $BUILD_DIR." >&2
    exit 2
  fi
  # shellcheck source=tools/lib/android_env.sh
  source tools/lib/android_env.sh
  dsd_android_env || {
    echo "not found; the app cannot be built here." >&2
    exit 77
  }
  if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    cmake --preset android-app
  fi
  # The preset names the APK target, which generates the Gradle project; the default one does not.
  cmake --build --preset android-app
fi
case "${1:-}" in
  -h | --help)
    usage
    exit 0
    ;;
  -*)
    echo "Unknown option: $1" >&2
    usage >&2
    exit 2
    ;;
esac
if [[ $# -gt 1 ]]; then
  usage >&2
  exit 2
fi
if [[ $# -eq 1 ]]; then
  if [[ -z "$1" ]]; then
    echo "The build directory is empty." >&2
    exit 2
  fi
  BUILD_DIR=$1
fi

PROJECT=$BUILD_DIR/android/android-build
if [[ ! -x "$PROJECT/gradlew" || ! -f "$PROJECT/build.gradle" ]]; then
  echo "android-lint: no Gradle project in $PROJECT; nothing was checked." >&2
  echo "android-lint: build the APK first: cmake --preset android-app && cmake --build --preset android-app" >&2
  exit 1
fi
if ! python3 tools/check_android_gradle_project.py android/package "$PROJECT"; then
  echo "android-lint: $PROJECT was made from other sources; nothing was checked." >&2
  echo "android-lint: build the APK again (remove $PROJECT first if a file is no longer in the tree)." >&2
  exit 1
fi

REPORT=$PROJECT/build/reports/lint-results-release.txt
LOG=$(mktemp)
trap 'rm -f "$LOG"' EXIT

failed=0
# lint_shape NAME [GRADLE_ARGS...]
lint_shape() {
  local name=$1 rc=0
  shift
  rm -f "$REPORT"
  (cd "$PROJECT" && ./gradlew --console=plain lintRelease "$@") < /dev/null > "$LOG" 2>&1 || rc=$?
  if [[ $rc -eq 0 && -s "$REPORT" ]]; then
    echo "android-lint: $name: $(tail -n 1 "$REPORT")"
    return 0
  fi
  failed=1
  if [[ -s "$REPORT" ]]; then
    cat "$REPORT" >&2
    echo "android-lint: FAIL: $name (rc=$rc)" >&2
  else
    # Gradle stopped before lint reported, or passed without a report: either way nothing was checked.
    cat "$LOG" >&2
    echo "android-lint: FAIL: $name (rc=$rc): lint wrote no report" >&2
  fi
}

lint_shape "side-loaded APK"
lint_shape "Play bundle" -PplayPackage
exit "$failed"
