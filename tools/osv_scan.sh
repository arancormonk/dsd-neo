#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/osv_scan.sh [--sarif-out FILE] [--] [paths...]

Runs OSV-Scanner source dependency/vendored-code scanning, with the pinned
PFFFT and TETRA_crypto commits and the Android app's resolved Maven packages.
Default path: .

Environment:
  DSD_OSV_SCANNER_IMAGE       Docker image fallback (default: pinned OSV_SCANNER_IMAGE)
  DSD_OSV_SARIF_OUT           Optional SARIF output path.
USAGE
}

SARIF_OUT="${DSD_OSV_SARIF_OUT:-}"
TARGETS=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --sarif-out)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --sarif-out" >&2
        exit 2
      fi
      SARIF_OUT="$2"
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

if [[ ${#TARGETS[@]} -eq 0 ]]; then
  TARGETS=(.)
fi

# shellcheck source=tools/ci-dependency-pins.env
# shellcheck disable=SC1091
source "$ROOT_DIR/tools/ci-dependency-pins.env"
PINNED_OSV_IMAGE="${OSV_SCANNER_IMAGE:?OSV_SCANNER_IMAGE is required}"
OSV_IMAGE="${DSD_OSV_SCANNER_IMAGE:-$PINNED_OSV_IMAGE}"
LOG_FILE=".osv-scanner.local.out"

# Fetched sources have no lockfile in the tree; scan their pinned commits explicitly.
FETCHED_OSV_DIR=$(mktemp -d /tmp/dsd-osv-fetched.XXXXXX)
trap 'rm -rf "$FETCHED_OSV_DIR"' EXIT
python3 tools/pffft_metadata.py --osv "$FETCHED_OSV_DIR/osv-scanner-custom.json"
python3 tools/tetra_crypto_metadata.py --osv "$FETCHED_OSV_DIR/osv-scanner-tetra-crypto.json"
# Nor does the Gradle project: its packages come from the lock android-ci holds the build to.
python3 tools/android_osv_packages.py --osv "$FETCHED_OSV_DIR/osv-scanner-android.json"

run_osv() {
  local format="$1"
  local output_file="${2:-}"
  local args=(scan source --recursive --format "$format" --verbosity error)
  if [[ -n "$output_file" ]]; then
    args+=(--output "$output_file")
  fi
  args+=(--lockfile "osv-scanner:$FETCHED_OSV_DIR/osv-scanner-custom.json")
  args+=(--lockfile "osv-scanner:$FETCHED_OSV_DIR/osv-scanner-tetra-crypto.json")
  args+=(--lockfile "osv-scanner:$FETCHED_OSV_DIR/osv-scanner-android.json" "${TARGETS[@]}")

  if command -v osv-scanner > /dev/null 2>&1; then
    osv-scanner "${args[@]}"
  elif command -v docker > /dev/null 2>&1; then
    docker run --rm \
      --volume "$ROOT_DIR:/src" \
      --volume "$FETCHED_OSV_DIR:$FETCHED_OSV_DIR:ro" \
      --workdir /src \
      "$OSV_IMAGE" \
      "${args[@]}"
  else
    echo "osv-scanner not found and docker is unavailable." >&2
    return 127
  fi
}

set +e
{
  echo "OSV-Scanner targets: ${TARGETS[*]}"
  run_osv vertical
} 2>&1 | tee "$LOG_FILE"
plain_rc=${PIPESTATUS[0]}

sarif_rc=0
if [[ -n "$SARIF_OUT" ]]; then
  run_osv sarif "$SARIF_OUT" >> "$LOG_FILE" 2>&1
  sarif_rc=$?
fi
set -e

rc=$plain_rc
# The generated inputs always name packages, so an empty scan means they were not read.
if [[ $rc -eq 128 ]]; then
  echo "osv-scan: OSV-Scanner found no packages; nothing was scanned." >&2
fi
if [[ $rc -eq 0 && $sarif_rc -ne 0 ]]; then
  rc=$sarif_rc
fi

if [[ $rc -eq 0 ]]; then
  echo "OSV-Scanner completed. Full output in $LOG_FILE"
else
  echo "OSV-Scanner found issues or failed. See $LOG_FILE for details." >&2
fi
exit "$rc"
