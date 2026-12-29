# Supply-Chain Guardrails

DSD-neo keeps release and CI dependencies explicit so analyzer results and binary artifacts are reproducible.

## GitHub Actions

- Workflow security is checked with `tools/workflow_lint.sh`, Semgrep workflow rules, CodeQL Actions analysis, Gitleaks, OpenSSF Scorecard, and `tools/zizmor.sh`.
- The current zizmor policy in `.github/zizmor.yml` requires every external `uses:` action to be pinned to a full commit SHA.
- For new or refreshed third-party actions in release, packaging, signing, attestation, or upload workflows, resolve the upstream tag to the immutable commit and pin that SHA.
- Public GitHub source checkouts in CI must go through `tools/fetch-pinned-git.sh` with SHAs from `tools/ci-dependency-pins.env`; `tools/check_workflow_git_pins.sh` blocks floating `git clone` and `git ls-remote` usage in workflows, CI helper scripts and packaging scripts.
- Release and packaging workflows must not execute mutable downloaded helper binaries. AppImage helper tools are built from pinned source SHAs, AppImage and CI fallback container images are pinned by digest, and installer downloads must be SHA256-verified before execution. `tools/check_workflow_download_pins.sh` enforces these rules for workflows, CI helper scripts and the packaging scripts under `packaging/`.
- Workflow changes that add secrets, write permissions, artifact publication, release upload, or external actions need human review.

### Release SBOM filenames

Generate and enrich each SBOM at `<package filename>.spdx.json`, then upload and
attest that same file. An Actions artifact's label is separate from the filename
inside it: `actions/upload-artifact` preserves the package extension in the SBOM
basename. Publishers use that basename directly and require both files to exist.

Before tagging, run `python3 tests/tools/test_release_sbom_filenames.py` (also
registered as `TOOLS_RELEASE_SBOM_FILENAMES` in CTest). It replays the publisher
steps for nightly and fixture release names, checks the artifact/SBOM pairing,
and exercises tagged-release upload commands with a fake GitHub CLI. It creates
no Git tags and performs no uploads. Signature/OIDC attestation still runs in
the actual trusted tag workflows.

### Release SBOM file records

After the enrichment tools, each SBOM step runs
`tools/sbom_file_records.py --spdx <package>.spdx.json --asset <package>`.
It renames each file record to its path inside the package (or the package's
own file name) and sets its checksums to the SHA1 and SHA256 of the shipped
bytes, replacing the all-zero SHA1 the scanner writes when it has no digest.
A record it cannot tie to exactly one shipped file, a record whose real digest
disagrees with the shipped bytes, or any other checksum algorithm fails the
step and leaves the SBOM unmodified, so the packaging job fails before it
uploads or attests the SBOM. The Android App Bundle's SBOM steps keep going on
failure, like its other steps, and the AAB status job fails instead.
`python3 tests/tools/test_sbom_file_records.py` (also registered as
`TOOLS_SBOM_FILE_RECORDS` in CTest) covers the tool and checks that every
`anchore/sbom-action` step in the workflows is followed by it, on that step's
output file and package, before the SBOM is uploaded or attested.

## Pinned CI Source Checkouts

`tools/ci-dependency-pins.env` is the checked-in source of truth for CI-only GitHub source dependencies such as OpenSSL, `mbelib-neo`, `codec2`, `rtl-sdr`, SoapySDR, `include-what-you-use`, AppImage helper projects, CI container digests, vcpkg overlay archive SHA512 values, and installer SHA256 values.

To refresh one of these pins:

```bash
repo=https://github.com/arancormonk/mbelib-neo
git ls-remote "$repo" HEAD
```

Update the matching SHA in `tools/ci-dependency-pins.env`, then run `tools/check_workflow_git_pins.sh`, `tools/check_workflow_download_pins.sh`, `tools/check_vcpkg_overlay_pins.sh`, and the affected CI/local build path. For `mbelib-neo`, `codec2` and `rtlsdr`, keep the matching `*_TARBALL_SHA512` values in the same file aligned with the GitHub archive used by the vcpkg overlay port.

