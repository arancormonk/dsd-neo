#!/usr/bin/env bash
set -euo pipefail

# Run Clang Static Analyzer via scan-build on a dedicated temporary build tree.
# Intended for CI or explicit local runs (heavier than per-file analyzers).
# Excludes vendored third-party code under src/third_party and android/third_party
# (a desktop test builds the vendored librtlsdr against stub libusb).

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

# A compiler launcher (CMAKE_C_COMPILER_LAUNCHER=ccache, from the environment or a host default) wraps scan-build's
# compiler wrapper: a cache hit replays the analyzer's warnings without running it, so no report is written and the
# strict count reads a unit with findings as clean. Every unit is analyzed afresh.
export CCACHE_DISABLE=1

usage() {
  cat << 'USAGE'
Usage: tools/scan_build.sh [--strict] [--jobs N] [--build-dir DIR] [--output-dir DIR] [--target NAME]... [--shard I/N] [--reuse-build-dir] [--reuse-output-dir] [--cmake-arg ARG]...

Options:
  --strict          Fail on analyzer bugs and enable extra security/portability checkers.
  --jobs N          Parallel build jobs (default: detected CPU count).
  --build-dir DIR   Build directory (default: build/scan-build-debug).
  --output-dir DIR  scan-build report output dir (default: .scan-build.local).
  --target NAME     Build only the specified CMake target (repeatable).
  --shard I/N       Analyze only part I of N. Every unit is still compiled, and the N parts together analyze each of
                    them once (tools/lib/scan_build_shard_launcher.sh). The part's build tree, reports and log are
                    build/scan-build-part-I-of-N, -reports and .out, and it always starts from an empty tree.
  --reuse-build-dir Keep existing build directory instead of deleting it first.
  --reuse-output-dir
                    Keep existing scan-build output directory instead of deleting it first.
  --cmake-arg ARG   Extra CMake configure argument (repeatable).
USAGE
}

STRICT=0
JOBS=""
BUILD_DIR=""
OUTPUT_DIR=""
LOG_FILE=".scan-build.local.out"
CMAKE_ARGS=()
TARGETS=()
SHARD=""
REUSE_BUILD_DIR=0
REUSE_OUTPUT_DIR=0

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
      JOBS="$2"
      shift 2
      ;;
    --build-dir)
      if [[ $# -lt 2 || -z "$2" ]]; then
        echo "Missing value for --build-dir" >&2
        exit 2
      fi
      BUILD_DIR="$2"
      shift 2
      ;;
    --output-dir)
      if [[ $# -lt 2 || -z "$2" ]]; then
        echo "Missing value for --output-dir" >&2
        exit 2
      fi
      OUTPUT_DIR="$2"
      shift 2
      ;;
    --target)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --target" >&2
        exit 2
      fi
      TARGETS+=("$2")
      shift 2
      ;;
    --shard)
      if [[ $# -lt 2 || ! "$2" =~ ^([1-9][0-9]?)/([1-9][0-9]?)$ ]] || ((BASH_REMATCH[1] > BASH_REMATCH[2])); then
        echo "--shard needs I/N with 1 <= I <= N <= 99" >&2
        exit 2
      fi
      SHARD="$2"
      shift 2
      ;;
    --reuse-build-dir)
      REUSE_BUILD_DIR=1
      shift
      ;;
    --reuse-output-dir)
      REUSE_OUTPUT_DIR=1
      shift
      ;;
    --cmake-arg)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --cmake-arg" >&2
        exit 2
      fi
      CMAKE_ARGS+=("$2")
      shift 2
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ -n "$SHARD" ]]; then
  # A unit another part already built is current, so this part would skip it and still report success.
  if [[ $REUSE_BUILD_DIR -eq 1 || $REUSE_OUTPUT_DIR -eq 1 ]]; then
    echo "--shard does not reuse a build or output directory" >&2
    exit 2
  fi
  part="build/scan-build-part-${SHARD%/*}-of-${SHARD#*/}"
  BUILD_DIR="${BUILD_DIR:-$part}"
  OUTPUT_DIR="${OUTPUT_DIR:-$part-reports}"
  LOG_FILE="$part.out"
fi
BUILD_DIR="${BUILD_DIR:-build/scan-build-debug}"
OUTPUT_DIR="${OUTPUT_DIR:-.scan-build.local}"

