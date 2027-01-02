DSD-NEO Portable for macOS
==========================

Contents
- DSD-neo.app              : The desktop window
- bin/dsd-neo              : The decoder for the command line
- bin/dsd-neo-gui          : Lets bin/dsd-neo open the window in DSD-neo.app
- lib/*.dylib              : Bundled runtime library dependencies (when available)
- dsd-neo.sh               : Launcher that sets DYLD paths and runs dsd-neo
- dylibs-manifest.txt      : Bundled dylib inventory
- share/terminfo/          : Bundled ncurses terminal descriptions (also falls
                             back to macOS's /usr/share/terminfo)
- share/doc/dsd-neo/       : License and third-party notice files

Usage
1) Open the DMG (double‑click the .dmg file).
2) Drag the “dsd-neo-macos” folder to a location on your disk (e.g., ~/Applications/dsd-neo).
3) Eject the DMG.
4) For the window, double-click DSD-neo.app in the copied folder. You can also
   move the app alone to Applications: it needs nothing from the folder.
5) For the command line, run inside the copied folder from Terminal:
   ./dsd-neo.sh -h
   Without options, ./dsd-neo.sh opens the window while DSD-neo.app is in the
   folder; ./dsd-neo.sh --interactive-setup asks the first-run questions in the
   terminal instead.

Both programs use the same saved systems and scan lists: "./dsd-neo.sh --systems"
lists them in the terminal and starts one. They are in ~/.config/dsd-neo, keys
included: never attach its folders to a report.

The first start
Apple has not checked this software: it is signed without an Apple developer
certificate and not notarized, so macOS refuses to open what a browser
downloaded. To allow it:
1) Try to open DSD-neo.app once, and choose Done in the message.
2) Open System Settings > Privacy & Security, scroll down to Security and
   choose Open Anyway beside the app's name. Confirm with your password.
Or do it for the whole folder in Terminal, which the command line needs too:
   xattr -dr com.apple.quarantine dsd-neo-macos

Notes
- The launcher sets DYLD_FALLBACK_LIBRARY_PATH to use bundled libs and
  TERMINFO_DIRS to use bundled ncurses terminal descriptions.
- CI produces an arm64 portable DMG from the macos-arm64-release preset. It
  needs macOS 26 or later. Every bundled library is built with vcpkg except
  librtlsdr and libairspy, which vcpkg builds only for Windows: CI builds them
  from their pinned sources with dsd-neo's patches (tools/usb_dependency_patches.sh
  fetch), against vcpkg's libusb and for the same macOS version, into a prefix
  of its own (.deps). To reproduce the build, install them the same way and put
  that prefix on CMAKE_PREFIX_PATH, and its lib/pkgconfig on PKG_CONFIG_PATH,
  before configuring with the preset.
- Audio goes through PortAudio to macOS's own Core Audio, so no extra audio
  server is needed. Reading audio from a sound card asks for the microphone
  permission the first time: for DSD-neo in the window, for your terminal app on
  the command line. The window also asks before it reaches a receiver on your
  own network.
- The portable CI build requires RTL-SDR, Airspy and SoapySDR at configure time.
  Runtime radio use still requires appropriate device permissions, drivers,
  and Soapy modules for your hardware. The bundled SoapySDR is 0.8.1, which
  loads modules built for SoapySDR 0.8 only (not Homebrew's 0.9 modules); point
  SOAPY_SDR_PLUGIN_PATH at the folder that holds them.

Examples
- Show help:
  ./dsd-neo.sh -h

- Use a WAV file as input:
  ./dsd-neo.sh -i sample.wav

Licensing
This distribution includes third-party components under their respective
licenses. dsd-neo is GPL-3.0-or-later. The texts are in share/doc/dsd-neo, and
the window lists them in Settings. DSD-neo.app contains Qt, used under the GNU
LGPL version 3; licenses/Qt-SOURCE.txt says where its source code is.
For source and license details, visit:
- dsd-neo:    https://github.com/arancormonk/dsd-neo
- mbelib-neo: https://github.com/arancormonk/mbelib-neo