For AppImage helper projects, refresh the source SHA only after checking the upstream changes. Do not switch back to `releases/download/continuous` helper AppImages. linuxdeploy's list of libraries to leave to the host is pinned separately, as `APPIMAGE_EXCLUDELIST_SHA` (a commit of `AppImageCommunity/pkg2appimage`) and `APPIMAGE_EXCLUDELIST_SHA256` (the digest of its `excludelist` file): move both together, and read the list's changes first, since they change which libraries the AppImage bundles. Nothing checks the finished AppImage for the pinned list and runtime, and both tools download their own when the pinned file does not reach them. After moving a linuxdeploy or appimagetool pin, make sure the job log shows no `Downloading runtime file`, and that `src/core/generate-excludelist.sh` is still what writes `excludelist.h`.

The runtime every AppImage starts with is the one file still taken from a `continuous` release, `AppImage/type2-runtime`, because its last dated release lacks later fixes. The job checks it against `APPIMAGE_RUNTIME_X86_64_SHA256` and `APPIMAGE_RUNTIME_AARCH64_SHA256` and hands it to appimagetool with `--runtime-file`. When upstream publishes a new build, the AppImage job fails and prints the new digest. Read the commits since the one named in the pins file, then move both digests, which this lists, and review what the new build holds: the `appimage-runtime` record in `legal/components.json`, `packaging/appimage/AppImage-runtime-NOTICES.txt` and `packaging/appimage/runtime-sources.json` name its parts and their versions.

```bash
gh api repos/AppImage/type2-runtime/releases/tags/continuous --jq '.target_commitish, (.assets[] | "\(.name) \(.digest)")'
```

Qt for the desktop systems comes from Qt's own archives, each checked against its `QT_<system>_*_SHA256` pin by `tools/ci_fetch_qt.sh`. A new version changes `ANDROID_QT_VERSION`, each `QT_<system>_BUILD` and every one of those pins; take the digests from the `.sha256` file beside each archive on download.qt.io, not from a mirror. `packaging/qt/` holds the notices of that version.

The AppImage also takes libraries from Ubuntu's archive, in the versions it has on the day of the build. `packaging/appimage/ubuntu-packages.json` lists each source package they come from, with its terms and the SHA-256 of the copyright file that was read for each Ubuntu release. A library or a copyright file that is not in it stops the build, which prints what is new: read the package's copyright file, then update the entry, the lists of the two `appimage-ubuntu-*` records in `legal/components.json` and, for new terms, those records' text.

If a container base image or CMake installer changes, update the digest or SHA256 in `tools/ci-dependency-pins.env` in the same change as the workflow update.

## AUR SSH Host Keys

The AUR update workflow currently discovers `aur.archlinux.org`'s SSH host key at runtime with `ssh-keyscan`, then uses `StrictHostKeyChecking=yes` against that discovered key. This prevents silent host-key changes after setup within the same job, but it is still trust-on-first-use for each run and remains vulnerable if the runner's network path is intercepted during key discovery.

The robust control is to store an out-of-band verified AUR ED25519 host key in this repository or in a GitHub Actions secret, write that exact key to `known_hosts`, and fail the job if the live host key differs. Refresh that pin only after verifying the new key through Arch/AUR-controlled channels outside the CI network path. Until that pin exists, treat AUR SSH host-key discovery as an accepted residual risk for the AUR publish jobs.

## vcpkg Overlay Ports

Overlay ports under `vcpkg-ports/` must use immutable `REF` plus `SHA512`, not `HEAD_REF`, for normal CI and release builds. For ports mirrored in `tools/ci-dependency-pins.env`, that pin file is the source of truth; the portfile literals are kept only so vcpkg ABI and binary-cache keys include the pinned source revision.

To refresh a pinned GitHub source:

