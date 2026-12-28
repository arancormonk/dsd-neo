# SPDX-License-Identifier: GPL-3.0-or-later
# shellcheck shell=bash
#
# What a changed path means for the per-translation-unit analyzers. Sourced by
# .githooks/pre-push and tools/ci_changed_files.sh, so a push and its pull request
# analyze the same files: each had a copy, the hook's had missed the per-tree cap,
# and neither looked in android/.

# A pinned or vendored dependency: our sources compile against it, so a change to
# one can move a finding into a file nobody touched (#690). Every per-TU analyzer,
# cppcheck included, then takes the whole tree.
is_dependency_input() {
  case "$1" in
    tools/ci-dependency-pins.env | cmake/Pffft.cmake | cmake/TetraCrypto.cmake | src/third_party/* | android/third_party/libusb/* | android/third_party/librtlsdr/* | android/third_party/libairspy/*)
      return 0
      ;;
  esac
  return 1
}

# What the clang-tidy, IWYU and GCC analyzer runs are made of: a change here can
# change the verdict on any file, so those three take the whole tree.
is_analysis_policy() {
  case "$1" in
    .clang-tidy | CMakePresets.json | tools/*.imp | tools/analysis/* | tools/analysis_db.sh | tools/analyze_units.sh | tools/clang_tidy.sh | tools/iwyu.sh | tools/gcc_fanalyzer.sh | tools/lib/compile_db_path.sh)
      return 0
      ;;
  esac
  return 1
}

# A build file decides which files a target compiles, and so whether an analyzer
# can read them at all. The configurations are then verified (tools/analysis/units.py)
# even when no translation unit changed. Adding or deleting one does the same.
is_build_input() {
  case "$1" in
    CMakeLists.txt | */CMakeLists.txt | *.cmake | *.cmake.in | CMakePresets.json | tools/analysis/*) return 0 ;;
  esac
  return 1
}

# What can change the Semgrep verdict on any file: a rule, or the Semgrep that CI
# installs. The CI job also checks the installed versions, so a change to the
# lockfile alone must start it.
is_semgrep_input() {
  case "$1" in
    semgrep/* | .github/requirements/semgrep.in | .github/requirements/semgrep.txt | .github/semgrep-overrides.txt) return 0 ;;
  esac
  return 1
}

# What the OSV scan reads, a deleted input included: the scan then says what is gone.
is_dependency_scan_input() {
  case "$1" in
    .github/dependabot.yml | .github/requirements/* | .github/semgrep-overrides.txt | vcpkg.json | vcpkg-configuration.json | vcpkg-ports/* | vcpkg-triplets/* | tools/osv_scan.sh | tools/ci-dependency-pins.env | cmake/Pffft.cmake | tools/update_pffft.py | tools/update_aur_pffft.py | tools/pffft_metadata.py | cmake/TetraCrypto.cmake | tools/update_tetra_crypto.py | tools/update_aur_tetra_crypto.py | tools/tetra_crypto_metadata.py | android/package/build.gradle | legal/android-runtime-lock.json | tools/android_osv_packages.py | CMakeLists.txt)
      return 0
      ;;
  esac
  return 1
}

# What qmllint reads: the screens, their JavaScript, and the C++ that names or
# registers the types they use.
is_qml_input() {
  case "$1" in
    src/ui/qt/*.qml | src/ui/qt/*.js | src/ui/qt/*/qmldir | src/ui/qt/*.h | src/ui/qt/*.cpp) return 0 ;;
    tools/qmllint.sh | tools/ci-dependency-pins.env) return 0 ;;
  esac
  return 1
}

# What the app's Kotlin tests run or read: they check the native side's half of each
# contract in its source, so C++ they never compile can fail them.
is_android_jvm_input() {
  case "$1" in
    android/third_party/*) return 1 ;;
    android/* | tests/android/* | tools/ci-dependency-pins.env | tools/android_jvm_tests.sh | tools/lib/jobs.sh) return 0 ;;
    src/ui/qt/*.h | src/ui/qt/*.cpp) return 0 ;;
    src/crypto/backup_seal.c | include/dsd-neo/crypto/backup_seal.h) return 0 ;;
    src/runtime/cli/* | src/runtime/bootstrap/bootstrap.c | src/runtime/receive_policy.c | src/io/iq/iq_net_spec.c) return 0 ;;
    tests/ui/*.c | tests/ui/*.cpp) return 0 ;;
  esac
  return 1
}

# The trees whose translation units can include a project header.
HEADER_INCLUDER_ROOTS=(src apps android tests examples)
MAX_TUS_PER_HEADER_PER_LANGUAGE=5

escape_rg() {
  printf '%s' "$1" | sed -e 's/[][(){}.^$*+?|\\]/\\&/g'
}

limit_includers() {
  if [[ "$1" -gt 0 ]]; then
    # Reads it all: head would close the pipe, and sort then fails on a long list.
    sed -n "1,${1}p"
  else
    cat
  fi
}

# header_include_pattern HEADER -> the ripgrep pattern of a direct include of it.
# A header under include/ is included by its path there; any other by a path that
# ends in its name.
header_include_pattern() {
  local hdr="$1"
  local key=""
  if [[ "$hdr" == include/* ]]; then
    key=$(escape_rg "${hdr#include/}")
    printf '%s\n' "^[[:space:]]*#[[:space:]]*include[[:space:]]*[<\\\"]${key}[>\\\"]"
  else
    key=$(escape_rg "${hdr##*/}")
    printf '%s\n' "^[[:space:]]*#[[:space:]]*include[[:space:]]*[<\\\"][^>\\\"]*${key}[>\\\"]"
  fi
}

# collect_header_includers PATTERN [CAP] -> the translation units that match, at
# most CAP per tree and language (0: every one). android/ is never sampled: it has
# few files, and the ones only the Android build compiles sort last. Fails when a
# search does, rather than report no includers. The cap applies per tree because
# one alphabetical cut across the repository let the first src/ includers fill it,
# and a verdict that only renders in a tests/ unit (IWYU judges a header by the
# includer it is analyzed from) then surfaced on main after the merge (#471).
collect_header_includers() {
  local pattern="$1"
  local cap="${2:-$MAX_TUS_PER_HEADER_PER_LANGUAGE}"
  local root="" globs="" found="" rc=0 limit=0
  for root in "${HEADER_INCLUDER_ROOTS[@]}"; do
    if [[ ! -d "$root" ]]; then
      continue
    fi
    limit=$cap
    if [[ "$root" == android ]]; then
      limit=0
    fi
    for globs in '*.c' '*.{cc,cpp,cxx}'; do
      rc=0
      found=$(rg -l -g "$globs" -g '!src/third_party/**' -g '!android/third_party/**' "$pattern" "$root") || rc=$?
      # 1 is "no match"; anything above it is a failed search.
      if [[ $rc -gt 1 ]]; then
        echo "searching ${root} for the includers of a changed header failed" >&2
        return 1
      fi
      if [[ -n "$found" ]]; then
        sort <<< "$found" | limit_includers "$limit"
      fi
    done
  done
}
