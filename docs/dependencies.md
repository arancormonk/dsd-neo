# Dependency Management

DSD-neo keeps runtime, packaging, and analysis dependencies explicit so changes
are reviewable.

## Compiled Dependencies

Required dependencies are:

- C compiler with C11 support
- C++ compiler with C++14 support
- CMake 3.20 or newer
- OpenSSL 3.x libcrypto
- `mbe-neo` 2.6.16+ CMake package from mbelib-neo
- libsndfile
- curses backend: ncursesw/PDCurses. macOS ships no `libncursesw` — its unified
  `libncurses` carries the wide entry points behind `_XOPEN_SOURCE_EXTENDED` —
  so configure prefers a wide ncurses when the host has one (including
  Homebrew's keg-only `ncurses`, which is on no default search path) and
  otherwise falls back to the SDK's curses, reporting which it took. Nothing in
  the ncurses path calls the wide API, so the fallback is a complete build;
  the SDK's ncurses 5.7 only lacks mouse-wheel support. The macOS DMG builds
  against vcpkg's ncurses (the `ncurses` overlay, which also installs the
  terminal database it ships).
- audio backend: PulseAudio by default on Unix-like systems, PortAudio on
  Windows and in the macOS DMG

Optional compiled dependencies are:

- librtlsdr for RTL-SDR input. RTL-SDR Blog V4 and V4 Lite dongles need
  librtlsdr 2.0.3 or newer (older releases misdetect their R828D/R828S tuners
  as an R820T); the versions this project pins for CI, Windows and Android
  builds are 2.0.3
- The release packages (Windows, AppImage, macOS and Android) build librtlsdr
  and libairspy from their pinned sources with dsd-neo's USB patches from
  `android/third_party/patches/`: the series
  `tools/usb_dependency_patches.sh series <libairspy|librtlsdr>` prints (the
  Android app's vendored librtlsdr also carries the Android-only `0001`, `0005`
  and `0006`). Without them a stop, a retune or a lost transfer can free a USB
  transfer that is still in flight or leave the RTL-SDR reader waiting forever,
  and a close right after a stream can leave the tuner running. Builds against a distribution's or
  Homebrew's librtlsdr and libairspy use those libraries as packaged.
  `tools/usb_dependency_patches.sh fetch <libairspy|librtlsdr> <dir>` checks out
  a pinned source with the patches applied, for a build of your own