if ! command -v scan-build > /dev/null 2>&1; then
  echo "scan-build not found. Please install clang-tools." >&2
  exit 1
fi
if ! command -v cmake > /dev/null 2>&1; then
  echo "cmake not found. Please install cmake." >&2
  exit 1
fi

print_scan_build_version() {
  if scan-build --version > /dev/null 2>&1; then
    scan-build --version
    return 0
  fi

  if scan-build -version > /dev/null 2>&1; then
    scan-build -version
    return 0
  fi

  echo "scan-build path: $(command -v scan-build)"
  return 0
}

if [[ -z "$JOBS" ]]; then
  JOBS=$(nproc 2> /dev/null || sysctl -n hw.ncpu 2> /dev/null || echo 4)
fi

if [[ -n "$SHARD" ]]; then
  export DSD_SCAN_SHARD_INDEX="${SHARD%/*}" DSD_SCAN_SHARD_COUNT="${SHARD#*/}"
  # After the caller's arguments, so that nothing else launches the compilers.
  CMAKE_ARGS+=(
    "-DCMAKE_C_COMPILER_LAUNCHER=$ROOT_DIR/tools/lib/scan_build_shard_launcher.sh"
    "-DCMAKE_CXX_COMPILER_LAUNCHER=$ROOT_DIR/tools/lib/scan_build_shard_launcher.sh"
  )
fi

SCAN_ARGS=(
  --keep-empty
  -o "$OUTPUT_DIR"
  --exclude "$ROOT_DIR/src/third_party"
  --exclude "$ROOT_DIR/android/third_party"
)
if [[ $STRICT -eq 1 ]]; then
  # No --status-bugs: the strict verdict counts the reports itself, in count_reports_but_clang_header_false_positives().
  SCAN_ARGS+=(
    -analyze-headers
    --force-analyze-debug-code
    -maxloop 8
    -enable-checker security.ArrayBound
    -enable-checker security.FloatLoopCounter
    -enable-checker security.PointerSub
    -enable-checker security.VAList
    -enable-checker security.cert.env.InvalidPtr
    -enable-checker security.insecureAPI.DeprecatedOrUnsafeBufferHandling
    -enable-checker security.insecureAPI.rand
    -enable-checker security.insecureAPI.strcpy
    -enable-checker optin.portability.UnixAPI
  )
fi

# shellcheck source=tools/lib/scan_build_reports.sh
source "$ROOT_DIR/tools/lib/scan_build_reports.sh"

# The fetched third-party sources: pffft and the TETRA crypto (FetchContent, cached INTERNAL) and the patched desktop
# libairspy and librtlsdr a test build may name (DSD_TEST_DESKTOP_USB_SOURCES, cached PATH).
dependency_source_dirs() {
  local dependency dir
  for dependency in DSD_PFFFT_SOURCE_DIR DSD_TETRA_CRYPTO_SOURCE_DIR DSD_TEST_DESKTOP_USB_SOURCES; do
    dir=$(sed -n "s/^$dependency:[A-Z]*=//p" "$BUILD_DIR/CMakeCache.txt" 2> /dev/null || true)
    if [[ -z "$dir" ]]; then
      continue
    fi
    if [[ "$dependency" == DSD_TEST_DESKTOP_USB_SOURCES ]]; then
      # The parent of the two checkouts the test build compiles from, which may hold other trees (this one): only
      # those two are dependencies.
      printf '%s\n' "${dir%/}/libairspy" "${dir%/}/librtlsdr"
    else
      printf '%s\n' "$dir"
    fi
  done
}

