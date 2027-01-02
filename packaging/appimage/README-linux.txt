Portable Linux packaging via AppImage

One AppImage for each processor holds both programs of dsd-neo: the terminal program and the desktop window.

Use
- Download dsd-neo-linux-<arch>-portable-<version>.AppImage or dsd-neo-linux-<arch>-portable-nightly.AppImage, make it
  executable (chmod +x), and double-click it or start it in a terminal.
- Without options it opens the window. Where none can open (no display, or a system too old for it) dsd-neo starts in
  the terminal. With options it is the terminal program: ./dsd-neo-linux-*.AppImage -h
- --frontend gui asks for the window and says why when it cannot open. These stay in the terminal: --interactive-setup
  asks the first-run questions, --frontend terminal is the full-screen display, --frontend none decodes without one.
- Both programs use the same saved systems and scan lists: "--systems" lists them in the terminal and starts one. They
  are in ~/.config/dsd-neo, keys included: never attach its folders to a report.
- The terminal program needs glibc 2.31 (Ubuntu 20.04), the window 2.35 on x86_64 (Ubuntu 22.04) and 2.38 on aarch64
  (Ubuntu 24.04), and what every desktop has: OpenGL and EGL, fontconfig, FreeType, and libX11 with libX11-xcb, which
  some systems have in a package of its own.
- Both programs take these from the system too: libusb-1.0, libexpat, libgmp, libgpg-error, libcom_err, libxcb and zlib.
- An RTL-SDR dongle needs the usual USB permissions (udev rules). SoapySDR's device modules are the system's: AppRun adds
  their usual folders to SOAPY_SDR_PLUGIN_PATH, after the ones named there already.
- No FUSE on the system: APPIMAGE_EXTRACT_AND_RUN=1 ./dsd-neo-linux-*.AppImage
  The AppImage's own runtime then waits for DSD-neo as another process. Ctrl+C ends both; a kill of the runtime alone
  leaves DSD-neo running.

Layout
- usr/bin/dsd-neo, usr/lib    the terminal program and its libraries, built on Ubuntu 20.04.
- usr/bin/dsd-neo-gui         the script dsd-neo starts for the window (dsd-neo-gui.sh.in).
- usr/gui                     the window with its Qt and its other libraries, built on Ubuntu 22.04 (x86_64) or 24.04
                              (aarch64), the oldest that Qt's own builds run on. They are newer than the terminal
                              program's, which must not get them. Nothing outside usr/gui loads them, and by their
                              DT_RPATH they go before a Qt in the user's LD_LIBRARY_PATH.
- usr/share/doc/dsd-neo       the licences and notices, with the directions to Qt's source code (licenses/Qt-SOURCE.txt).

Build
- packaging/appimage/build_appimage.sh nightly build/dsd-neo.AppImage builds the one for this machine's processor, and needs
  only Docker. The release workflow (linux-appimage) and the one for pull requests (linux-appimage-pr) run the same.
- build_terminal.sh runs in the first container: the libraries from pinned source (build_dependencies.sh), dsd-neo, and
  what it loads, which linuxdeploy copies. build_window.sh runs in the second: dsd-neo-gui with the pinned Qt
  (tools/ci_fetch_qt.sh), the plugins and QML modules it needs (tools/appimage_qt_parts.py), what those load, the notices,
  and the AppImage. Both leave to the system what the AppImage project's exclude list names.
- check_package.sh then unpacks the AppImage and compares it with the Qt kit and the component records.
  try_appimage.sh starts it in clean containers, also by hand in those of other systems:
  try_appimage.sh <AppImage> <image too old for the window> <image with a newer glibc>...
- The libraries taken from Ubuntu are listed with their terms in ubuntu-packages.json. The build stops at one that is not
  there and at a copyright file that has changed (docs/supply-chain-guardrails.md).