```bash
repo=arancormonk/mbelib-neo
sha=$(git ls-remote "https://github.com/${repo}" refs/heads/main | cut -f1)
echo "$sha"
tarball_sha512=$(curl -fsSL "https://github.com/${repo}/archive/${sha}.tar.gz" | sha512sum | awk '{print $1}')
echo "$tarball_sha512"
```

Update the matching commit SHA and `*_TARBALL_SHA512` in `tools/ci-dependency-pins.env`, then mirror those values into the affected portfile with:

```bash
tools/check_vcpkg_overlay_pins.sh --fix
tools/check_vcpkg_overlay_pins.sh
```

Run the affected vcpkg build or packaging workflow. Use the same process for `arancormonk/codec2`.

`tools/check_vcpkg_overlay_pins.sh` covers every overlay with a GitHub source: `mbe-neo` (and its pffft-neo),
`codec2`, `rtlsdr`, `airspy`, `portaudio`, and the SoapySDR load path the Windows ZIP ships:

| Overlay | Upstream | Pins | Pinned to |
| --- | --- | --- | --- |
| `portaudio` | `PortAudio/portaudio` | `PORTAUDIO_SHA`, `PORTAUDIO_TARBALL_SHA512` | the `v19.7.0` tag, the release vcpkg's port builds at port-version 8 |
| `soapysdr` | `pothosware/SoapySDR` | `SOAPY_SDR_SHA`, `SOAPY_SDR_TARBALL_SHA512` | the `soapy-sdr-0.8.1` tag (the AppImage builds the same commit) |
| `soapy-airspy` | `pothosware/SoapyAirspy` | `SOAPY_AIRSPY_SHA`, `SOAPY_AIRSPY_TARBALL_SHA512` | the `soapy-airspy-0.2.1` tag |
| `soapy-hackrf` | `pothosware/SoapyHackRF` | `SOAPY_HACKRF_SHA`, `SOAPY_HACKRF_TARBALL_SHA512` | the `soapy-hackrf-0.3.6` tag |
| `hackrf` | `greatscottgadgets/hackrf` | `HACKRF_SHA`, `HACKRF_TARBALL_SHA512` | the `v2026.01.3` release |

The `ncurses` overlay, which the macOS DMG builds, has no GitHub source: it is vcpkg's builtin port at the manifest
baseline, with the same release archive and SHA512 (`ncurses-6.5.tar.gz` from invisible-island.net), changed to install
the terminal database in the layout macOS reads. `NCURSES_VERSION` and `NCURSES_TARBALL_SHA512` pin that archive: the
overlay's `vcpkg.json` version names it (`ncurses-${VERSION}.tar.gz`) and its portfile's SHA512 must match, which
`tools/check_vcpkg_overlay_pins.sh` checks (`--fix` rewrites both from the pins). When the baseline moves, diff the
builtin port against the overlay, carry its changes over (including a new archive: update both pins), and recheck the
notices the DMG ships for ncurses and its database.

For a tag, pin the commit it points to (`git ls-remote https://github.com/<repo> 'refs/tags/<tag>^{}'`, or the plain
tag ref for a lightweight tag) and hash that commit's archive with the recipe above. The `hackrf` overlay builds the
library with its own `CMakeLists.txt` instead of upstream's; when `HACKRF_SHA` moves, update the `LIBRARY_VERSION`
and `LIBRARY_RELEASE` values in `vcpkg-ports/hackrf/CMakeLists.txt` as well, and recheck the library's source list and
the notices in each overlay's `copyright`, which the Windows ZIP ships. When `CODEC2_SHA` or `PORTAUDIO_SHA` moves,
or the vcpkg baseline moves a library the ZIP or the APK carries, recheck the notices `legal/components.json` names
for it against the new sources (`LICENSES/codec2-NOTICES.txt`, `LICENSES/*-NOTICES.txt`,
`packaging/windows/*-NOTICES.txt` and the like), for every platform the record lists.

