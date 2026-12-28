#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/docker_linux_install_matrix.sh (--all | --distro ID [--distro ID ...]) [options]

Validate tools/install_linux.sh in pinned Linux container images.

Each distro validates default user-prefix and staged system-prefix Release
installs, then configures a separate Debug build and runs the CTest suite.

Options:
  --all          Run every distro in the matrix.
  --distro ID   Run one distro. Repeat for multiple distros.
  --no-tests    Skip the Debug build and CTest run (install validation only).
  --list        Print supported distro IDs.
  --jobs N      Build parallelism inside containers.
  -h, --help    Show this help.
USAGE
}

DISTROS=(
  ubuntu-26.04
  ubuntu-24.04
  debian-13
  debian-12
  fedora-45
  rocky-10
  almalinux-10
  centos-stream-10
  opensuse-leap-16.1
  opensuse-tumbleweed
  alpine-3.24
  arch
)

list_distros() {
  printf '%s\n' "${DISTROS[@]}"
}

# shellcheck source=tools/ci-dependency-pins.env
# shellcheck disable=SC1091
source "$ROOT_DIR/tools/ci-dependency-pins.env"

image_for_distro() {
  case "$1" in
    ubuntu-26.04) printf '%s\n' "${INSTALL_UBUNTU_2604_IMAGE:?}" ;;
    ubuntu-24.04) printf '%s\n' "${INSTALL_UBUNTU_2404_IMAGE:?}" ;;
    debian-13) printf '%s\n' "${INSTALL_DEBIAN_13_IMAGE:?}" ;;
    debian-12) printf '%s\n' "${INSTALL_DEBIAN_12_IMAGE:?}" ;;
    fedora-45) printf '%s\n' "${INSTALL_FEDORA_45_IMAGE:?}" ;;
    rocky-10) printf '%s\n' "${INSTALL_ROCKY_10_IMAGE:?}" ;;
    almalinux-10) printf '%s\n' "${INSTALL_ALMALINUX_10_IMAGE:?}" ;;
    centos-stream-10) printf '%s\n' "${INSTALL_CENTOS_STREAM_10_IMAGE:?}" ;;
    opensuse-leap-16.1) printf '%s\n' "${INSTALL_OPENSUSE_LEAP_161_IMAGE:?}" ;;
    opensuse-tumbleweed) printf '%s\n' "${INSTALL_OPENSUSE_TUMBLEWEED_IMAGE:?}" ;;
    alpine-3.24) printf '%s\n' "${INSTALL_ALPINE_324_IMAGE:?}" ;;
    arch) printf '%s\n' "${ARCHLINUX_BASE_DEVEL_IMAGE:?}" ;;
    *) return 1 ;;
  esac
}

# Most distros must prove every radio backend is installable. openSUSE Leap
# 16.1 ships rtl-sdr but has no SoapySDR or libairspy package, and
# EPEL 10 has rtl-sdr and SoapySDR but no libairspy, so those validate with
# whichever backends are available.
radio_mode_for_distro() {
  case "$1" in
    opensuse-leap-16.1 | rocky-10 | almalinux-10 | centos-stream-10) printf '%s\n' auto ;;
    *) printf '%s\n' required ;;
  esac
}

# These ship a Qt older than the 6.10 the desktop window needs, so the installer leaves it out there.
window_mode_for_distro() {
  case "$1" in
    ubuntu-24.04 | debian-13 | debian-12) printf '%s\n' auto ;;
    *) printf '%s\n' required ;;
  esac
}

validate_image_pin() {
  image=$1
  if [[ ! "$image" =~ @sha256:[0-9a-f]{64}$ ]]; then
    echo "Image must be pinned as image@sha256:<64 hex chars>: $image" >&2
    exit 1
  fi
}

list_archive_paths() {
  local path
  git ls-files -z --cached --others --exclude-standard |
    while IFS= read -r -d '' path; do
      if [[ -e "$path" || -L "$path" ]]; then
        printf '%s\0' "$path"
      fi
    done
}

SELECTED=()
JOBS=${DSD_NEO_BUILD_JOBS:-}
RUN_TESTS=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --all)
      SELECTED=("${DISTROS[@]}")
      shift
      ;;
    --distro)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --distro" >&2
        exit 2
      fi
      SELECTED+=("$2")
      shift 2
      ;;
    --jobs)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --jobs" >&2
        exit 2
      fi
      JOBS=$2
      shift 2
      ;;
    --no-tests)
      RUN_TESTS=0
      shift
      ;;
    --list)
      list_distros
      exit 0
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

