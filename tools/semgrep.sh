#!/usr/bin/env bash
set -euo pipefail

# Run Semgrep for additional SAST checks. Default mode is advisory (non-erroring).
# Use --strict to fail on findings.
# Excludes third-party code under src/third_party. Strict mode also loads
# project-specific guardrail rules from semgrep/dsd-neo.yml.

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/semgrep.sh [--strict] [--jobs N] [--config <config>] [--] [paths...]

Options:
  --strict          Fail on findings (--error).
  --jobs N          Semgrep parallelism (default: DSD_SEMGREP_JOBS or 1).
  --config CONFIG   Semgrep config/rule pack (default: p/default; strict also
                    adds p/c, p/security-audit, and semgrep/dsd-neo.yml).
                    May be supplied multiple times.

Arguments:
  paths...          Optional paths to scan. Default: src include apps tests tools android .github/workflows

Environment:
  DSD_SEMGREP_JOBS       Optional Semgrep parallelism override.
  DSD_SEMGREP_SARIF_OUT  Optional SARIF output path for GitHub code scanning.
USAGE
}

STRICT=0
CONFIGS=("p/default")
CUSTOM_CONFIGS=0
SEMGREP_JOBS="${DSD_SEMGREP_JOBS:-1}"
TARGETS=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --strict)
      STRICT=1
      shift
      ;;
    --jobs)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --jobs" >&2
        exit 2
      fi
      SEMGREP_JOBS="$2"
      shift 2
      ;;
    --config)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --config" >&2
        exit 2
      fi
      if [[ $CUSTOM_CONFIGS -eq 0 ]]; then
        CONFIGS=()
        CUSTOM_CONFIGS=1
      fi
      CONFIGS+=("$2")
      shift 2
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    --)
      shift
      TARGETS+=("$@")
      break
      ;;
    -*)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      TARGETS+=("$1")
      shift
      ;;
  esac
done

if [[ ! "$SEMGREP_JOBS" =~ ^[1-9][0-9]*$ ]]; then
  echo "Invalid Semgrep jobs value: $SEMGREP_JOBS" >&2
  exit 2
fi

if ! command -v semgrep > /dev/null 2>&1; then
  echo "semgrep not found. Install with: pipx install semgrep (or pip install semgrep)." >&2
  exit 1
fi

if [[ ${#TARGETS[@]} -eq 0 ]]; then
  # android/ holds project-owned JNI, Kotlin and build glue; its vendored
  # snapshots are dropped from the expanded file list below.
  TARGETS=(src include apps tests tools android .github/workflows)
fi

# Exercise the local guardrails before trusting a strict scan. Fixtures live
# outside the scan targets because they intentionally contain violations.
# semgrep --test takes one target, so each fixture runs on its own.
if [[ $STRICT -eq 1 && $CUSTOM_CONFIGS -eq 0 ]]; then
  for fixture in semgrep/dsd-neo.c semgrep/dsd-neo.cpp semgrep/dsd-neo.js semgrep/dsd-neo.kt; do
    semgrep --test --metrics=off --disable-version-check --config semgrep/dsd-neo.yml "$fixture"
  done
fi

# Semgrep's default semgrepignore excludes test directories when they are
# passed as directories. Expand directory targets to tracked files so repo
# guardrails with /tests/** paths are enforced in full local/CI runs.
if git rev-parse --is-inside-work-tree > /dev/null 2>&1; then
  EXPANDED_TARGETS=()
  for target in "${TARGETS[@]}"; do
    if [[ -d "$target" ]]; then
      DIR_TARGETS=()
      # Raw names (-z): git otherwise quotes one with non-ASCII bytes, quotes or tabs, and
      # a quoted name is no file, so it would drop out unscanned.
      mapfile -d '' -t LISTED < <(git ls-files -z --cached --others --exclude-standard -- "$target")
      for path in "${LISTED[@]}"; do
        # Vendored upstream snapshots keep upstream code; keep in step with
        # tools/ci_changed_files.sh and .githooks/pre-push, which drop the same paths.
        case "$path" in
          src/third_party/* | android/third_party/libusb/* | android/third_party/librtlsdr/* | android/third_party/libairspy/*) continue ;;
        esac
        if [[ -f "$path" ]]; then
          DIR_TARGETS+=("$path")
        fi
      done
      if [[ ${#DIR_TARGETS[@]} -gt 0 ]]; then
        EXPANDED_TARGETS+=("${DIR_TARGETS[@]}")
      else
        EXPANDED_TARGETS+=("$target")
      fi
    else
      EXPANDED_TARGETS+=("$target")
    fi
  done
  TARGETS=("${EXPANDED_TARGETS[@]}")
fi

LOG_FILE=".semgrep.local.out"

ARGS=(
  --jobs "$SEMGREP_JOBS"
  --metrics=off
  --disable-version-check
  --no-git-ignore
  --exclude .deps-arch-toolchain
  --exclude ".deps-arch-toolchain/**"
  --exclude src/third_party
  --exclude "src/third_party/**"
  --exclude vcpkg_installed
  --exclude "vcpkg_installed/**"
  --exclude build
  --exclude "build/**"
)
if [[ $STRICT -eq 1 ]]; then
  ARGS+=(--error)
  if [[ $CUSTOM_CONFIGS -eq 0 ]]; then
    CONFIGS+=(p/c p/security-audit semgrep/dsd-neo.yml)
  fi
fi
for config in "${CONFIGS[@]}"; do
  ARGS+=(--config "$config")
done
if [[ -n "${DSD_SEMGREP_SARIF_OUT:-}" ]]; then
  ARGS+=(--sarif --output "$DSD_SEMGREP_SARIF_OUT")
fi

# Honor local PFFFT and TETRA_crypto checkouts even when they live inside the source tree.
analysis_cache="${DSD_ANALYSIS_BUILD_DIR:-build/dev-debug}/CMakeCache.txt"
if [[ -f "$analysis_cache" ]]; then
  for dependency in DSD_PFFFT_SOURCE_DIR DSD_TETRA_CRYPTO_SOURCE_DIR; do
    dependency_source=$(sed -n "s/^$dependency:INTERNAL=//p" "$analysis_cache")
    if [[ -n "$dependency_source" ]]; then
      dependency_relative="${dependency_source#"$ROOT_DIR/"}"
      ARGS+=(--exclude "$dependency_relative" --exclude "$dependency_relative/**")
    fi
  done
fi

set +e
semgrep "${ARGS[@]}" "${TARGETS[@]}" 2>&1 | tee "$LOG_FILE"
rc=${PIPESTATUS[0]}
set -e

# Semgrep still writes `nosemgrep`-suppressed matches into SARIF, and GitHub
# code scanning ignores the SARIF `suppressions` property that marks them. An
# uploaded suppression therefore lands as an open alert that no change to the
# tree can close. The run above is the gate; make the upload agree with it.
if [[ -n "${DSD_SEMGREP_SARIF_OUT:-}" && -f "$DSD_SEMGREP_SARIF_OUT" ]]; then
  if ! command -v cmake > /dev/null 2>&1; then
    echo "cmake not found; refusing to upload SARIF that still carries suppressed findings." >&2
    exit 1
  fi
  cmake -DSARIF_FILE="$DSD_SEMGREP_SARIF_OUT" -P "$ROOT_DIR/cmake/sarif_drop_suppressed.cmake"
fi

if [[ $rc -eq 0 ]]; then
  echo "Semgrep completed. Full output in $LOG_FILE"
else
  echo "Semgrep found issues (or failed). See $LOG_FILE for details." >&2
fi

exit "$rc"