### Patched USB libraries

The `airspy` and `rtlsdr` overlays also apply dsd-neo's USB transfer patches from
`android/third_party/patches/`, the files the Android app's vendored copies carry. `tools/usb_dependency_patches.sh`
names each library's series (`series`), hashes it (`digest`) and applies it to a pinned checkout (`apply`, `fetch`).
vcpkg keys its binary cache on a port's own files only, so each portfile records the series and its SHA-256: a patch
change then means a new cache key. The portfile's own digest check fails a build only when the cache misses, since a
hit reuses the old package; `tools/check_vcpkg_overlay_pins.sh`, in the guardrails workflow and pre-push, is what
catches a stale digest. After changing a patch, run `tools/check_vcpkg_overlay_pins.sh --fix` to record the new digest.
The check also fails when a portfile stops listing the series or stops passing it to `vcpkg_from_github(... PATCHES)`.

The AppImage and macOS release jobs apply the same series between fetch and configure (the macOS job builds both
against vcpkg's libusb and for the triplet's deployment target), record each digest in their dependency manifest and
cache key, and check the libraries they bundle with `tools/check_patched_usb_libs.sh` (a
libairspy that never imports `usleep()` or lacks the drain's "airspy: receiver wedged", or a librtlsdr without the
reader's "no transfer left" message, the drain's "rtlsdr: receiver wedged" or the close's "tuner power-down
incomplete", was built without the patches). The Windows ZIP job checks its `rtlsdr.dll` for the same three
librtlsdr messages and its `airspy.dll` for "airspy: receiver wedged" (libairspy's `0002`); only the `usleep()`
probe of libairspy's `0001` has no Windows equivalent. The libairspy probe holds only while upstream `airspy.c`
itself never calls `usleep()`: recheck that when
`AIRSPY_SHA` moves (`TOOLS_AIRSPY_PACKAGING` builds the pinned upstream source and expects the probe to reject it).
All three release packages ship librtlsdr's GPL text, `packaging/librtlsdr-PATCHES.txt`, which names the patches, and
`LICENSES/librtlsdr-NOTICES.txt`, the holder lines of the compiled sources; update the two notes when the series or
`RTL_SDR_SHA` changes. The patch files are checked out with LF line endings
everywhere (`.gitattributes`), so the digests agree on Windows.

## Vulnerability Scanning

- `tools/osv_scan.sh` runs OSV-Scanner source scanning for lockfiles, manifests, and vendored C/C++ dependency fingerprints.
- The Android app's Maven packages are scanned too: `tools/android_osv_packages.py` writes the release runtime classpath
  recorded in `legal/android-runtime-lock.json`, which android-ci holds the build to, and the Android Gradle Plugin
  named in `android/package/build.gradle`, as scanner input. A library `build.gradle` asks for at a version the lock does
  not have stops the scan. What the Gradle plugin itself depends on is not scanned.
- A scan that finds no packages fails: the pinned and Android inputs always name some.
- PR CI runs OSV only when dependency inputs change; scheduled guardrails run a full repository scan.
- If OSV reports a vulnerability that is not exploitable in DSD-neo, add the narrowest possible `osv-scanner.toml` ignore with a reason and expiry date.

## Embedded source acquisition

`PFFFT_SHA` and `PFFFT_ARCHIVE_SHA256` also govern a compiled dependency, not
only CI. Change them together with `tools/update_pffft.py`; see
`docs/dependencies.md` for offline and AUR packaging. The mbelib vcpkg overlay
uses independent `MBELIB_PFFFT_SHA` and `MBELIB_PFFFT_TARBALL_SHA512` pins for
mbelib's embedded copy. Keep those aligned when updating the mbelib source pin.

`TETRA_CRYPTO_SHA` and `TETRA_CRYPTO_ARCHIVE_SHA256` govern the compiled TEA
keystream generators the same way. Change them together with
`tools/update_tetra_crypto.py`; see `docs/dependencies.md`.