if [[ ${#SELECTED[@]} -eq 0 ]]; then
  usage >&2
  exit 2
fi

if ! command -v docker > /dev/null 2>&1; then
  echo "docker not found; required for install matrix validation." >&2
  exit 1
fi

if [[ -z "$JOBS" ]]; then
  if command -v nproc > /dev/null 2>&1; then
    JOBS=$(nproc)
  else
    JOBS=2
  fi
fi

run_one() {
  distro=$1
  image=$(image_for_distro "$distro") || {
    echo "Unknown distro: $distro" >&2
    echo "Known distros:" >&2
    list_distros >&2
    exit 2
  }
  validate_image_pin "$image"
  radio_mode=$(radio_mode_for_distro "$distro")
  window_mode=$(window_mode_for_distro "$distro")

  echo "==> Validating $distro with $image (radio: $radio_mode, window: $window_mode)"

  list_archive_paths |
    tar --null -T - -cf - |
    docker run --rm --pull=always -i \
      --label org.dsd-neo.install-matrix="$distro" \
      --env "DSD_NEO_BUILD_JOBS=$JOBS" \
      --env "DSD_NEO_MATRIX_TESTS=$RUN_TESTS" \
      --env "DSD_NEO_MATRIX_RADIO=$radio_mode" \
      --env "DSD_NEO_MATRIX_WINDOW=$window_mode" \
      "$image" \
      sh -lc '
        set -eu
        if ! command -v tar > /dev/null 2>&1; then
          if command -v apt-get > /dev/null 2>&1; then
            export DEBIAN_FRONTEND=noninteractive
            apt-get update
            apt-get install -y --no-install-recommends tar
          elif command -v dnf > /dev/null 2>&1; then
            dnf install -y tar
          elif command -v zypper > /dev/null 2>&1; then
            zypper --non-interactive --gpg-auto-import-keys refresh
            zypper --non-interactive install --no-recommends tar
          elif command -v apk > /dev/null 2>&1; then
            apk add --no-cache tar
          elif command -v pacman > /dev/null 2>&1; then
            pacman -Syu --noconfirm --needed tar
          else
            echo "tar not found and no supported package manager is available" >&2
            exit 1
          fi
        fi
        mkdir -p /workspace
        tar -xf - -C /workspace
        cd /workspace
        chmod +x tools/install_linux.sh tools/fetch-pinned-git.sh
        # The window where this distribution has the Qt for it, drawn once without a display; none elsewhere.
        check_window() {
          if [ "$DSD_NEO_MATRIX_WINDOW" = required ]; then
            test -x "$1/bin/dsd-neo-gui"
            test -f "$1/share/applications/dsd-neo.desktop"
            window_status=0
            window_output=$(QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software \
              "$1/bin/dsd-neo-gui" --self-test 2>&1) || window_status=$?
            printf "%s\n" "$window_output"
            test "$window_status" -eq 0
            # A screen that names something this Qt does not have.
            case "$window_output" in *qrc:/*) exit 1 ;; esac
          else
            test ! -e "$1/bin/dsd-neo-gui"
          fi
        }

        echo "==> Default user-prefix install"
        tools/install_linux.sh --yes --build-dir /tmp/dsd-neo-build-user
        test -x "$HOME/.local/bin/dsd-neo"
        "$HOME/.local/bin/dsd-neo" -h > /dev/null
        check_window "$HOME/.local"

        echo "==> System-prefix staged install"
        tools/install_linux.sh \
          --yes \
          --prefix /usr/local \
          --deps-prefix /usr/local \
          --build-dir /tmp/dsd-neo-build \
          --destdir /tmp/dsd-neo-root \
          --radio "$DSD_NEO_MATRIX_RADIO" \
          --codec2 required \
          --window "$DSD_NEO_MATRIX_WINDOW"
        test -x /tmp/dsd-neo-root/usr/local/bin/dsd-neo
        /tmp/dsd-neo-root/usr/local/bin/dsd-neo -h > /dev/null
        check_window /tmp/dsd-neo-root/usr/local

        if [ "${DSD_NEO_MATRIX_TESTS:-1}" -eq 0 ]; then
          exit 0
        fi

        echo "==> Debug test build"
        # The archive carries no .git, and some TOOLS_* tests read the checkout
        # through git, so give them a one-commit repository of the same files.
        git -C /workspace init -q
        git -C /workspace add -A
        git -C /workspace -c user.name=install-matrix -c user.email=install-matrix@localhost \
          -c commit.gpgsign=false commit -q -m "install matrix snapshot"
        cmake -S /workspace -B /tmp/dsd-neo-build-debug -G Ninja \
          -DCMAKE_BUILD_TYPE=Debug \
          -DBUILD_TESTING=ON \
          -DDSD_ENABLE_LTO=OFF \
          -DDSD_ENABLE_FAST_MATH=OFF \
          -DDSD_WARNINGS_AS_ERRORS=OFF \
          -DDSD_ENABLE_RTLSDR=ON \
          -DDSD_ENABLE_SOAPYSDR=ON \
          -DDSD_ENABLE_QT_UI=OFF
        cmake --build /tmp/dsd-neo-build-debug -j "$DSD_NEO_BUILD_JOBS"
        ctest_status=0
        ctest --test-dir /tmp/dsd-neo-build-debug -j "$DSD_NEO_BUILD_JOBS" --output-on-failure || ctest_status=$?
        check_status=0
        bash tools/check_test_tmp_leftovers.sh /tmp/dsd-neo-build-debug || check_status=$?
        if [ "$ctest_status" -ne 0 ]; then exit "$ctest_status"; fi
        exit "$check_status"
      '
}

for distro in "${SELECTED[@]}"; do
  run_one "$distro"
done