- libusb-1.0 (headers, library and `libusb_reset_device`) for RTL-SDR stall
  recovery: a dongle that stops delivering samples is reset and reopened in
  place (see `docs/cli.md`, "Stall recovery"). Without it the build still works
  and a stall ends the session. librtlsdr's development package usually brings
  it (Windows gets it from the librtlsdr overlay's vcpkg dependency); configure
  reports `libusb for RTL-SDR stall recovery: ON` or `OFF`. Android builds never
  use it.
- libairspy for native Airspy R2 and Mini input (`DSD_ENABLE_AIRSPY`, found
  through pkg-config; see `docs/airspy.md`)
- SoapySDR 0.8.1 or newer for non-RTL SDR devices; the CMake package must
  export an imported target (`SoapySDR` or `SoapySDR::SoapySDR`)
- Codec2 for M17 voice. On Windows, Android and in the macOS DMG it comes from
  the vcpkg manifest (the pinned fork, `CODEC2_SHA`), and those presets set
  `DSD_REQUIRE_CODEC2=ON` (with `DSD_REQUIRE_CURL=ON`) so a missing dependency
  fails configure instead of silently dropping M17 voice or rdio uploads.
- libcurl 7.56.0 or newer for rdio-scanner API uploads. Builds older than
  7.85 use the integer protocol-mask option needed by the Ubuntu 20.04
  AppImage toolchain; remove that branch when portable packaging no longer
  supports libcurl below 7.85.
- expat 2.x for RadioReference trunking-data import. On Windows, Android and in
  the macOS DMG it comes from the vcpkg manifest, and those presets set
  `DSD_REQUIRE_EXPAT=ON`.
- PortAudio on non-Windows builds when selected
- help2man for generated man pages

Vendored and embedded third-party components include:

- pffft-neo (derived from PFFFT) from the immutable `arancormonk/pffft-neo` revision in
  `tools/ci-dependency-pins.env`, compiled into the internal `dsd-neo_pffft` target
- TETRA_crypto TEA1/TEA2/TEA3 keystream generators from the immutable
  `MidnightBlueLabs/TETRA_crypto` revision in `tools/ci-dependency-pins.env`,
  compiled into the internal `dsd-neo_tetra_crypto` target
- Tiny AES code in `src/crypto/crypt-aes.c`

Vendored code and embedded upstream-derived snippets retain upstream notices.
License and attribution details are in `THIRD_PARTY.md`.

Registry-managed vcpkg dependencies are pinned by the manifest
`builtin-baseline` (`9eec002df1cd109f8f104cd966a763daf9751489` in the current
manifest). The baseline, overlay ports, and triplets are the source of truth
for exact registry versions; system-package builds enforce the OpenSSL
requirement through `find_package(OpenSSL 3.0 REQUIRED)`.

## Packaging Dependencies

Windows, Android and macOS DMG builds use vcpkg overlays under `vcpkg-ports/`
and triplets under `vcpkg-triplets/`. The Windows zip's SoapySDR pieces come from overlays too:
`soapysdr` (the registry port's SoapySDR 0.8.1 with a `tools` feature that
builds `SoapySDRUtil.exe`, which the registry port leaves out), the device
library `hackrf` (libhackrf, release 2026.01.3), and the modules
`soapy-airspy` and `soapy-hackrf`, which build against the overlays' libraries
(`soapy-airspy` against the held `airspy` overlay below).

The macOS DMG (`macos-arm64-release` preset, `arm64-osx-dynamic-release`
triplet) takes every library it bundles from the same manifest and baseline:
OpenSSL, libcurl (on OpenSSL, verifying against the macOS trust store), zlib,
expat, libsndfile with its codecs, the pinned codec2 fork, PortAudio, libusb,
ncurses with its terminal database, SoapySDR 0.8.1 without modules, and
mbelib-neo. Homebrew supplies build tools only. The triplet is shared, not
static: SoapySDR is shared-only, and the patched librtlsdr and libairspy, which
the DMG job still builds itself (the `airspy` overlay's build is Windows-only),
load the same libusb as dsd-neo. The triplet's `VCPKG_OSX_DEPLOYMENT_TARGET`
is the oldest macOS the DMG runs on; the preset and the patched builds use the
same value, and `tools/check_macos_portable_deps.sh` checks every staged file
against it. `DSD-neo.app` on the DMG, the desktop window, is built with Qt's own
kit for macOS (`tools/ci_fetch_qt.sh macos`), whose files are for macOS 13, and
has a copy of the same libraries, so it needs the same macOS as the rest. The bundled SoapySDR 0.8.1 cannot load Homebrew's SoapySDR 0.9
modules. AppImage builds use pinned CI source checkouts for compiled
dependencies that are not suitable from the Ubuntu 20.04 base image, including
SoapySDR 0.8.1 or newer, and share them between the terminal program and the
desktop window, which is built on Ubuntu 22.04 (x86_64) or 24.04 (aarch64).
Linux source-install validation uses pinned Docker images from
`tools/ci-dependency-pins.env` to exercise apt, dnf, zypper, apk, and pacman bootstrap paths. Overlay ports, CI source checkouts, and validation
container images must use immutable source references and hashes as described in
`docs/supply-chain-guardrails.md`.

AppImage's pinned libcrypto tracks OpenSSL 3.5 LTS (supported through April 2030),
independently of the vcpkg registry's OpenSSL version. Keep each runtime's
`libssl` and `libcrypto` compatible: a newer `libssl.so.3` can require symbols
that an older `libcrypto.so.3` does not provide despite the shared major version.
In the AppImage the window's libcurl gets both from that one build.
The AppImage build installs CMake 4. SoapySDR, libairspy and linuxdeploy
still declare CMake minimums older than 3.5, which CMake 4 rejects, so their
builds pass `-DCMAKE_POLICY_VERSION_MINIMUM=3.5`. Drop the option for a source
once its pinned revision declares 3.5 or newer.

Two packaging pins are held below upstream on purpose:

- SoapySDR stays on 0.8.1. SoapySDR 0.9.0 moves the module ABI to `0.9`, and
  the AppImage loads the SoapySDR device modules installed on the host, which
  every distribution still builds for `0.8`. Move it once distributions ship
  0.9 modules. The Windows zip's bundled modules are built against the same
  0.8.1 and would move with it, but modules Windows users add from elsewhere
  would then need the `0.9` ABI too.
- libairspy stays on `bd15be38e91ebaa3e0bebb1e320255bde4ccf059`. Upstream's
  June 2025 "Copyright Update" commits put `iqconverter_float.*` and
  `iqconverter_int16.*` under a license that allows distribution only within
  the Airspy ecosystem. dsd-neo ships those files in its Android, AppImage,
  macOS and Windows packages, so it cannot take a later revision unless
  upstream restores a redistributable license.

## Tooling Dependencies

CI and local quality tools are tracked through:

- `.github/requirements/*.in`
- `.github/requirements/*.txt`
- `.github/semgrep-overrides.txt`
- `.github/dependabot.yml`
- `.github/workflows/*.yml`
- `tools/*.sh` and `tools/lib/*.sh`

Hashed Python requirements are used where Python tooling is installed in CI.
GitHub Actions are pinned to immutable commit SHAs by policy.

Semgrep 1.190.0 pins two vulnerable dependency ranges:

- `mcp==1.29.0`, which is affected by
  [GHSA-84m7-p3x7-pcfv](https://github.com/modelcontextprotocol/python-sdk/security/advisories/GHSA-84m7-p3x7-pcfv).
  `.github/semgrep-overrides.txt` replaces it with `mcp==1.30.0`.
- `wcmatch~=8.3`, which holds `wcmatch` below the fixes for
  [GHSA-53pm-wgxf-c6qf](https://github.com/advisories/GHSA-53pm-wgxf-c6qf) (11.2)
  and [GHSA-5fhc-4v76-7q52](https://github.com/advisories/GHSA-5fhc-4v76-7q52) (13.0).
  `.github/semgrep-overrides.txt` replaces it with `wcmatch==13.0.2`.

Regenerate the complete hashed lockfile with the command in its header, including
`--override .github/semgrep-overrides.txt`. Install it with
`python -m pip install --require-hashes --no-deps -r .github/requirements/semgrep.txt`
in a dedicated Python 3.14 environment. CI checks that `pip check` reports only
the exact Semgrep/MCP and Semgrep/wcmatch metadata conflicts, then runs
the Semgrep guardrails. When a Semgrep release accepts a patched version, drop
that override and its expected conflict line. When none remain, also remove
`--no-deps` and the expected-conflict check; regenerate the lockfile and require
an ordinary `pip check` to pass. Bumping the Semgrep pin changes the version in
the expected conflict lines too. This affects CI tooling only.

The overrides stay outside `.github/requirements/` because Dependabot compiles
the files there with pip-compile, which has no override option: with the
overrides in `semgrep.in` it failed on the conflict and proposed no Semgrep
update at all. A Dependabot pull request for Semgrep is therefore a notice, not
a finished change. Its lockfile holds the vulnerable versions and the `pip check`
step rejects it, so regenerate the lockfile with the overrides and update the
expected conflict lines before merging.

The C/C++ quality jobs run in the pinned Arch Linux image
(`ARCHLINUX_BASE_DEVEL_IMAGE`) through `tools/ci_arch_toolchain.sh`, which takes
clang, clang-tidy, clang-format and scan-build from the Arch repositories at run
time (check the LLVM major with `clang --version` in the image) and builds
include-what-you-use from `IWYU_SHA`. IWYU compiles against the LLVM it is built
with and each IWYU commit supports one LLVM major, so when Arch moves to a new
LLVM major, move `IWYU_SHA` to a commit built for it in the same change, along
with the image digest. The inline `archlinux:base-devel@sha256:` copies in
`.github/workflows/linux-ci.yaml` (a container image cannot read the env file)
must move together with `ARCHLINUX_BASE_DEVEL_IMAGE` in
`tools/ci-dependency-pins.env`; `tools/check_workflow_download_pins.sh` fails
when any of them differs.

`KOTLIN_COMPILER_VERSION` and `KOTLIN_COMPILER_SHA256` pin the Kotlin compiler
that the arm64 ctest legs download for the `ANDROID_*_JVM` tests, since their
runner image ships Java but no Kotlin. Move both together, taking the digest from
the release's `kotlin-compiler-<version>.zip.sha256` and checking it against the
downloaded archive; `tools/check_workflow_download_pins.sh` fails if a workflow
unpacks the compiler without checking it against `KOTLIN_COMPILER_SHA256`.

## Monitoring

The project monitors dependencies through:

- Dependabot for GitHub Actions and Python requirements
- GitHub dependency review on pull requests
- OSV-Scanner through `tools/osv_scan.sh`
- scheduled guardrail CI
- OpenSSF Scorecard

If a vulnerability is reported in a dependency:

1. Determine whether the vulnerable code is present and reachable.
2. Update or patch the dependency when exploitable.
3. If not exploitable, document the reason in the narrowest available
   suppression, VEX note, or advisory note.
4. Add tests or checks when the issue could regress.

## Update Policy

Dependency updates should:

- preserve license notices
- avoid unrelated refactors
- update documentation when dependency behavior or requirements change
- run focused protocol, DSP, runtime, or packaging tests as applicable
- run `tools/osv_scan.sh`
- receive human review when they affect compiled code, workflows, packaging, or
  release behavior

Native Airspy R2/Mini support is optional (`DSD_ENABLE_AIRSPY`, `DSD_REQUIRE_AIRSPY`) and uses libairspy directly. Install `libairspy-dev` on Debian/Ubuntu or `airspy` with Homebrew. Windows uses the pinned overlay; Android builds the vendored driver against its shared libusb. See [Airspy](airspy.md).

## Pinned PFFFT source

`cmake/Pffft.cmake` uses CMake 3.20-compatible FetchContent to acquire the fixed
commit archive of <https://github.com/arancormonk/pffft-neo> with TLS and SHA-256
verification. Only `pffft.c`, `pffft_common.c` and, in SIMD builds, two
translation units of pffft-neo's runtime-selected x86-64 code are compiled;
pffft-neo's own CMake project, tests and benchmarks are not built. The first
configure needs HTTPS access to codeload.github.com. The FFT stays embedded, with
no additional runtime package.

- `pffft_wide_tu.c`, the 8-lane AVX2 backend, with MSVC on x64 only (`/arch:AVX2
  /GL-`); GCC and Clang build that backend inside `pffft.c`.
- `pffft_v3_tu.c`, the 4-lane transforms compiled again for AVX2 and FMA, which
  `pffft.c` picks where they beat its baseline and 8-lane code (portable x86-64
  builds on Intel and AMD CPUs, mostly complex transforms of 64 to 1024 points).
  GCC and Clang compile it with `-fno-lto`, MSVC on x64 with `/arch:AVX2 /GL-`, so
  link-time optimization cannot move AVX2 code into code that runs before the CPU
  check; on other targets and in Debug builds it holds no code. MSVC on ARM64 and
  x86 leaves it out.

Both run only after `pffft.c`'s CPU check. Left out on purpose, as measurements
for later: `pffft_prefetch_tu.c` (prefetching passes for Intel big cores, from
2048 points) and `pffft_lines_tu.c` (whole-line stores for Cortex-A53-only
systems, from 512 points). Without them `pffft.c` runs neither.

mbelib-neo embeds its own pinned pffft-neo (`MBELIB_PFFFT_SHA`; with mbelib-neo
2.6.16 the revision dsd-neo compiles, `e8596da`). Shared mbelib builds
keep their copy private. Android links mbelib statically, and both copies define
the same names, so the linker takes the first archive's copy for both callers. The
top-level `CMakeLists.txt` links Android programs to mbelib through
`dsd-neo_mbe_link`, which puts `dsd-neo_pffft` ahead of mbelib on every link line,
so the CLI and the app hold the revision dsd-neo pins and its SBOM records. The
target also requires `pffft_internal_x86_probe`, which dsd-neo's `pffft.c` defines.
A copy that lacks it (mbelib 2.6.15's `fd97fd6`) makes a link that took mbelib's
copy first fail with duplicate definitions rather than ship it; while both pins
name one revision, as now, either order links the same code. Before moving one pin
without the other, compare the public API, the setup layout and the symbols each
object defines and needs, and mbelib's real 256- and 512-point transforms on arm64
with either copy (bit-identical between `fd97fd6` and `e8596da`).

For fresh offline builds, extract the pinned archive and configure with
`-DFETCHCONTENT_SOURCE_DIR_DSD_PFFFT=/absolute/path/to/pffft-neo` and
`-DFETCHCONTENT_FULLY_DISCONNECTED=ON`, together with the
[TETRA_crypto override](#pinned-tetra_crypto-source). The override accepts a
checkout or source archive without Git metadata; its provenance is the
packager's responsibility.
Cached build trees can reconfigure with disconnected mode alone. Turn that mode
off before updating a downloaded pin. pffft-neo selects SSE or NEON only when the
compiler target supports it (it has no AltiVec or WebAssembly backend), and other
targets use scalar-one code; `-DDSD_PFFFT_ENABLE_SIMD=OFF` selects scalar-one code
everywhere.
Debug builds disable explicit FMA and floating-point contraction in the FFT.

To update, run `python3 tools/update_pffft.py FULL_COMMIT_SHA`. Review the pffft-neo
changes, both updated pins and any change to `LICENSES/LicenseRef-PFFFT.txt` (the
helper rewrites it and its `legal/components.json` hash; it refuses a revision
whose compiled files include a file `cmake/Pffft.cmake` does not list, and
`TOOLS_PFFFT_METADATA` checks the configured source the same way), then run FFT/spectrum and
I/Q replay tests, sanitizers, acquisition checks, and quality preflight. Roll back by
restoring those files and reconfiguring. No patches are applied to downloaded sources.
`tests/tools/test_pffft_acquisition.py` exercises network, cached/offline, invalid
source-layout, missing-path and checksum-error cases, including source archives.

The only project header that includes PFFFT is `src/io/radio/rtl_fft_cache.h`.
`IO_PFFFT_V3` (`tests/io/test_io_pffft_v3.c`) also reads pffft-neo's internal test
API, to check that the 4-lane FMA transforms are built and correct; the x86-64-v3
CI jobs set `DSD_TEST_REQUIRE_PFFFT_V3=1`, so it cannot skip them there.
Analyzers exclude the resolved dependency location, including a source override.
For cppcheck without a configured DSD build, set `DSD_PFFFT_SOURCE_DIR` to the
pinned pffft-neo checkout; the CI cppcheck job acquires it with the pinned-Git helper.
OSV scans the pinned commit explicitly; release SBOMs record its repository,
revision and checksum before upload and attestation. While mbelib-neo embeds another
revision (`MBELIB_PFFFT_SHA`), OSV scans both, and desktop SBOMs record mbelib's copy as
a second pffft-neo package (`tools/pffft_metadata.py`); Android SBOMs record dsd-neo's
revision only (`--platform android`), the one its programs link. Installed, Qt, Android and
portable packages carry `pffft-neo-README.md` (pffft-neo's copyright notice and
GPL-2.0-or-later grant), `pffft-neo-LICENSE.txt` (its GPL text) and `pffft-LICENSE.txt`
(the inherited PFFFT and FFTPACK license), copied from the pinned source's `README.md`,
`LICENSE` and `third_party/pffft/` into the build tree's `pffft-licenses/` directory.
The component inventory declares pffft-neo as `GPL-2.0-or-later AND LicenseRef-PFFFT`,
so its record of every retained upstream notice is tracked as
`LICENSES/LicenseRef-PFFFT.txt` (installed with the other license texts and carried in
SBOMs). Configure fails when it differs from the pinned source's
`third_party/pffft/LicenseRef-PFFFT.txt`; `tools/update_pffft.py` rewrites it and its
hash in `legal/components.json` together with the pins.
The configure check also requires every source file the build compiles from, so an
incomplete offline source fails before the build.

### AUR and mbelib packaging

Run `python3 tools/update_aur_pffft.py /path/to/PKGBUILD`, then regenerate
`.SRCINFO` with `makepkg --printsrcinfo`. The helper adds the archive and checksum
to makepkg's source acquisition, supplies an offline CMake override, and rejects
stale pins for migrated sources. It also accepts older releases that still carry
their FFT, and moves a recipe written for the PFFFT fork to pffft-neo's archive.
Both AUR CI jobs use it; recipe-only updates increment `pkgrel`.
Neither DSD nor mbelib needs a separate PFFFT dependency package.

The mbelib vcpkg overlay pins release 2.6.16, which embeds pffft-neo. It acquires
mbelib's FFT through vcpkg's verified download/cache mechanism and passes an
offline override. Its independent `MBELIB_PFFFT_*` pins are mirrored in
`vcpkg-ports/mbe-neo/pffft.cmake` by `tools/check_vcpkg_overlay_pins.sh --fix`.
When changing the mbelib revision, align these with that revision's PFFFT pin.
From 2.6.12, mbelib installs pffft-neo's notices under `share/doc/mbelib-neo/pffft-neo/`;
earlier 2.6 releases install the PFFFT fork's under `pffft/`. `cmake/MbelibNotices.cmake`
still reads both layouts, by the component the installed `legal/components.json` names
(`pffft-neo` or `pffft`), but a build only configures against 2.6.16 or newer, which
installs `pffft-neo/`. Release packages build the pinned mbelib, and their notice maps
name its `pffft-neo/` files.

DSD now requires mbelib-neo 2.6.16+: 2.6 for its implementation-provenance remediation
and installed component records, 2.6.16 for the soft-decision verdict
(`MBE_PROCESS_FLAG_SOFT_REJECTED`) that live decoding and saved frames carry. Keep the library's `share/doc/mbelib-neo/`
directory when installing it. CMake locates that directory relative to the
selected `mbe-neo` config; for a relocated documentation layout, set
`-DDSD_MBELIB_NOTICE_DIR=/absolute/path/to/share/doc/mbelib-neo` from the same
installation. Packaging fails if required dependency notices are absent.
The overlay deliberately uses a null aggregate license and supplies the
complete copyright file, as supported by vcpkg; mbelib's unresolved ETSI terms
must not be represented as an unqualified GPL grant. See `legal/status.md`.

## Pinned TETRA_crypto source

`cmake/TetraCrypto.cmake` acquires the fixed `MidnightBlueLabs/TETRA_crypto`
commit archive the same way, with TLS and SHA-256 verification, from the
`TETRA_CRYPTO_SHA` and `TETRA_CRYPTO_ARCHIVE_SHA256` pins. Upstream ships only a
Makefile, so nothing is configured from the archive: `tea1.c`, `tea2.c` and
`tea3.c` are compiled into the internal `dsd-neo_tetra_crypto` target, and
`common.c`, HURDLE, TAA1 and the upstream test programs are not built. The
frame-number packing of EN 300 392-7 clause 6.3.2.1 lives in
`src/crypto/tetra_tea.c` instead of upstream's assert-based `build_iv()`. The
upstream files are held to the release hardening flags but not to the project
warning set. The first configure needs HTTPS access to codeload.github.com; no
runtime package is added.

For fresh offline builds, extract the pinned archive and configure with
`-DFETCHCONTENT_SOURCE_DIR_DSD_TETRA_CRYPTO=/absolute/path/to/TETRA_crypto` and
`-DFETCHCONTENT_FULLY_DISCONNECTED=ON`. Disconnected mode covers every fetched
source, so pass the PFFFT override as well. As with PFFFT, the override accepts a
checkout or a source archive without Git metadata, and its provenance is the
packager's responsibility.

To update, run `python3 tools/update_tetra_crypto.py FULL_COMMIT_SHA`. Review the
upstream changes and both updated pins, then run the TETRA tests
(`ctest -L tetra`), acquisition checks and quality preflight. Roll back by
restoring both pin lines and reconfiguring. No patches are applied to downloaded
sources.
`tests/tools/test_tetra_crypto_acquisition.py` exercises network,
cached/offline, invalid source-layout, missing-path and checksum-error cases.

The only project file that includes TETRA_crypto headers is
`src/crypto/tetra_tea.c`. Analyzers exclude the resolved dependency location,
including a source override; for cppcheck without a configured DSD build, set
`DSD_TETRA_CRYPTO_SOURCE_DIR` as well as `DSD_PFFFT_SOURCE_DIR`. OSV scans the
pinned commit, and release SBOMs record its repository, revision and checksum.
Installed, Qt, Android and portable packages carry the upstream Apache-2.0 text
as `tetra_crypto-LICENSE.txt`, copied to the build tree's
`tetra_crypto-licenses/` directory.

For AUR, run `python3 tools/update_aur_tetra_crypto.py /path/to/PKGBUILD` next to
the PFFFT helper and regenerate `.SRCINFO`. It adds the archive and checksum to
makepkg's sources, supplies the offline override, and rejects a stale pin; both
AUR CI jobs run it.

`python3 tools/update_aur_window.py /path/to/PKGBUILD` gives a recipe the desktop
window: `qt6-base` and `qt6-declarative`, 6.10 or newer, in `depends`, and
`-DDSD_ENABLE_QT_UI=ON`. Both AUR CI jobs run it too.
