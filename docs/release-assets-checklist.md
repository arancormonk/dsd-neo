# Release Asset License Checklist

Required license/notice files in every shipped asset:

- `LICENSE`
- `COPYRIGHT`
- `THIRD_PARTY.md`
- `legal/` (component inventory, current findings, review history and source-delivery status)
- `licenses/ISC.txt`, `licenses/Unlicense.txt`, `licenses/gqrx-scanner-MIT.txt`,
  `licenses/BSL-1.0.txt` and `licenses/SoapySDR-COPYRIGHT.txt` (SoapySDR), `licenses/LicenseRef-Simon-Rockliff.txt` and
  `licenses/LicenseRef-BCH3-Noncommercial.txt`
- `licenses/mbelib-neo/` (the complete notice directory from the selected mbelib
  installation, including ISC/pffft-neo/ETSI texts and `legal/status.md`/`patents.md`)
- `licenses/pffft-neo-README.md`, `licenses/pffft-neo-LICENSE.txt` and `licenses/pffft-LICENSE.txt` (from the configured build tree's `pffft-licenses/`: pffft-neo's copyright notice and grant, its GPL-2.0-or-later text and the inherited PFFFT/FFTPACK license), and `licenses/LicenseRef-PFFFT.txt` (pffft-neo's retained-notice record, from `LICENSES/`)
- `licenses/tetra_crypto-LICENSE.txt` (the Apache-2.0 text of the pinned TETRA_crypto revision, from the configured build tree's `tetra_crypto-licenses/`)

Assets that bundle the Qt Quick frontend (built with `DSD_ENABLE_QT_UI=ON`: the APK, the Windows ZIP, the DMG and the AppImages)
additionally require `licenses/ibm-plex-OFL-1.1.txt` (from
`src/ui/qt/fonts/IBMPlex-LICENSE.txt`): the fonts are compiled into the frontend's
resource bundle, so they travel with the binary rather than as a separate file. Such an asset also carries Qt:
`licenses/LGPL-3.0-only.txt`, `licenses/Qt-NOTICES.txt` (`packaging/qt/`, one file for every system) and the texts it
points to, `licenses/Qt-SOURCE.txt` (`tools/qt_source_directions.py`, also published beside the asset as
`<asset name>.qt-source.txt`), on Linux `licenses/ICU-73.2-LICENSE.txt`, and a `notice-index.txt` that names every file
of the folder. For a desktop asset, `tools/check_window_package.py` checks its copy of Qt against the kit, and
`tools/check_release_notices.py --binary-tree` that a record names each of its programs and libraries.

## TODOs per uploaded asset

### Linux (AppImage)

- [ ] Download `dsd-neo-linux-x86_64-portable-*.AppImage`.
  - [ ] Extract with `./dsd-neo-linux-x86_64-portable-*.AppImage --appimage-extract`.
  - [ ] Confirm `squashfs-root/usr/share/doc/dsd-neo/` contains all required files, plus
        `licenses/codec2-LGPL-2.1.txt`, `licenses/codec2-NOTICES.txt` and `licenses/LicenseRef-codec2-varicode.txt` for
        the codec2 library the AppImage bundles, and `licenses/librtlsdr-GPL-2.0-or-later.txt`,
        `licenses/librtlsdr-PATCHES.txt` and `licenses/librtlsdr-NOTICES.txt` for its librtlsdr, and
        `licenses/OpenSSL-3.5-NOTICES.txt`, `licenses/Apache-2.0.txt`, `licenses/OpenSSL-AUTHORS.md` and
        `licenses/LicenseRef-OpenSSL-KISA-SEED.txt` for its OpenSSL 3.5 libcrypto and libssl; for the window,
        `licenses/ibm-plex-OFL-1.1.txt`, Qt's files as listed above and `licenses/ICU-73.2-LICENSE.txt`; and
        for the libraries from Ubuntu `licenses/Ubuntu-libraries.txt`, `licenses/LicenseRef-liblzma-Public-Domain.txt`
        and one file for each source package in `licenses/ubuntu/`; and `licenses/AppImage-runtime-NOTICES.txt`. `python3 tools/legal_inventory.py
        --release-notices linux` lists what the records name. The build stages them from those maps and unpacks the
        finished AppImage to check them, the copy of Qt and that a record names every program and library in it
        (`packaging/appimage/check_package.sh`), then starts it on clean systems
        (`packaging/appimage/try_appimage.sh`).
  - [ ] On a desktop, double-click it: the window opens, a file dialog is the desktop's own, and its Licenses screen
        lists the files. `./dsd-neo-linux-x86_64-portable-*.AppImage --interactive-setup` asks its questions in the terminal.
  - [ ] Save a system in the window. `./dsd-neo-linux-x86_64-portable-*.AppImage --list-systems` prints it.
- [ ] Download `dsd-neo-linux-x86_64-portable-*.AppImage.qt-source.txt`, published beside the AppImage. It names the
      source archives of Qt, ICU, the Public Suffix List and the AppImage runtime's parts, and the Launchpad addresses of the source packages of the
      libraries from Ubuntu; the job has asked each address (`tools/qt_source_directions.py links`).
- [ ] Download `dsd-neo-linux-aarch64-portable-*.AppImage`.
  - [ ] Extract with `--appimage-extract` on aarch64 or in a container.
  - [ ] Confirm `squashfs-root/usr/share/doc/dsd-neo/` contains the same files.
- [ ] Download `dsd-neo-linux-aarch64-portable-*.AppImage.qt-source.txt` and check it the same way.

### macOS (DMG)

- [ ] Download `dsd-neo-macos-arm64-portable-*.dmg`.
  - [ ] Mount the DMG.
  - [ ] Confirm `dsd-neo-macos/share/doc/dsd-neo/` contains all required files, plus every notice the records in
        `legal/components.json` name under `macos_release` (`python3 tools/legal_inventory.py --release-notices
        macos` lists them): among them the codec2 and librtlsdr notices, `licenses/<port>-copyright.txt` for each
        library vcpkg builds, `licenses/libusb-macos-NOTICES.txt`, `licenses/portaudio-macos-NOTICES.txt`,
        `licenses/curl-macos-NOTICES.txt`, `licenses/X11-distribute-modifications-variant.txt` and
        `licenses/LicenseRef-ncurses-terminfo.txt`. The DMG job stages them from those maps
        (`cmake/stage_release_notices.cmake`) and refuses a mounted DMG without one, or with one
        that differs from its source (`tools/check_release_notices.py`).
  - [ ] Confirm `DSD-neo.app/Contents/Resources/doc/dsd-neo/` holds the same files, among them `notice-index.txt`,
        `licenses/ibm-plex-OFL-1.1.txt`, `licenses/LGPL-3.0-only.txt`, `licenses/Qt-NOTICES.txt` and
        `licenses/Qt-SOURCE.txt`: the app can be moved without the folder.
  - [ ] Confirm every dylib in `dsd-neo-macos/lib/` comes from vcpkg or is the patched librtlsdr or libairspy (no
        PulseAudio, libintl or other Homebrew library), and that `share/terminfo/` holds the bundled database. The DMG
        job refuses a file in `bin/`, `lib/` or `DSD-neo.app` that no record's `macos_release` `binaries` list names.
  - [ ] On a Mac, if one is at hand: open a downloaded `DSD-neo.app` the way `README-macos.txt` describes (Open Anyway),
        from the copied folder and again from Applications. CI starts it without a browser's quarantine mark.
- [ ] Download `dsd-neo-macos-arm64-portable-*.dmg.qt-source.txt`, published beside the DMG. It names the same Qt
      version and archives as the APK's, for this DMG.

### Windows (ZIP)

- [ ] Download `dsd-neo-msvc-x86_64-native-*.zip`.
  - [ ] Unzip and confirm `share/doc/dsd-neo/` contains all required files, plus the notices of the SoapySDR load
        path: `licenses/SoapyAirspy-MIT.txt`, `licenses/SoapyHackRF-MIT.txt`, `licenses/libhackrf-BSD-3-Clause.txt`,
        `licenses/libusb-LGPL-2.1-or-later.txt`, `licenses/libusb-COPYRIGHT.txt`, `licenses/PThreads4W-Apache-2.0.txt`,
        `licenses/PThreads4W-NOTICE.txt` and `licenses/PThreads4W-CONTRIBUTORS.txt` (the release job refuses a staged
        tree or an unpacked ZIP without any of them).
  - [ ] Confirm `README-windows.txt` is there and names `bin\dsd-neo-gui.exe` as the program to double-click, and that
        `bin/` holds that window with Qt's DLLs, `bin/plugins/platforms/qwindows.dll` and Qt's QML modules in
        `bin/qml/`. The release job opens the window from the unpacked ZIP.
  - [ ] Confirm `share/doc/dsd-neo/licenses/` holds the notices of the window's Qt and fonts: `LGPL-3.0-only.txt`,
        `Qt-NOTICES.txt`, `Qt-SOURCE.txt`, `Apache-2.0.txt`, `MPL-2.0.txt`, `Unicode-3.0.txt`,
        `LicenseRef-SHA1-Public-Domain.txt`, `LicenseRef-ICC-License.txt`, `LicenseRef-Lcs-Telegraphics.txt` and
        `ibm-plex-OFL-1.1.txt`, and that `share/doc/dsd-neo/notice-index.txt` is there.
  - [ ] Confirm every file in `bin/` and `lib/` (except `bin/dlls-manifest.txt`) is one a record in
        `legal/components.json` lists under `windows_release` (the `.qml`, `.qmltypes`, `.png` and `qmldir` files of
        Qt's QML modules by their folder, `bin/qml`, everything else by its name), and that `share/doc/dsd-neo/` holds every notice
        those records name (for the libraries vcpkg builds, `licenses/<port>-copyright.txt`, the copyright file the
        port installs, and the notices of their sources listed below); `tools/windows/verify_release_tree.ps1` refuses
        a file without a record or a missing notice.
  - [ ] Confirm `share/doc/dsd-neo/notices.sha256` is there. `tools/windows/verify_release_tree.ps1` refuses a notice
        whose text is not the one it should be: for a notice from the repository, the text its record reviewed
        (`notice_sha256` in `legal/components.json`, line endings ignored); for one staging took from the build tree,
        a vcpkg port or the legal component, the text staging recorded in `notices.sha256`.
  - [ ] Confirm `share/doc/dsd-neo/licenses/` holds the notices of the sources the vcpkg-built libraries are compiled
        from that their ports' copyright files lack: `codec2-LGPL-2.1.txt`, `codec2-NOTICES.txt`,
        `LicenseRef-codec2-varicode.txt`, `librtlsdr-NOTICES.txt`,
        `portaudio-NOTICES.txt`, `LicenseRef-PDCurses-Public-Domain.txt`, `OpenSSL-AUTHORS.md`, `OpenSSL-NOTICES.txt`,
        `LicenseRef-OpenSSL-KISA-SEED.txt`, `curl-NOTICES.txt`, `expat-NOTICES.txt`,
        `libsndfile-GSM610-COPYRIGHT.txt`, `libsndfile-ALAC-Apache-2.0.txt`, `LicenseRef-Sun-G72x.txt`,
        `libsndfile-NOTICES.txt`, `libvorbis-lpc-NOTICE.txt`, `opus-NOTICES.txt`, `mp3lame-LGPL-2.1.txt`,
        `mp3lame-README.txt`, `mp3lame-LICENSE.txt`, `mp3lame-NOTICES.txt`, `mpg123-AUTHORS.txt` and
        `mpg123-NOTICES.txt`. When a vcpkg baseline or overlay pin moves, review these against the new sources
        (`legal/components.json` names where each comes from).
  - [ ] Confirm `lib/SoapySDR/modules0.8/` holds exactly `airspySupport.dll` and `HackRFSupport.dll`, and that `bin/`
        holds `hackrf.dll` and `SoapySDRUtil.exe` beside `SoapySDR.dll`, `airspy.dll`, `libusb-1.0.dll` and
        `pthreadVC3.dll`.
  - [ ] Confirm the only Visual C++ runtime DLLs in `bin/` (`vcruntime140*.dll`, `msvcp140*.dll` and the like) are
        ones the `msvc-runtime` record in `legal/components.json` lists, and that none is a debug build (`*d.dll`,
        `ucrtbased.dll`), and that no other folder of the ZIP holds one; `tools/windows/verify_release_tree.ps1` refuses
        any other.
  - [ ] When `bin/` holds any of those runtime DLLs, confirm `share/doc/dsd-neo/` holds
        `licenses/LicenseRef-Microsoft-Visual-CPP-Runtime.txt`, the end-user notice of Microsoft's terms for them, and
        `legal/msvc-runtime.md` (the release job refuses a tree without either). Before tagging, check that the Distributable Code section and the REDIST list it
        quotes are unchanged at <https://aka.ms/VisualStudioLicenses>.
  - [ ] On a Windows machine, if one is at hand, `bin\SoapySDRUtil.exe --info` from a fresh unzip lists the two
        modules and `Available factories... airspy, hackrf` (`tools/windows/verify_release_tree.ps1` checks this in
        CI), a double-click on `bin\dsd-neo-gui.exe` opens the window with no console, and one on `bin\dsd-neo.exe`
        opens it after a console shows for a moment.
- [ ] Download `dsd-neo-msvc-x86_64-native-*.zip.qt-source.txt`, published beside the ZIP: it names the Qt version
      `ANDROID_QT_VERSION` pins, Qt's source archives and the Public Suffix List's source, as `licenses/Qt-SOURCE.txt` in
      the ZIP does (the release job checks that each address answers).

### Android (APK)

- [ ] Download `dsd-neo-android-arm64-app-*.apk`.
  - [ ] `apksigner verify --print-certs` reports the project release key.
  - [ ] `unzip -l` shows all required files under `assets/doc/dsd-neo/`, plus
        `licenses/libusb-LGPL-2.1-or-later.txt`, `licenses/libusb-android-NOTICES.txt`,
        `licenses/librtlsdr-GPL-2.0-or-later.txt` and `licenses/librtlsdr-NOTICES.txt` for the vendored Android
        libraries, `licenses/codec2-LGPL-2.1.txt`,
        `licenses/codec2-NOTICES.txt` and
        `licenses/LicenseRef-codec2-varicode.txt` for the codec2 library it links, and
        `licenses/ibm-plex-OFL-1.1.txt` for the fonts compiled into the Qt
        resource bundle, and for the vcpkg libraries linked into the app the
        same notices the Windows ZIP carries for them: `licenses/<port>-copyright.txt`
        for `openssl`, `curl`, `zlib`, `expat`, `libsndfile`, `libflac`, `libogg`,
        `libvorbis`, `opus`, `mp3lame` and `mpg123`, and `OpenSSL-AUTHORS.md`,
        `OpenSSL-NOTICES.txt`, `LicenseRef-OpenSSL-KISA-SEED.txt`, `curl-NOTICES.txt`,
        `expat-NOTICES.txt`, `libsndfile-GSM610-COPYRIGHT.txt`,
        `libsndfile-ALAC-Apache-2.0.txt`, `LicenseRef-Sun-G72x.txt`,
        `libsndfile-NOTICES.txt`, `libvorbis-lpc-NOTICE.txt`, `opus-NOTICES.txt`,
        `mp3lame-LGPL-2.1.txt`, `mp3lame-README.txt`, `mp3lame-LICENSE.txt`,
        `mp3lame-NOTICES.txt`, `mpg123-AUTHORS.txt` and `mpg123-NOTICES.txt`; for
        Qt, the NDK C++ runtime and the AndroidX and Kotlin libraries,
        `LGPL-3.0-only.txt`, `Qt-NOTICES.txt`, `Apache-2.0.txt`, `MPL-2.0.txt`,
        `Unicode-3.0.txt`, `LicenseRef-SHA1-Public-Domain.txt`,
        `LicenseRef-ICC-License.txt`, `LLVM-exception.txt`,
        `NDK-runtime-NOTICES.txt`, `AndroidX-NOTICES.txt` and `Kotlin-NOTICES.txt`
        (each record's `android_release` map in `legal/components.json` names the
        notices the APK carries for it and where each comes from;
        `cmake/stage_android_package.cmake` stages them through
        `cmake/stage_release_notices.cmake`, and `android-ci` unpacks the finished
        APK's `assets/doc/dsd-neo/` and fails the build if
        `tools/check_release_notices.py --platform android` finds a notice missing,
        empty or different from its source, a general legal file different from
        the repository's or mbelib's selected notices, or a `notice-index.txt`
        that does not name every other file of the folder).
  - [ ] `aapt2 dump badging` reports `application-label:'DSD-neo'`, a non-empty
        `application-icon-*`, `versionName` equal to the tag without its `v`, and
        `versionCode` equal to `(major * 10000 + minor * 100 + patch) * 1000` —
        a tagged release is always a round thousand, since its commit distance is
        zero (`android-ci` asserts the shape, so this is a spot check that the
        published asset is the one CI built from the tag and not from `main`).
- [ ] Download `dsd-neo-android-arm64-app-*.apk.qt-source.txt`, published beside the APK, and check the
      release notes repeat it once. It names the Qt version `ANDROID_QT_VERSION` pins, links the qtbase,
      qtdeclarative and qtsvg source archives of that version on download.qt.io (open one link and its `.sha256`),
      and the Public Suffix List's source (`tools/qt_source_directions.py` writes it from the build's Qt kit;
      `legal/source-delivery.md`).

### Android (AAB — workflow artifact, not a release asset)

- [ ] Download the `dsd-neo-android-arm64-app-<tag>.aab` artifact from the tag's
      `android-ci` run within its 90-day retention window (re-running the
      workflow after expiry rebuilds against the current toolchain; it does not
      restore the same bytes).
  - [ ] `jarsigner -verify -verbose:summary` prints `jar verified.` with the
        project release (upload) key.
  - [ ] `gh attestation verify <file>.aab --repo arancormonk/dsd-neo` passes
        before the bundle goes to the Play Console.
  - [ ] The bundle came from a release tag, never from a nightly: a nightly
        built between the version bump and the tag carries a `versionCode`
        above the release's, and uploading it to any track would burn that code
        permanently (see `android/README.md`, Google Play section).

## CI-side sanity

- [ ] Resolve the applicable open findings in `legal/status.md` before asserting
      legal clearance or complete corresponding-source compliance. A passing
      notice checklist and signed SBOM establish neither.
- [ ] Review the actual bundled runtime closure for additional notices and
      source obligations; this common file list is not an exhaustive dependency audit.

- [ ] Release tags use `vX.Y.Z`, match `project(dsd-neo VERSION X.Y.Z ...)` in `CMakeLists.txt`, and verify with `git tag -v` against one of the trusted keys in `release-keys/` (`arancormonk-desktop-2026.pgp` or `arancormonk-laptop-2026.pgp`).
- [ ] For each workflow run, verify the staging steps did not emit “missing required license file” errors.
- [ ] Spot-check nightly and tag builds across all OSes after any packaging changes.
- [ ] Assets with the Qt Quick frontend (the APK, the Windows ZIP, the DMG, the AppImages): open the Map screen with tiles on and confirm the attribution
      "© OpenStreetMap contributors" shows at the bottom of the map, stays visible above an open detail sheet, and
      opens <https://www.openstreetmap.org/copyright> (the ODbL notice; `THIRD_PARTY.md`, "Online Map Data"). Tiles
      are fetched at run time and never bundled, so no license file ships for them; a release that changes the tile
      default, the User-Agent or the cache rules is checked against the OSMF Tile Usage Policy first.