# -analyze-headers also analyzes every function in Clang's own intrinsic headers, and --exclude keeps the excluded
# sources in the analysis. Two kinds of report are left out of the strict count (tools/lib/scan_build_reports.sh):
# cetintrin.h's two deliberate uninitialized builtin arguments, and a report that ends in Clang's headers with every
# step in an excluded dependency source or those headers. Any other report fails the run. Only the run directories
# this invocation added are counted (see previous_runs), as --status-bugs did. Prints how many reports are left.
count_reports_but_clang_header_false_positives() {
  local analyzer_clang resource_dir run report left=0
  local -a dependency_dirs
  analyzer_clang="$(dirname "$(command -v scan-build)")/clang"
  if [[ ! -x "$analyzer_clang" ]]; then
    analyzer_clang=clang
  fi
  resource_dir=$("$analyzer_clang" -print-resource-dir 2> /dev/null || true)
  mapfile -t dependency_dirs < <(dependency_source_dirs)
  dependency_dirs+=("$ROOT_DIR/src/third_party" "$ROOT_DIR/android/third_party")
  while IFS= read -r -d '' run; do
    if grep -q -F -x -- "$run" <<< "$previous_runs"; then
      continue
    fi
    while IFS= read -r -d '' report; do
      if scan_report_is_cet_header_false_positive "$report" "$resource_dir"; then
        echo "Not counting Clang header false positive: $report" >&2
        continue
      fi
      if scan_report_is_dependency_only "$report" "$resource_dir" "${dependency_dirs[@]}"; then
        echo "Not counting dependency code reaching a Clang header: $report" >&2
        continue
      fi
      left=$((left + 1))
    done < <(find "$run" -maxdepth 1 -name 'report-*.html' -print0)
  done < <(find -H "$OUTPUT_DIR" -mindepth 1 -maxdepth 1 -type d -print0 2> /dev/null)
  echo "$left"
}

for d in "$BUILD_DIR" "$OUTPUT_DIR"; do
  if [[ -z "$d" || "$d" == "/" ]]; then
    echo "Refusing to remove unsafe path: '$d'" >&2
    exit 2
  fi
done

if [[ $REUSE_BUILD_DIR -eq 0 ]]; then
  rm -rf "$BUILD_DIR"
fi
if [[ $REUSE_OUTPUT_DIR -eq 0 ]]; then
  rm -rf "$OUTPUT_DIR"
fi
mkdir -p "$(dirname "$LOG_FILE")"

BUILD_CMD=(cmake --build "$BUILD_DIR" -j "$JOBS")
if [[ ${#TARGETS[@]} -gt 0 ]]; then
  BUILD_CMD+=(--target "${TARGETS[@]}")
fi

# The run directories a reused output directory already holds; the strict verdict skips them. -H (above) follows an
# output directory given as a symlink, as scan-build itself does when it writes there.
previous_runs=""
if [[ -d "$OUTPUT_DIR" ]]; then
  previous_runs=$(find -H "$OUTPUT_DIR" -mindepth 1 -maxdepth 1 -type d)
fi

set +e
{
  echo "scan-build version:"
  print_scan_build_version
  echo "Excluding analyzer paths: $ROOT_DIR/src/third_party $ROOT_DIR/android/third_party"
  if [[ ${#TARGETS[@]} -gt 0 ]]; then
    echo "Scoped build targets: ${TARGETS[*]}"
  else
    echo "Scoped build targets: <all>"
  fi
  echo "Shard: ${SHARD:-<all>}"
  echo "Reuse build dir: $([[ $REUSE_BUILD_DIR -eq 1 ]] && echo yes || echo no)"
  echo "Reuse output dir: $([[ $REUSE_OUTPUT_DIR -eq 1 ]] && echo yes || echo no)"
  echo ""
  echo "Configuring analysis build in $BUILD_DIR ..."
  scan-build "${SCAN_ARGS[@]}" cmake -S . -B "$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DDSD_ENABLE_QT_UI=OFF \
    "${CMAKE_ARGS[@]}" || exit $?
  # The fetched third-party sources (dependency_source_dirs) are excluded too.
  while IFS= read -r dependency_source_dir; do
    SCAN_ARGS+=(--exclude "$dependency_source_dir")
  done < <(dependency_source_dirs)
  echo ""
  echo "Building under scan-build ..."
  scan-build "${SCAN_ARGS[@]}" "${BUILD_CMD[@]}"
} 2>&1 | tee "$LOG_FILE"
rc=${PIPESTATUS[0]}
set -e

if [[ $STRICT -eq 1 && $rc -eq 0 ]]; then
  bugs=$(count_reports_but_clang_header_false_positives 2>> "$LOG_FILE")
  echo "scan-build: $bugs bug(s) counted, Clang header false positives aside" | tee -a "$LOG_FILE"
  if [[ $bugs -gt 0 ]]; then
    rc=1
  fi
fi

if [[ $rc -eq 0 ]]; then
  echo "scan-build completed. Reports in $OUTPUT_DIR, log in $LOG_FILE"
else
  echo "scan-build found issues or failed. Reports in $OUTPUT_DIR, log in $LOG_FILE" >&2
fi

exit "$rc"
