#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Contracts for the SoapySDR modules the Windows ZIP ships.

SoapyModulePackaging reads the vcpkg overlays, the manifest, the notices, the legal records and the workflows.
SoapyReleaseScripts runs tools/windows/stage_release_tree.ps1 under pwsh over a fake vcpkg tree and
verify_release_tree.ps1 over a fake release tree, and feeds the readers verify_release_tree.ps1 uses (tools/windows/release_tree_checks.psm1) output that Windows builds of
SoapySDRUtil 0.8.1 and dsd-neo printed under Wine. It also runs build_release.ps1 and package_release.ps1, which the
workflows call, with fakes of what they start. The release jobs run all of them on the real tree; this test cannot build
it.

Every file and every child's output is read with CRLF turned into LF before it is matched.
"""

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

import unittest_shards
from test_stage_runtime_dlls import pe_image, pwsh_cache_folder, pwsh_env

ROOT = Path(os.environ.get("DSD_TEST_SOURCE_ROOT", Path(__file__).resolve().parents[2]))
PWSH = os.environ.get("DSD_NEO_TEST_PWSH") or shutil.which("pwsh")
REQUIRE_TOOLS = os.environ.get("DSD_NEO_REQUIRE_TEST_TOOLS") == "1"
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")

# overlay -> (upstream, pin name prefix, library overlay it links)
MODULES = {
    "soapy-airspy": ("pothosware/SoapyAirspy", "SOAPY_AIRSPY", "airspy"),
    "soapy-hackrf": ("pothosware/SoapyHackRF", "SOAPY_HACKRF", "hackrf"),
}
LIBRARIES = {
    "hackrf": ("greatscottgadgets/hackrf", "HACKRF"),
}
MODULE_FILES = ("airspySupport.dll", "HackRFSupport.dll")
# Repository notice -> its name in the ZIP's share/doc/dsd-neo/licenses/.
WINDOWS_NOTICES = {
    "vcpkg-ports/soapy-airspy/copyright": "SoapyAirspy-MIT.txt",
    "vcpkg-ports/soapy-hackrf/copyright": "SoapyHackRF-MIT.txt",
    "vcpkg-ports/hackrf/copyright": "libhackrf-BSD-3-Clause.txt",
    "android/third_party/libusb/COPYING": "libusb-LGPL-2.1-or-later.txt",
    "packaging/windows/PThreads4W-LICENSE.txt": "PThreads4W-Apache-2.0.txt",
    "packaging/windows/PThreads4W-NOTICE.txt": "PThreads4W-NOTICE.txt",
    "packaging/windows/PThreads4W-CONTRIBUTORS.txt": "PThreads4W-CONTRIBUTORS.txt",
    "packaging/windows/libusb-COPYRIGHT.txt": "libusb-COPYRIGHT.txt",
}
# Holders named in the sources compiled into SoapySDR.dll and SoapySDRUtil.exe at SOAPY_SDR_SHA.
SOAPYSDR_HOLDERS = ("Josh Blum", "Bastille Networks", "Coburn Wightman", "Nicholas Corgan")
# Holders and attributions in the libusb 1.0.30 sources the Windows libusb-1.0.dll is built from
# (msvc/libusb_dll.vcxproj), and in its AUTHORS file.
LIBUSB_ATTRIBUTIONS = (
    "Copyright © 2009-2012 Pete Batard <pete@akeo.ie>",
    "Copyright © 2016-2018 Chris Dickens <christopher.a.dickens@gmail.com>",
    "Copyright © 2014 Red Hat, Inc.", "Dmitry Fleytman <dmitry@daynix.com>", "Pavel Gurvich <pavel@daynix.com>",
    "Copyright © 2001 Johannes Erdfelt <johannes@erdfelt.com>", "Copyright © 2007-2009 Daniel Drake <dsd@gentoo.org>",
    "Copyright © 2012-2023 Nathan Hjelm <hjelmn@cs.unm.edu>", "Copyright © 2019-2022 Google LLC. All rights reserved.",
    "Copyright © 2012-2013 Peter Stuge <peter@stuge.se>", "Copyright © 2010 Michael Plante <michael.plante@gmail.com>",
    "Copyright © 2013 Hans de Goede <hdegoede@redhat.com>", "Copyright © 2024 Sylvain Fasel <sylvain@sonatique.net>",
    "Copyright © 2012-2013 RealVNC Ltd.", "With contributions from Michael Plante, Orin Eman et al.",
    "Parts of this code adapted from libusb-win32-v1 by Stephan Meyer",
    "HID Reports IOCTLs inspired from HIDAPI by Alan Ott, Signal 11 Software",
    "Hash table functions adapted from glibc, by Ulrich Drepper et al.", "Major code testing contribution by Xiaofan Chen",
    "Other contributors:")
MIT_GRANT = "The above copyright notice and this permission notice shall be included"
# The overlays copied from vcpkg's builtin ports (MIT, Microsoft) -> where they came from. The others are dsd-neo's own.
VCPKG_PORT_COPIES = {
    "soapysdr": "ports/soapysdr at the manifest baseline",
    "rtlsdr": "ports/rtlsdr at the manifest baseline",
    "portaudio": "ports/portaudio at port-version 8",
    "ncurses": "ports/ncurses at the manifest baseline",
}
BSD_BINARY_CLAUSE = "Redistributions in binary form must reproduce the above copyright notice"
# The libraries vcpkg builds for the Windows ZIP -> {name under licenses/: where staging takes it from}. Each carries
# the copyright file its port installs and the notices of its pinned sources that file lacks.
VCPKG_LIBRARY_NOTICES = {
    "codec2.dll": {"codec2-copyright.txt": "vcpkg:codec2", "codec2-LGPL-2.1.txt": "repo:LICENSES/codec2-LGPL-2.1.txt",
                   "codec2-NOTICES.txt": "repo:LICENSES/codec2-NOTICES.txt",
                   "LicenseRef-codec2-varicode.txt": "repo:LICENSES/LicenseRef-codec2-varicode.txt"},
    "portaudio.dll": {"portaudio-copyright.txt": "vcpkg:portaudio",
                      "portaudio-NOTICES.txt": "repo:packaging/windows/portaudio-NOTICES.txt"},
    "pdcurses.dll": {"LicenseRef-PDCurses-Public-Domain.txt": "repo:LICENSES/LicenseRef-PDCurses-Public-Domain.txt"},
    "libcrypto-3-x64.dll": {"openssl-copyright.txt": "vcpkg:openssl", "Apache-2.0.txt": "repo:LICENSES/Apache-2.0.txt",
                            "OpenSSL-AUTHORS.md": "repo:LICENSES/OpenSSL-AUTHORS.md",
                            "OpenSSL-NOTICES.txt": "repo:LICENSES/OpenSSL-NOTICES.txt",
                            "LicenseRef-OpenSSL-KISA-SEED.txt": "repo:LICENSES/LicenseRef-OpenSSL-KISA-SEED.txt"},
    "libcurl.dll": {"curl-copyright.txt": "vcpkg:curl", "curl-NOTICES.txt": "repo:LICENSES/curl-NOTICES.txt"},
    "libexpat.dll": {"expat-copyright.txt": "vcpkg:expat",
                     "expat-NOTICES.txt": "repo:LICENSES/expat-NOTICES.txt"},
    "z.dll": {"zlib-copyright.txt": "vcpkg:zlib"},
    "sndfile.dll": {"libsndfile-copyright.txt": "vcpkg:libsndfile",
                    "libsndfile-GSM610-COPYRIGHT.txt": "repo:LICENSES/libsndfile-GSM610-COPYRIGHT.txt",
                    "libsndfile-ALAC-Apache-2.0.txt": "repo:LICENSES/libsndfile-ALAC-Apache-2.0.txt",
                    "LicenseRef-Sun-G72x.txt": "repo:LICENSES/LicenseRef-Sun-G72x.txt",
                    "libsndfile-NOTICES.txt": "repo:LICENSES/libsndfile-NOTICES.txt"},
    "flac.dll": {"libflac-copyright.txt": "vcpkg:libflac"},
    "ogg.dll": {"libogg-copyright.txt": "vcpkg:libogg"},
    "vorbis.dll": {"libvorbis-copyright.txt": "vcpkg:libvorbis",
                   "libvorbis-lpc-NOTICE.txt": "repo:LICENSES/libvorbis-lpc-NOTICE.txt"},
    "opus.dll": {"opus-copyright.txt": "vcpkg:opus", "opus-NOTICES.txt": "repo:LICENSES/opus-NOTICES.txt"},
    "libmp3lame.dll": {"mp3lame-copyright.txt": "vcpkg:mp3lame",
                       "mp3lame-LGPL-2.1.txt": "repo:android/third_party/libusb/COPYING",
                       "mp3lame-README.txt": "repo:LICENSES/mp3lame-README.txt",
                       "mp3lame-LICENSE.txt": "repo:LICENSES/mp3lame-LICENSE.txt",
                       "mp3lame-NOTICES.txt": "repo:LICENSES/mp3lame-NOTICES.txt"},
    "mpg123.dll": {"mpg123-copyright.txt": "vcpkg:mpg123",
                   "mpg123-AUTHORS.txt": "repo:LICENSES/mpg123-AUTHORS.txt",
                   "mpg123-NOTICES.txt": "repo:LICENSES/mpg123-NOTICES.txt"},
}
# Words each library's notices must hold: the notices and holders of its compiled sources its port's file lacks.
VCPKG_LIBRARY_WORDS = {
    "codec2.dll": ("Copyright (c) 2003-2010, Mark Borgerding", "Copyright (c) 2017-2018 Mozilla",
                   "Copyright (C) 2006, Matthew C. Valenti", "Copyright (C) 2018 James C. Ahlstrom",
                   "Copyright (C) 2010 Perens LLC", "Copyright (C) 2016 Jeroen Vreeken",
                   "Neither the author nor the names of any contributors", BSD_BINARY_CLAUSE.replace(" notice", ""),
                   "GNU General Public License version 2.1", "GNU LESSER GENERAL PUBLIC LICENSE"),
    "portaudio.dll": ("Andrew Baldwin", "Robert Marsanyi", "David Viens", "Dmitry Kostjuchenko"),
    "pdcurses.dll": ("The files in this directory are released to the public domain.",),
    "libcrypto-3-x64.dll": ("Eric A. Young, Tim J. Hudson", "KISA(Korea Information Security Agency)",
                            "CC0 Public Domain Dedication", "Cryptography Research, Inc.", "Ribose Inc.",
                            "Kungliga Tekniska", "Richard Levitte", "Intel Corporation", "CloudFlare, Inc.",
                            "This is the list of OpenSSL authors for copyright purposes."),
    "libcurl.dll": ("Linus Nielsen Feltzing", "Steve Holme", "Florin Petriuc", "Evgeny Grin", "Markus Moeller",
                    "Marc Hoersken", "Mark Salisbury"),
    "libexpat.dll": ("Thai Open Source Software Center Ltd", "Karl Waclawek", "Sebastian Pipping", "Rhodri James"),
    "sndfile.dll": ("Technische Universitaet Berlin", "Apache License", "Sun Microsystems, Inc.",
                    "Copyright (c) 2011 Apple Inc.", "Xiph.Org Foundation and contributors", "Arthur Taylor"),
    "vorbis.dll": ('Technische Universita"t Berlin', "preserved without modification"),
    "opus.dll": ("Cisco Systems, INC", "Google Inc.", "Arm Limited", "Koen Vos", "Vidyo", "Parrot", "John Ridges"),
    "libmp3lame.dll": ("Mark Taylor", "Takehiro Tominaga", "Robert Hegemann", "David Robinson and Glen Sawyer",
                       "Ron Mayer", "Michael Hipp", "GNU LESSER GENERAL PUBLIC LICENSE"),
    "mpg123.dll": ("Thorsten Glaser", "Mikko Tommila", "Michael Hipp"),
}
# The end-user notice the ZIP carries with the Visual C++ runtime DLLs, its source and the license the record names.
RUNTIME_NOTICE = "licenses/LicenseRef-Microsoft-Visual-CPP-Runtime.txt"
RUNTIME_NOTICE_SOURCE = "packaging/windows/LicenseRef-Microsoft-Visual-CPP-Runtime.txt"
RUNTIME_LICENSE = "LicenseRef-Microsoft-Visual-CPP-Runtime"
# The files the Windows ZIP carries in bin\ and lib\: those of the 2.12.1 ZIP (its file list, in its spellings) and
# the SoapySDR program, modules and library added since. Each must be one a component record lists.
WINDOWS_RELEASE_FILES = (
    "dsd-neo.exe", "airspy.dll", "codec2.dll", "FLAC.dll", "libcrypto-3-x64.dll", "libcurl.dll", "libexpat.dll",
    "libmp3lame.DLL", "libusb-1.0.dll", "mbe-neo.dll", "mpg123.dll", "MSVCP140.dll", "ogg.dll", "opus.dll",
    "pdcurses.dll", "portaudio.dll", "pthreadVC3.dll", "rtlsdr.dll", "sndfile.dll", "SoapySDR.dll", "VCRUNTIME140.dll",
    "VCRUNTIME140_1.dll", "vorbis.dll", "vorbisenc.dll", "z.dll",
    "SoapySDRUtil.exe", "hackrf.dll", "airspySupport.dll", "HackRFSupport.dll",
    # The window and a file of each kind of its Qt.
    "dsd-neo-gui.exe", "Qt6Core.dll", "Qt6Quick.dll", "qwindows.dll", "qtquick2plugin.dll", "MSVCP140_1.dll",
    "MSVCP140_2.dll")


def read(path):
    return (ROOT / path).read_text(encoding="utf-8").replace("\r\n", "\n")


def read_bytes(path):
    return (ROOT / path).read_bytes().replace(b"\r\n", b"\n")


def normalized(text):
    return ANSI.sub("", text.replace("\r\n", "\n"))


def pins():
    result = {}
    for line in read("tools/ci-dependency-pins.env").splitlines():
        if line and not line.startswith("#"):
            key, value = line.split("=", 1)
            result[key] = value
    return result


def required_notices():
    """The notices every Windows release tree must hold under share/doc/dsd-neo, as the scripts list them."""
    match = re.search(r"\$script:ReleaseNotices = @\(([^\n]+)\)", read("tools/windows/release_tree_checks.psm1"))
    return re.findall(r"'([^']+)'", match.group(1))


def windows_records(inventory=None):
    """File name (lower case) -> [(component id, {notice under share/doc/dsd-neo: where staging takes it from})], from
    the windows_release of each record in legal/components.json."""
    if inventory is None:
        inventory = json.loads(read("legal/components.json"))
    records = {}
    for component in inventory["components"]:
        release = component.get("windows_release")
        if release:
            for name in release["binaries"]:
                records.setdefault(name.lower(), []).append((component["id"], release["notices"]))
    return records


# The tree's record of the SHA-256 of each notice no record reviews, under share/doc/dsd-neo.
NOTICE_MANIFEST = "notices.sha256"


def notice_hash(data):
    """A notice's SHA-256 with CRLF folded to LF, as tools/legal_inventory.py hashes a reviewed notice."""
    return hashlib.sha256(data.replace(b"\r\n", b"\n")).hexdigest()


def release_notices(root):
    """The notices a release tree must carry under share/doc/dsd-neo -> (where staging takes it from, its reviewed
    hash or None), from the tree's components.json: the notices every tree carries and those of the records of its
    files in bin/ and lib/."""
    inventory = json.loads((root / "share/doc/dsd-neo/legal/components.json").read_text(encoding="utf-8"))
    sources, reviewed = {}, {}
    for component in inventory["components"]:
        for notice, source in component.get("windows_release", {}).get("notices", {}).items():
            sources.setdefault(notice, source)
            if source.startswith("repo:"):
                reviewed[notice] = component["notice_sha256"][source[5:]]
    records = windows_records(inventory)
    names = set(required_notices())
    for path in [*(root / "bin").rglob("*"), *(root / "lib").rglob("*")]:
        if path.is_file() and path != root / "bin/dlls-manifest.txt":
            for _, notices in records.get(path.name.lower(), []):
                names.update(notices)
    return {name: (sources.get(name), reviewed.get(name)) for name in sorted(names)}


def job_block(workflow, job):
    """The text of one job in a workflow: from its key at two spaces to the next job's key."""
    lines = read(f".github/workflows/{workflow}").splitlines()
    start = lines.index(f"  {job}:")
    end = next((i for i in range(start + 1, len(lines)) if re.match(r"  [A-Za-z0-9_-]+:\s*$", lines[i])), len(lines))
    return "\n".join(lines[start:end])


class SoapyModulePackaging(unittest.TestCase):
    def setUp(self):
        self.pins = pins()

    def port(self, name):
        return json.loads(read(f"vcpkg-ports/{name}/vcpkg.json")), read(f"vcpkg-ports/{name}/portfile.cmake")

    def assert_pinned(self, portfile, repo, pin, dynamic_only=True):
        self.assertRegex(self.pins[f"{pin}_SHA"], r"^[0-9a-f]{40}$")
        self.assertRegex(self.pins[f"{pin}_TARBALL_SHA512"], r"^[0-9a-f]{128}$")
        self.assertIn(f"    REPO {repo}\n", portfile)
        self.assertIn(f"    REF {self.pins[pin + '_SHA']}\n", portfile)
        self.assertIn(f"    SHA512 {self.pins[pin + '_TARBALL_SHA512']}\n", portfile)
        self.assertEqual("vcpkg_check_linkage(ONLY_DYNAMIC_LIBRARY)" in portfile, dynamic_only)
        self.assertNotIn("HEAD_REF", portfile)

    def test_module_overlays(self):
        for name, (repo, pin, library) in MODULES.items():
            with self.subTest(port=name):
                manifest, portfile = self.port(name)
                self.assertEqual(manifest["name"], name)
                self.assertEqual(manifest["license"], "MIT")
                self.assertEqual(manifest["supports"], "windows & !uwp & !static")
                self.assertEqual(manifest["dependencies"][:2], [library, "soapysdr"])
                self.assert_pinned(portfile, repo, pin)
                self.assertIn('"-DCMAKE_DISABLE_FIND_PACKAGE_Git=ON"', portfile)
                # Linked to the overlay's library in each configuration, never to one found elsewhere.
                self.assertRegex(portfile, r'OPTIONS_RELEASE\n\s+"-D\w+=\$\{CURRENT_INSTALLED_DIR\}/lib/' + library)
                self.assertRegex(portfile, r'OPTIONS_DEBUG\n\s+"-D\w+=\$\{CURRENT_INSTALLED_DIR\}/debug/lib/' + library)
                for policy in ("ALLOW_DLLS_IN_LIB", "DLLS_WITHOUT_LIBS", "DLLS_WITHOUT_EXPORTS", "EMPTY_INCLUDE_FOLDER"):
                    self.assertIn(f"set(VCPKG_POLICY_{policy} enabled)", portfile)
                self.assertIn('INSTALL "${CMAKE_CURRENT_LIST_DIR}/copyright"', portfile)

    def test_library_overlays(self):
        for name, (repo, pin) in LIBRARIES.items():
            with self.subTest(port=name):
                manifest, portfile = self.port(name)
                self.assertEqual(manifest["name"], name)
                self.assertEqual(manifest["license"], "BSD-3-Clause")
                self.assertEqual(manifest["dependencies"][:2], ["libusb", "pthreads"])
                self.assert_pinned(portfile, repo, pin)
                self.assertIn('COPY "${CMAKE_CURRENT_LIST_DIR}/CMakeLists.txt"', portfile)
                cmake = read(f"vcpkg-ports/{name}/CMakeLists.txt")
                self.assertIn("PThreads4W::PThreads4W", cmake)
                self.assertIn('"${LIBUSB_LIBRARY}"', cmake)
                self.assertIn(f"DESTINATION include/lib{name}", cmake)
        hackrf = read("vcpkg-ports/hackrf/CMakeLists.txt")
        self.assertIn("add_library(hackrf host/libhackrf/src/hackrf.c)", hackrf)
        self.assertIn('LIBRARY_VERSION="0.9.2" LIBRARY_RELEASE="2026.01.3"', hackrf)
        self.assertEqual(json.loads(read("vcpkg-ports/hackrf/vcpkg.json"))["version-string"], "2026.01.3")

    def test_soapysdr_overlay_builds_the_tool_from_the_appimage_commit(self):
        manifest, portfile = self.port("soapysdr")
        self.assertEqual((manifest["version"], manifest["port-version"]), ("0.8.1", 1))
        self.assertIn("tools", manifest["features"])
        # A copy of the builtin port, which leaves linkage to its "supports" expression.
        self.assert_pinned(portfile, "pothosware/SoapySDR", "SOAPY_SDR", dynamic_only=False)
        self.assertRegex(portfile, r"FEATURES\n\s+tools\s+ENABLE_APPS\n")
        self.assertRegex(portfile, r"OPTIONS_DEBUG\n\s+-DENABLE_APPS=OFF\n")
        self.assertIn("vcpkg_copy_tools(TOOL_NAMES SoapySDRUtil AUTO_CLEAN)", portfile)
        # SoapySDR installs its CMake package under cmake/ on Windows and under
        # share/cmake/SoapySDR/ elsewhere; the fixup must read the one the build wrote.
        self.assertRegex(portfile, r"if\(VCPKG_TARGET_IS_WINDOWS\)\n\s+vcpkg_cmake_config_fixup\(CONFIG_PATH cmake\)\n"
                                   r"else\(\)\n\s+vcpkg_cmake_config_fixup\(CONFIG_PATH share/cmake/SoapySDR\)\nendif\(\)\n")
        # The AppImage builds SoapySDR from the same pin.
        self.assertIn('build_dep https://github.com/pothosware/SoapySDR "$SOAPY_SDR_SHA" ',
                      read("packaging/appimage/build_dependencies.sh"))

    def test_manifest_takes_the_modules_and_the_tool_on_windows_only(self):
        entries = {e["name"]: e for e in json.loads(read("vcpkg.json"))["dependencies"] if isinstance(e, dict)}
        # The macOS DMG bundles the library too, but not SoapySDRUtil. The port is
        # shared-only, so a static osx triplet (arm64-osx, vcpkg's default) leaves it out
        # rather than refusing the whole manifest.
        self.assertEqual(entries["soapysdr"], {"name": "soapysdr", "platform": "windows | (osx & !static)",
                                               "features": [{"name": "tools", "platform": "windows"}]})
        for name in MODULES:
            self.assertEqual(entries[name], {"name": name, "platform": "windows"})

    def test_notices_name_every_holder(self):
        hackrf = read("vcpkg-ports/hackrf/copyright")
        for line in ("Copyright (c) 2012-2022 Great Scott Gadgets <info@greatscottgadgets.com>",
                     "Copyright (c) 2012, Jared Boone <jared@sharebrained.com>",
                     "Copyright (c) 2013, Benjamin Vernoux <titanmkd@gmail.com>",
                     'Copyright (c) 2022 László Baráth "Uncle Dino" HA7DN <https://github.com/Sasszem>',
                     '"HackRF" is a trademark of Great Scott Gadgets.',
                     "Neither the name of Great Scott Gadgets nor the names of its contributors", BSD_BINARY_CLAUSE):
            self.assertIn(line, hackrf)
        for name, holders in (("soapy-airspy", ["Copyright (c) 2015 Charles J. Cliffe"]),
                              ("soapy-hackrf", ["Copyright (c) 2015-2016 Wei Jiang",
                                                "Copyright (c) 2015-2017 Josh Blum",
                                                "Copyright (c) 2017 Kevin Mehall"])):
            notice = read(f"vcpkg-ports/{name}/copyright")
            with self.subTest(port=name):
                self.assertIn("The MIT License (MIT)", notice)
                self.assertIn(MIT_GRANT, notice)
                for holder in holders:
                    self.assertIn(holder, notice)

    def test_notices_name_every_soapysdr_libusb_and_pthreads4w_holder(self):
        soapysdr = read("LICENSES/SoapySDR-COPYRIGHT.txt")
        for holder in SOAPYSDR_HOLDERS:
            self.assertIn(holder, soapysdr)
        self.assertIn(self.pins["SOAPY_SDR_SHA"], soapysdr)
        self.assertIn("This file has no copyright assigned and is placed in the Public Domain.", soapysdr)
        libusb = read("packaging/windows/libusb-COPYRIGHT.txt")
        for line in LIBUSB_ATTRIBUTIONS:
            self.assertIn(line, libusb)
        # The NOTICE shipped with PThreads4W names its contributors by pointing at this file.
        self.assertIn("listed in the file\nCONTRIBUTORS included with this software", read("packaging/windows/PThreads4W-NOTICE.txt"))
        self.assertIn("Ross Johnson", read("packaging/windows/PThreads4W-CONTRIBUTORS.txt"))

    def test_legal_records(self):
        inventory = {c["id"]: c for c in json.loads(read("legal/components.json"))["components"]}
        expected = {
            "soapysdr": (["linux", "macos", "windows"], "BSL-1.0", "SOAPY_SDR_SHA",
                         ["LICENSES/BSL-1.0.txt", "LICENSES/SoapySDR-COPYRIGHT.txt"]),
            # SoapySDR's program, which only the Windows ZIP carries (the AppImage builds no programs).
            "soapysdr-util": (["windows"], "BSL-1.0", "SOAPY_SDR_SHA", ["LICENSES/BSL-1.0.txt",
                                                                       "LICENSES/SoapySDR-COPYRIGHT.txt"]),
            "soapy-airspy": (["windows"], "MIT", "SOAPY_AIRSPY_SHA", ["vcpkg-ports/soapy-airspy/copyright"]),
            "soapy-hackrf": (["windows"], "MIT", "SOAPY_HACKRF_SHA", ["vcpkg-ports/soapy-hackrf/copyright"]),
            "libhackrf": (["windows"], "BSD-3-Clause", "HACKRF_SHA", ["vcpkg-ports/hackrf/copyright"]),
            # The vcpkg port's libusb, in the Windows ZIP and the macOS DMG.
            "libusb": (["macos", "windows"], "LGPL-2.1-or-later", None, ["android/third_party/libusb/COPYING",
                                                                       "packaging/windows/libusb-COPYRIGHT.txt",
                                                                       "LICENSES/libusb-macos-NOTICES.txt"]),
            "pthreads4w": (["windows"], "Apache-2.0", None, ["packaging/windows/PThreads4W-LICENSE.txt",
                                                             "packaging/windows/PThreads4W-NOTICE.txt",
                                                             "packaging/windows/PThreads4W-CONTRIBUTORS.txt"]),
        }
        required = read("tools/legal_inventory.py")
        for ident, (platforms, license_id, pin, notices) in expected.items():
            with self.subTest(component=ident):
                component = inventory[ident]
                self.assertEqual(sorted(component["platforms"]), platforms)
                self.assertEqual(component["distribution"], ["binary"])
                self.assertEqual((component["license_declared"], component["license_concluded"]),
                                 (license_id, license_id))
                self.assertEqual(component.get("pin"), pin)
                self.assertEqual(component["notices"], notices)
                for notice in notices:
                    digest = hashlib.sha256((ROOT / notice).read_bytes().replace(b"\r\n", b"\n")).hexdigest()
                    self.assertEqual(component["notice_sha256"][notice], digest)
                self.assertIn(f'"{ident}"', required)
        self.assertEqual(read("LICENSES/BSL-1.0.txt").splitlines()[0], "Boost Software License - Version 1.0 - "
                         "August 17th, 2003")
        self.assertEqual(inventory["soapysdr"]["linux_release"],
                         {"binaries": ["libSoapySDR"],
                          "notices": {"licenses/BSL-1.0.txt": "repo:LICENSES/BSL-1.0.txt",
                                      "licenses/SoapySDR-COPYRIGHT.txt": "repo:LICENSES/SoapySDR-COPYRIGHT.txt"}})

    def test_visual_cpp_runtime_record(self):
        # The Windows ZIP carries Microsoft's runtime DLLs: the record names the files it may carry, Microsoft's terms
        # and the end-user notice the ZIP carries with them, and legal/msvc-runtime.md records how the release meets
        # each condition of those terms and the GPL risk it accepts.
        component = next(c for c in json.loads(read("legal/components.json"))["components"]
                         if c["id"] == "msvc-runtime")
        self.assertEqual((component["platforms"], component["distribution"]), (["windows"], ["binary"]))
        self.assertEqual((component["license_declared"], component["license_concluded"]),
                         (RUNTIME_LICENSE, RUNTIME_LICENSE))
        self.assertEqual((component["copyright_permission"], component["gpl_compatibility"]),
                         ("notice-retained", "reviewed-terms"))
        self.assertNotIn("finding", component)
        self.assertEqual(component["notices"], [RUNTIME_NOTICE_SOURCE])
        # legal/msvc-runtime.md comes with the legal component; the release checks require it with the runtime.
        self.assertEqual(component["windows_release"]["notices"],
                         {RUNTIME_NOTICE: "repo:" + RUNTIME_NOTICE_SOURCE, "legal/msvc-runtime.md": "legal-component"})
        self.assertIn("legal/msvc-runtime.md", component["assessment"])
        # The end-user notice: whose the files are, their terms and that they bind those files only, no endorsement,
        # and where Microsoft publishes the runtime.
        notice = " ".join(read(RUNTIME_NOTICE_SOURCE).split())
        for words in ("are Microsoft's Visual C++ runtime", "not licensed under the GNU General Public License",
                      "Do not modify them.", "Do not reverse engineer, decompile or disassemble them.",
                      "Distribute them only unmodified, as part of dsd-neo, and under these same terms.",
                      "These terms do not limit any right the GNU General Public License gives you",
                      "not made, endorsed or supported by Microsoft",
                      "https://visualstudio.microsoft.com/license-terms/",
                      "https://learn.microsoft.com/en-us/visualstudio/releases/2026/redistribution",
                      "https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist"):
            self.assertIn(words, notice)
        # The terms, quoted from Microsoft, how the release meets each one, the build basis, and the GPL text and the
        # FSF reading that disagree, kept as an accepted risk.
        record = " ".join(" ".join(line.strip().removeprefix(">") for line in read("legal/msvc-runtime.md").splitlines())
                          .split())
        for words in ("add significant primary functionality to it in your applications;",
                      "require distributors and external end users to agree to terms that protect the Distributable "
                      "Code at least as much as these license terms; and",
                      "indemnify, defend, and hold harmless Microsoft from any claims",
                      "use Microsoft's trademarks in your applications' names",
                      "An Excluded License is one that requires, as a condition of use, modification or distribution",
                      "you may copy and distribute with your program any of the files within the following folder and "
                      "its subfolders except as noted below. You may not modify these files.",
                      "(ii) hosted on Microsoft Azure for you",
                      "GitHub hosts Windows runners … on virtual machines in Azure.",
                      "maintainer's own Visual Studio Community licence",
                      "\"System Libraries\" of an executable work include anything",
                      "need not be included in conveying the object code work.",
                      "removes the words ``unless that component itself accompanies the executable.''",
                      "You may not distribute these libraries in compiled DLL form with the program.",
                      "a known, accepted risk", "Not verified.",
                      "https://www.gnu.org/licenses/gpl-faq.html#WindowsRuntimeAndGPL",
                      "https://gplv3.fsf.org/gpl-rationale-2006-01-16.html"):
            self.assertIn(words, record)
        status = read("legal/status.md")
        open_findings = status[status.index("## Findings requiring resolution"):status.index("## Resolved findings")]
        self.assertNotIn("MSVC-RUNTIME", open_findings)
        self.assertIn("| MSVC-RUNTIME |", status[status.index("## Resolved findings"):])
        self.assertIn(RUNTIME_NOTICE, read("docs/release-assets-checklist.md"))
        self.assertIn("legal/msvc-runtime.md", read("THIRD_PARTY.md"))
        # The DLLs the 2.12.1 ZIP carried are on the list, and nothing that a toolset's CRT folder lacks.
        files = component["windows_release"]["binaries"]
        for name in ("msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"):
            self.assertIn(name, files)
        for name in files:
            self.assertRegex(name, r"^(concrt140|msvcp140(_1|_2|_atomic_wait|_codecvt_ids)?|vccorlib140|"
                                   r"vcruntime140(_1|_threads)?)\.dll$")
        for url in ("https://learn.microsoft.com/en-us/visualstudio/releases/2026/redistribution",
                    "https://learn.microsoft.com/en-us/visualstudio/releases/2022/redistribution",
                    "https://visualstudio.microsoft.com/license-terms/"):
            self.assertIn(url, component["assessment"])
            self.assertIn(url, read("THIRD_PARTY.md"))
        self.assertIn("| MSVC-RUNTIME |", read("legal/status.md"))
        self.assertIn('"msvc-runtime"', read("tools/legal_inventory.py"))
        self.assertIn("Get-RecordedRuntimeFiles -ComponentsPath (Join-Path $treeRoot "
                      "'share/doc/dsd-neo/legal/components.json')", read("tools/windows/verify_release_tree.ps1"))

    def test_codec2_notices_ship_with_every_package_that_carries_codec2(self):
        # The Windows ZIP, the APK and the AppImage carry codec2 from the pinned commit, and each carries its LGPL 2.1
        # text and its holders' and BSD notices: LICENSES/ is installed whole by the desktop packages' legal component
        # and copied whole into the APK; the AppImage's and the APK's checks require every notice that the record's map for
        # the package names.
        component = next(c for c in json.loads(read("legal/components.json"))["components"] if c["id"] == "codec2")
        self.assertEqual(sorted(component["platforms"]), ["android", "linux", "macos", "windows"])
        self.assertEqual(component["notices"], ["LICENSES/codec2-LGPL-2.1.txt", "LICENSES/codec2-NOTICES.txt",
                                                "LICENSES/LicenseRef-codec2-varicode.txt"])
        self.assertEqual(component["pin"], "CODEC2_SHA")
        self.assertIn("DIRECTORY LICENSES/", read("CMakeLists.txt"))
        # The APK staging copies LICENSES/ whole into its fresh documentation folder, which becomes assets/doc/dsd-neo.
        self.assertRegex(read("cmake/stage_android_package.cmake"),
                         r'file\(\s*COPY "\$\{REPO_DIR\}/LICENSES/"\s+DESTINATION "\$\{_fresh_dir\}/licenses"[\s\w{}$]*\)')
        appimage = list(component["linux_release"]["notices"])
        android = list(component["android_release"]["notices"])
        self.assertIn("tools/check_release_notices.py --platform android", read(".github/workflows/android-ci.yaml"))
        checklist = read("docs/release-assets-checklist.md")
        for name in ("licenses/codec2-LGPL-2.1.txt", "licenses/codec2-NOTICES.txt",
                     "licenses/LicenseRef-codec2-varicode.txt"):
            with self.subTest(notice=name):
                self.assertIn(name, appimage)
                self.assertIn(name, android)
                self.assertIn(name, checklist)
        # The varicode files' grant ships unmodified in a note of its own that states how dsd-neo reads it; the reading
        # is the LGPL 2.1, so no LicenseRef enters the license expression.
        varicode = read("LICENSES/LicenseRef-codec2-varicode.txt")
        self.assertIn("it under the terms of the GNU General Public License version 2.1,", varicode)
        self.assertIn("records a reading, not a separate license", varicode)
        self.assertNotIn("LicenseRef", component["license_declared"])
        self.assertNotIn("General Public License version 2.1", read("LICENSES/codec2-NOTICES.txt"))
        # The LGPL text is codec2's own COPYING, unmodified.
        self.assertEqual([line.strip() for line in read("LICENSES/codec2-LGPL-2.1.txt").splitlines()[:2]],
                         ["GNU LESSER GENERAL PUBLIC LICENSE", "Version 2.1, February 1999"])

    def test_portaudio_overlay_keeps_asio_out(self):
        # PortAudio 19.7 compiles the Steinberg ASIO SDK in whenever it finds one, whatever PA_USE_ASIOSDK says.
        _, portfile = self.port("portaudio")
        windows = portfile[portfile.index("if(VCPKG_TARGET_IS_WINDOWS)"):portfile.index("elseif(")]
        self.assertIn("-DPA_USE_ASIO=OFF\n", windows)
        self.assert_pinned(portfile, "PortAudio/portaudio", "PORTAUDIO", dynamic_only=False)
        self.assertEqual(next(c for c in json.loads(read("legal/components.json"))["components"]
                              if c["id"] == "portaudio")["pin"], "PORTAUDIO_SHA")

    def test_vcpkg_port_copies_keep_the_vcpkg_notice(self):
        # vcpkg's MIT license asks that its notice stay with copies of its files: the overlays copied from its ports
        # keep it beside them, and every portfile says whose it is.
        notice = read("vcpkg-ports/LICENSE-vcpkg.txt")
        self.assertTrue(notice.startswith("MIT License\n\nCopyright (c) Microsoft Corporation\n"), notice[:80])
        self.assertIn(MIT_GRANT, notice.replace("\n", " "))
        baseline = json.loads(read("vcpkg.json"))["builtin-baseline"]
        overlays = sorted(p.name for p in (ROOT / "vcpkg-ports").iterdir() if p.is_dir())
        for name in overlays:
            portfile = read(f"vcpkg-ports/{name}/portfile.cmake")
            with self.subTest(port=name):
                if name in VCPKG_PORT_COPIES:
                    self.assertTrue(portfile.startswith("# SPDX-License-Identifier: GPL-3.0-or-later AND MIT\n"),
                                    portfile[:80])
                    header = " ".join(line.lstrip("# ") for line in portfile.split("\n\n", 1)[0].splitlines())
                    for words in ("Copyright (c) Microsoft Corporation", "vcpkg-ports/LICENSE-vcpkg.txt",
                                  VCPKG_PORT_COPIES[name], "dsd-neo's changes"):
                        self.assertIn(words, header)
                    if "manifest baseline" in VCPKG_PORT_COPIES[name]:
                        self.assertIn(baseline, header)
                else:
                    self.assertTrue(portfile.startswith("# SPDX-License-Identifier: GPL-3.0-or-later\n"),
                                    portfile[:80])
        component = next(c for c in json.loads(read("legal/components.json"))["components"] if c["id"] == "vcpkg-ports")
        # The record covers the copies as they are in the tree, vcpkg's MIT parts and dsd-neo's GPL changes: its
        # expression is the one every copied portfile declares, and it retains both licence texts.
        declared = {re.match(r"# SPDX-License-Identifier: (.+)\n", read(f"vcpkg-ports/{name}/portfile.cmake"))[1]
                    for name in VCPKG_PORT_COPIES}
        self.assertEqual(declared, {"GPL-3.0-or-later AND MIT"})
        self.assertEqual((component["license_declared"], component["license_concluded"]), (declared.pop(),) * 2)
        self.assertEqual(component["notices"], ["LICENSE", "vcpkg-ports/LICENSE-vcpkg.txt"])
        # Build recipes, not compiled into a release: the packages need not carry the notice.
        self.assertEqual(component["distribution"], ["source"])
        self.assertEqual(sorted(component["paths"]),
                         sorted([f"vcpkg-ports/{name}/" for name in VCPKG_PORT_COPIES] + ["vcpkg-ports/LICENSE-vcpkg.txt"]))
        self.assertIn('"vcpkg-ports"', read("tools/legal_inventory.py"))
        self.assertIn("vcpkg-ports/LICENSE-vcpkg.txt", read("THIRD_PARTY.md"))

    def test_every_release_file_has_a_component_record(self):
        # Each file the ZIP carries maps to the components it is built from and the notices the ZIP carries for them;
        # the release scripts refuse a file no record lists, and a tree without one of its notices.
        records = windows_records()
        sources = re.compile(r"^(repo:[^:]+|build:[^:]+|vcpkg:[a-z0-9-]+|legal-component)$")
        for name in WINDOWS_RELEASE_FILES:
            with self.subTest(file=name):
                self.assertIn(name.lower(), records)
                for _, notices in records[name.lower()]:
                    for notice, source in notices.items():
                        self.assertRegex(notice, r"^(licenses/|legal/|[A-Z_.]+$)")
                        self.assertRegex(source, sources)
        # The libraries vcpkg builds from its own ports ship the copyright file the port installs, where it is
        # upstream's, and the notices and holders of their pinned sources that file lacks.
        for name, expected in VCPKG_LIBRARY_NOTICES.items():
            with self.subTest(file=name):
                (component, notices), = records[name]
                self.assertEqual(notices, {"licenses/" + key: value for key, value in expected.items()})
                text = ""
                for source in expected.values():
                    if source.startswith("repo:"):
                        text += read_bytes(source[5:]).decode("utf-8") + "\n"
                for words in VCPKG_LIBRARY_WORDS.get(name, ()):
                    self.assertIn(words, text)
                # On a case-insensitive file system no new notice may replace the port's copyright file.
                self.assertEqual(len({key.lower() for key in notices}), len(notices))
        self.assertEqual(records["vorbisenc.dll"], records["vorbis.dll"])
        # The window is dsd-neo's own code too, with its fonts and what Qt links into a program.
        embedded = {component for component, _ in records["dsd-neo.exe"]}
        self.assertEqual({component for component, _ in records["dsd-neo-gui.exe"]}, embedded | {"ibm-plex", "qt-windows"})
        # dsd-neo.exe carries every component compiled into it.
        self.assertEqual(embedded, {"project", "legacy-isc", "bch3", "rockliff-rs", "wallace-golay", "mixed-origins",
                                    "tiny-aes", "pffft", "tetra-crypto", "gqrx-scanner"})
        stage = read("tools/windows/stage_release_tree.ps1")
        self.assertIn("Assert-ReleaseBinaryRecords -TreeRoot $stage", stage)
        self.assertIn("Assert-ReleaseBinaryRecords -TreeRoot $treeRoot", read("tools/windows/verify_release_tree.ps1"))

    def test_staging_ships_every_notice(self):
        required = re.search(r"\$script:ReleaseNotices = @\(([^\n]+)\)",
                             read("tools/windows/release_tree_checks.psm1")).group(1)
        self.assertIn("Assert-ReleaseNotices -DocDir $docDir", read("tools/windows/stage_release_tree.ps1"))
        self.assertIn("Assert-ReleaseNotices -DocDir (Join-Path $treeRoot 'share/doc/dsd-neo')",
                      read("tools/windows/verify_release_tree.ps1"))
        shipped_from = {}
        for entries in windows_records().values():
            for _, notices in entries:
                shipped_from.update(notices)
        for source, shipped in WINDOWS_NOTICES.items():
            with self.subTest(notice=shipped):
                self.assertTrue((ROOT / source).is_file(), source)
                self.assertEqual(shipped_from[f"licenses/{shipped}"], f"repo:{source}")
                self.assertIn(f"'licenses/{shipped}'", required)
        self.assertIn("'licenses/BSL-1.0.txt'", required)
        self.assertIn("'licenses/SoapySDR-COPYRIGHT.txt'", required)
        self.assertIn("$expectedModules = @(" + ", ".join(f"'{m}'" for m in MODULE_FILES) + ")",
                      read("tools/windows/stage_release_tree.ps1"))

    def test_release_jobs_stage_and_verify(self):
        # Both jobs build, stage, archive and check with the same two scripts, so a pull request tests the ZIP that a
        # release would carry.
        build, package = "./tools/windows/build_release.ps1", "./tools/windows/package_release.ps1"
        qt = 'tools/ci_fetch_qt.sh windows "$(cygpath -m "$RUNNER_TEMP")/qt-msvc"'
        pr = job_block("windows-pr.yaml", "build-native-msvc")
        release = job_block("windows-ci.yaml", "package-native-msvc")
        for job in (pr, release):
            order = [job.index("uses: TheMrMilchmann/setup-msvc-dev@"), job.index("vcpkg install"), job.index(qt),
                     job.index(build), job.index(package)]
            self.assertEqual(order, sorted(order))
            for once in ("uses: TheMrMilchmann/setup-msvc-dev@", qt, build, package):
                self.assertEqual(job.count(once), 1, once)
            # Nothing the scripts do is done here as well.
            for word in ("cmake --preset", "stage_release_tree", "verify_release_tree", "CreateFromDirectory", "Copy-Item"):
                self.assertNotIn(word, job)
            arguments = job[job.index(package):].split("\n\n")[0]
            self.assertEqual(re.findall(r"(?m)^ +-(\w+) ", arguments),
                             ["BuildDir", "InstalledDir", "QtKit", "StageDir", "Zip", "DsdSource"])
        # Pull requests read the vcpkg cache and publish nothing; the job runs on each of them.
        self.assertIn("packages: read", pr)
        self.assertRegex(pr, r"index\.json,read\"")
        for word in ("upload-artifact", "attest", "sbom", ": write"):
            self.assertNotIn(word, pr)
        self.assertNotRegex(pr, r"(?m)^    (if|needs):")
        # Every address of Qt's source is asked for before a ZIP is published.
        self.assertIn('qt_source_directions.py links --directions "$ZIP_PATH.qt-source.txt"', release)
        self.assertNotIn("qt_source_directions.py links", pr)
        # Once on the staged tree, once on the ZIP unpacked in a new folder.
        text = read("tools/windows/package_release.ps1")
        order = [text.index("'stage_release_tree.ps1'"), text.index("'verify_release_tree.ps1'"),
                 text.index("CreateFromDirectory"), text.index("ExtractToDirectory"), text.rindex("'verify_release_tree.ps1'")]
        self.assertEqual(order, sorted(set(order)))
        # -SkipProgramRuns stops the check before it runs the tree's programs: only tests use it, never a workflow.
        self.assertNotIn("SkipProgramRuns", text)
        for workflow in sorted((ROOT / ".github/workflows").iterdir()):
            self.assertNotIn("SkipProgramRuns", workflow.read_text(encoding="utf-8"), workflow.name)

    def test_the_readme_says_which_program_to_start(self):
        readme = read("packaging/windows/README-windows.txt")
        self.assertIn("bin\\dsd-neo-gui.exe : the desktop window. Double-click this one.", readme)
        self.assertTrue(readme.isascii())  # Notepad and "type" show it alike in every code page


# Output of Windows builds run under Wine, CRLF kept: a mingw-w64 SoapySDRUtil 0.8.1 with one module (SoapyAirspy)
# installed, with that module's airspy.dll removed from bin\, and with no module folder; the 2.12.1 release ZIP's
# dsd-neo.exe probing the Airspy driver with the module present and a bare -i soapy without modules. The release
# jobs check the same text from the MSVC builds on Windows.
INFO_ONE_MODULE = (
    "######################################################\r\n"
    "##     Soapy SDR -- the SDR abstraction library     ##\r\n"
    "######################################################\r\n\r\n"
    "Lib Version: v0.8.1-unknown\r\nAPI Version: v0.8.0\r\nABI Version: v0.8\r\n"
    "Install root: D:\\t\\mingw\r\n"
    "Search path:  D:\\t\\mingw/lib/SoapySDR/modules0.8\r\n"
    "Module found: D:\\t\\mingw/lib/SoapySDR/modules0.8/libairspySupport.dll (0.2.1)\r\n"
    "Available factories... airspy\r\n"
    "Available converters...\r\n -  CF32 -> [CF32, CS16, CS8, CU16, CU8]\r\n -    U8 -> [F32, S16, S8]\r\n")
INFO_LOAD_FAILED = (
    "Lib Version: v0.8.1-unknown\r\nAPI Version: v0.8.0\r\nABI Version: v0.8\r\n"
    "Install root: D:\\t\\mingw-nodll\r\n"
    "Search path:  D:\\t\\mingw-nodll/lib/SoapySDR/modules0.8\r\n"
    "Module found: D:\\t\\mingw-nodll/lib/SoapySDR/modules0.8/libairspySupport.dll\r\n"
    "  LoadLibrary() failed: Module not found.\r\n\r\n"
    "Available factories... No factories found!\r\nAvailable converters...\r\n")
INFO_NO_MODULES = (
    "Lib Version: v0.8.1-unknown\r\nAPI Version: v0.8.0\r\nABI Version: v0.8\r\n"
    "Install root: D:\\t\\mingw-nolib\r\n"
    "Search path:  D:\\t\\mingw-nolib/lib/SoapySDR/modules0.8 (missing)\r\n"
    "No modules found!\r\nAvailable factories... No factories found!\r\nAvailable converters...\r\n")
CHECK_LOAD_FAILED_STDERR = (
    "\x1b[1m\x1b[31m[ERROR] SoapySDR::loadModule(D:\\t\\mingw-nodll/lib/SoapySDR/modules0.8/libairspySupport.dll)\r\n"
    "  LoadLibrary() failed: Module not found.\r\r\n\x1b[0m\r\n")
PROBE_AIRSPY = (
    "NOTICE: SoapySDR InputNOTICE: : driver=airspy\r\nAudio In Device: soapy:driver=airspy\r\n"
    "SoapySDR: enumerate found no devices for args 'driver=airspy'.\r\n"
    "SoapySDR: exception in Device::make: Unable to open AirSpy device\r\n"
    "SoapySDR: failed to create device for args 'driver=airspy'.\r\n"
    "Failed to open SoapySDR device with args: driver=airspy.\r\nsoft stopping...\r\n"
    "Failed to open radio stream.\r\nNOTICE: Exiting.\r\n")
PROBE_BARE_NO_MODULES = (
    "NOTICE: SoapySDR InputNOTICE: : default device args\r\nAudio In Device: soapy\r\n"
    "SoapySDR: enumerate found no devices for args ''.\r\n"
    "SoapySDR: exception in Device::make: SoapySDR::Device::make() no match\r\n"
    "SoapySDR: failed to create device for args ''.\r\nFailed to open SoapySDR device.\r\nsoft stopping...\r\n"
    "Failed to open radio stream.\r\nNOTICE: Exiting.\r\n")
# The same --info as printInfo() (apps/SoapySDRUtil.cpp) prints it for the two modules of a release tree.
INFO_RELEASE = (
    "Lib Version: v0.8.1-unknown\r\nAPI Version: v0.8.0\r\nABI Version: v0.8\r\n"
    "Install root: C:\\Users\\me\\dsd-neo\r\n"
    "Search path:  C:\\Users\\me\\dsd-neo/lib/SoapySDR/modules0.8\r\n"
    "Module found: C:\\Users\\me\\dsd-neo/lib/SoapySDR/modules0.8/airspySupport.dll (0.2.1)\r\n"
    "Module found: C:\\Users\\me\\dsd-neo/lib/SoapySDR/modules0.8/HackRFSupport.dll (0.3.6)\r\n"
    "Available factories... airspy, hackrf\r\nAvailable converters...\r\n")


def dumpbin(lines):
    return "\r\n".join(["Microsoft (R) COFF/PE Dumper Version 14.44.35217.0",
                        "Copyright (C) Microsoft Corporation.  All rights reserved.", "", ""] + lines) + "\r\n"


DEPENDENTS = dumpbin(["Dump of file HackRFSupport.dll", "", "File Type: DLL", "",
                      "  Image has the following dependencies:", "", "    hackrf.dll", "    SoapySDR.dll",
                      "    MSVCP140.dll", "    KERNEL32.dll", "", "  Image has the following delay load dependencies:",
                      "", "    WS2_32.dll", "", "  Summary", "", "        1000 .data", "        9000 .text", ""])

# A DLL whose name holds a space, in the delay-load list.
DEPENDENTS_SPACED = DEPENDENTS.replace("    WS2_32.dll", "    WS2_32.dll\r\n    Vendor Support.dll")
# The report of a DLL that imports nothing: no dependency list, only the summary.
DEPENDENTS_NONE = dumpbin(["Dump of file forwarder.dll", "", "File Type: DLL", "", "  Summary", "",
                           "        1000 .rdata", "        1000 .reloc", ""])
# dumpbin /HEADERS of an x64 DLL, the parts the readers and the hardening check read.
HEADERS = dumpbin(["Dump of file HackRFSupport.dll", "", "PE signature found", "", "File Type: DLL", "",
                   "FILE HEADER VALUES", "            8664 machine (x64)", "               6 number of sections", "",
                   "OPTIONAL HEADER VALUES", "             20B magic # (PE32+)",
                   "                   High Entropy Virtual Addresses", "                   Dynamic base",
                   "                   NX compatible", "", "  Summary", "", "        1000 .data",
                   "        9000 .text", ""])
# A diagnostic MSVC prints about the file it read, named as the tool was given it: "<file> : warning LNK....".
FILE_WARNING = "HackRFSupport.dll : warning LNK4048: Invalid format file; ignored"
# Reads one dumpbin report with one reader (Get-DumpbinDependents or Get-DumpbinMachine); prints the result as JSON,
# or the reader's refusal.
STRICT_READER = r"""param([string]$Module, [string]$File, [string]$Reader)
Import-Module $Module -Force
$text = [System.IO.File]::ReadAllText($File)
try {
    $result = @(& $Reader $text)
    ConvertTo-Json -Compress -InputObject @{ result = $result }
} catch {
    [Console]::Out.WriteLine('FAILED: ' + $_.Exception.Message)
    exit 1
}
"""

# How the release scripts treat a DLL a binary imports (Get-DllKind).
DLL_KINDS = {
    # The Windows DLLs the release imports (the 2.12.1 ZIP and a later nightly), in the spellings the import tables
    # use, and nothing else from System32: a driver package's DLL there, or one that comes with Windows but that no
    # release binary imports yet, must be in bin\ until it is added to the list.
    **{name: "Windows" for name in ("ADVAPI32.dll", "bcrypt.dll", "CRYPT32.dll", "GDI32.dll", "IPHLPAPI.DLL",
                                    "KERNEL32.dll", "ole32.dll", "Secur32.dll", "SETUPAPI.dll", "SHLWAPI.dll",
                                    "USER32.dll", "WINMM.dll", "WS2_32.dll")},
    # Those only the window's Qt imports, all part of the Windows 10 version 1809 it needs.
    **{name: "Windows" for name in ("AUTHZ.dll", "COMDLG32.dll", "d3d11.dll", "d3d12.dll", "d3d9.dll", "DNSAPI.dll",
                                    "dwmapi.dll", "DWrite.dll", "dxgi.dll", "icuuc.dll", "IMM32.dll", "MPR.dll",
                                    "NETAPI32.dll", "ntdll.dll", "OLEAUT32.dll", "SHELL32.dll", "UIAutomationCore.DLL",
                                    "USERENV.dll", "UxTheme.dll", "VERSION.dll", "WINHTTP.dll", "WTSAPI32.dll")},
    **{name: "Other" for name in ("ucrtbase.dll", "mfc42.dll", "msvcp60.dll", "msvcrt.dll", "libusbK.dll",
                                  "winusb.dll", "hid.dll", "airspy.dll")},
    "api-ms-win-crt-heap-l1-1-0.dll": "ApiSet", "ext-ms-win-ntuser-uicontext-ext-l1-1-0.dll": "ApiSet",
    **{name: "Redistributable" for name in ("VCRUNTIME140.dll", "vcruntime140_1.dll", "VCRUNTIME140_THREADS.dll",
                                            "MSVCP140.dll", "msvcp140_2.dll", "MSVCP140_ATOMIC_WAIT.dll",
                                            "MSVCP140_CODECVT_IDS.dll", "concrt140.dll", "vcomp140.dll",
                                            "mfc140u.dll", "mfc140enu.dll", "mfc140deu.dll")},
    # Microsoft's debug runtime, which a /MDd build imports and which may not be redistributed.
    **{name: "DebugRuntime" for name in ("msvcp140d.dll", "ucrtbased.dll", "VCRUNTIME140D.dll", "vcruntime140_1d.dll",
                                         "VCRUNTIME140_THREADSD.dll", "MSVCP140D_ATOMIC_WAIT.dll",
                                         "msvcp140d_codecvt_ids.dll", "msvcp140_2d.dll", "concrt140d.dll",
                                         "vccorlib140d.dll", "vcomp140d.dll", "vcamp140d.dll", "mfc140d.dll",
                                         "mfc140ud.dll", "mfcm140ud.dll", "msvcr120d.dll")},
}

# Runs the release scripts and the readers; prints the readers' results as JSON on its last line.
READERS = r"""param([string]$Module, [string]$Fixtures)
$ErrorActionPreference = 'Stop'
Import-Module $Module -Force
$text = @{}
foreach ($file in Get-ChildItem -LiteralPath $Fixtures -File) {
    $text[$file.BaseName] = [System.IO.File]::ReadAllText($file.FullName)
}
$result = [ordered]@{}
foreach ($name in 'info_one_module', 'info_load_failed', 'info_no_modules', 'info_release') {
    $result[$name] = Get-SoapyUtilInfo $text[$name]
}
foreach ($name in 'info_one_module', 'info_load_failed', 'check_load_failed_stderr', 'probe_airspy',
                  'probe_bare_no_modules') {
    $result['error_' + $name] = Find-SoapyLoadError $text[$name]
}
$result['probe_messages'] = Get-SoapyProbeMessages
$result['no_match'] = Get-SoapyNoMatchMessage
$result['check_text'] = ConvertTo-CheckText $text['check_load_failed_stderr']
$result['path'] = ConvertTo-ComparablePath 'D:\t\mingw/lib/SoapySDR/modules0.8/'
$result['dependents'] = @(Get-DumpbinDependents $text['dependents'])
$result['kinds'] = [ordered]@{}
foreach ($name in $text['kinds'].Split("`n", [System.StringSplitOptions]::RemoveEmptyEntries)) {
    $result['kinds'][$name.Trim()] = Get-DllKind -Name $name.Trim()
}
$result | ConvertTo-Json -Depth 5 -Compress
"""

RUNNER = r"""param([string]$Module, [string]$Program, [string]$Mode)
$ErrorActionPreference = 'Stop'
Import-Module $Module -Force
try {
    $run = Invoke-IsolatedProcess -FilePath $Program -Arguments @('-I', '-c', $Mode, 'a=b c') -PathValue 'only-this' `
        -TimeoutSeconds 5
    $run | ConvertTo-Json -Compress
} catch {
    [Console]::Out.WriteLine('FAILED: ' + $_.Exception.Message)
    exit 1
}
"""

# Runs stage_release_tree.ps1 and prints a failure's message whole (pwsh's own error view wraps it).
STAGE = r"""param([string]$Script, [string]$Build, [string]$Stage, [string]$Installed, [string]$QtKit)
try {
    & $Script -BuildDir $Build -StageDir $Stage -InstalledDir $Installed -QtKit $QtKit
} catch {
    [Console]::Error.WriteLine('FAILED: ' + $_.Exception.Message)
    exit 1
}
"""

# dumpbin for the staging run: each binary's dependencies come from DEPS (name -> list), as dumpbin prints them.
FAKE_DUMPBIN = r"""#!{python} -IS
import sys
from pathlib import Path

DEPS = {deps!r}
name = Path(sys.argv[-1].replace("\\", "/")).name
lines = ["Dump of file " + name, "", "File Type: DLL", "", "  Image has the following dependencies:", ""]
lines += ["    " + dep for dep in DEPS.get(name, ["KERNEL32.dll"])] + ["", "  Summary", ""]
sys.stdout.write("\r\n".join(lines))
"""

# cmake --install <build> --prefix <stage> --component legal, as the legal component installs the repository's
# LICENSES/ and legal/ and the mbelib notices.
FAKE_CMAKE = r"""#!{python} -IS
import shutil
import sys
from pathlib import Path

args = sys.argv[1:]
with open(Path(sys.argv[0]).resolve().parent / "cmake.log", "a", encoding="utf-8") as log:
    log.write(" ".join(args) + "\n")
if args[0] != "--install" or args[2:] != ["--prefix", args[3], "--component", "legal"]:
    sys.exit(2)
doc = Path(args[3]) / "share/doc/dsd-neo"
shutil.copytree({root!r} + "/LICENSES", doc / "licenses", dirs_exist_ok=True)
shutil.copytree({root!r} + "/legal", doc / "legal", dirs_exist_ok=True)
for name in ("ISC.txt", "LicenseRef-ETSI-EN-300-395-2-data.txt", "legal/status.md", "legal/patents.md"):
    path = doc / "licenses/mbelib-neo" / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("mbelib notice fixture\n")
"""

# The DLLs of the fake vcpkg tree and what each imports.
DEPENDENCIES = {
    "dsd-neo.exe": ["rtlsdr.dll", "airspy.dll", "SoapySDR.dll", "portaudio.dll", "codec2.dll", "sndfile.dll",
                    "libcrypto-3-x64.dll", "VCRUNTIME140.dll", "KERNEL32.dll", "api-ms-win-crt-runtime-l1-1-0.dll"],
    "sndfile.dll": ["opus.dll", "KERNEL32.dll"],
    "rtlsdr.dll": ["libusb-1.0.dll", "pthreadVC3.dll", "KERNEL32.dll"],
    "airspy.dll": ["libusb-1.0.dll", "pthreadVC3.dll", "KERNEL32.dll"],
    "hackrf.dll": ["libusb-1.0.dll", "pthreadVC3.dll", "KERNEL32.dll"],
    "SoapySDR.dll": ["MSVCP140.dll", "VCRUNTIME140.dll", "KERNEL32.dll"],
    "airspySupport.dll": ["airspy.dll", "SoapySDR.dll", "MSVCP140.dll", "KERNEL32.dll"],
    "HackRFSupport.dll": ["hackrf.dll", "SoapySDR.dll", "MSVCP140.dll", "KERNEL32.dll"],
    "SoapySDRUtil.exe": ["SoapySDR.dll", "MSVCP140.dll", "VCRUNTIME140.dll", "KERNEL32.dll"],
}
INSTALLED_BIN = ("rtlsdr.dll", "airspy.dll", "hackrf.dll", "SoapySDR.dll", "libusb-1.0.dll", "pthreadVC3.dll",
                 "portaudio.dll", "codec2.dll", "sndfile.dll", "opus.dll", "libcrypto-3-x64.dll", "unused.dll")
# The copyright file vcpkg's portaudio port installs, which the ZIP carries as licenses/portaudio-copyright.txt.
PORTAUDIO_COPYRIGHT = b"PortAudio Portable Real-Time Audio Library\r\nCopyright (c) 1999-2011 Ross Bencina, Phil Burk\r\n"
# The copyright files the other ports of the fake tree install.
PORT_COPYRIGHTS = {port: f"{port} copyright file\r\n".encode() for port in ("codec2", "libsndfile", "opus", "openssl")}
# The Visual C++ runtime the binaries import, which staging takes from the toolset's redistributable folder of the
# Visual Studio that vswhere finds, never from vcpkg's bin\.
RUNTIME_DLLS = ("MSVCP140.dll", "VCRUNTIME140.dll")


# Fakes for running verify_release_tree.ps1 off Windows. dumpbin.exe answers /HEADERS and /DEPENDENTS, in any case,
# from report.json beside it (its "unhardened" files lack NX compatibility, its "machines" name a file's machine line). SoapySDRUtil.exe and dsd-neo.exe model SoapySDR 0.8.1: they load each module in
# <their folder>/../lib/SoapySDR/modules0.8, which fails when the module's library is not in their own folder, and
# print what the real programs print (the probe messages are the drivers' own).
FAKE_VERIFY_DUMPBIN = r"""#!{python} -IS
import json
import sys
from pathlib import Path

here = Path(sys.argv[0]).resolve().parent
report = json.loads((here / "report.json").read_text())
option, path = sys.argv[1], sys.argv[2]
with open(here / "calls.log", "a", encoding="utf-8") as log:
    log.write(option.upper() + " " + path + "\n")
name = Path(path).name
kind = report.get("types", {{}}).get(name, "EXECUTABLE IMAGE" if name.endswith(".exe") else "DLL")
lines = ["Microsoft (R) COFF/PE Dumper Version 14.44.35217.0", "", "Dump of file " + path, "", "File Type: " + kind, ""]
if option.upper() == "/HEADERS":
    lines += ["PE signature found", "", "File Type: " + kind, "", "FILE HEADER VALUES"]
    machine = report.get("machines", {{}}).get(name, "8664 machine (x64)")
    lines += ["            " + machine] if machine else []
    lines += ["                   High Entropy Virtual Addresses", "                   Dynamic base"]
    if name not in report.get("unhardened", []):
        lines += ["                   NX compatible"]
elif option.upper() == "/DEPENDENTS":
    lines += ["  Image has the following dependencies:", ""]
    lines += ["    " + dep for dep in report["dependents"].get(name, ["KERNEL32.dll"])]
else:
    sys.exit(2)
lines += ["", "  Summary", "", "        1000 .data"]
sys.stdout.write("\r\n".join(lines) + "\r\n")
"""

FAKE_SOAPY_PROGRAM = r"""#!{python} -IS
import sys
from pathlib import Path

LIBRARIES = {{"airspySupport.dll": ("airspy", "airspy.dll"), "HackRFSupport.dll": ("hackrf", "hackrf.dll")}}
MESSAGES = {{"airspy": "Unable to open AirSpy device", "hackrf": "no hackrf device matches"}}
program = Path(sys.argv[0])
bin_dir = program.parent
root = bin_dir.parent
module_dir = root / "lib/SoapySDR/modules0.8"
modules = sorted(module_dir.glob("*.dll")) if module_dir.is_dir() else []
drivers = []
for module in modules:
    driver, library = LIBRARIES[module.name]
    if (bin_dir / library).exists():
        drivers.append(driver)
    else:
        sys.stderr.write("[ERROR] SoapySDR::loadModule(%s/lib/SoapySDR/modules0.8/%s)\r\n"
                         "  LoadLibrary() failed: The specified module could not be found.\r\n" % (root, module.name))
args = sys.argv[1:]
if program.name == "dsd-neo-gui.exe":
    if args != ["--self-test"] or not (bin_dir / "plugins/platforms/qwindows.dll").exists():
        sys.exit(1)
    print("self-test: drawn on platform '%s', graphics API 3, 1280x800 in %s\r"
          % ((bin_dir / "Qt6Core.dll").read_text().split(" ")[-1], ascii(root.name)))
    sys.exit(0)
if program.name == "SoapySDRUtil.exe":
    if args == ["--info"]:
        print("Lib Version: v0.8.1-unknown\r\nABI Version: v0.8\r\nInstall root: %s\r" % root)
        for module in modules:
            print("Module found: %s/lib/SoapySDR/modules0.8/%s (0.2.1)\r" % (root, module.name))
        print("Available factories... %s\r" % (", ".join(sorted(drivers)) or "No factories found!"))
        sys.exit(0)
    driver = args[0].split("=", 1)[1]
    print("Loading modules... done\r\nChecking driver '%s'... %s\r" % (driver, "PRESENT" if driver in drivers else
                                                                      "MISSING!"))
    sys.exit(0 if driver in drivers else 1)
if args == ["-h"]:
    print("Usage: dsd-neo [options]\r")
    sys.exit(0)
source = args[args.index("-i") + 1]
driver = source.split("driver=", 1)[1] if "driver=" in source else ""
if driver in drivers:
    message = MESSAGES[driver]
elif not driver and len(drivers) > 1:
    message = "SoapySDR::Device::make() no driver specified and no enumeration results"
elif not driver and drivers:
    message = MESSAGES[drivers[0]]
else:
    message = "SoapySDR::Device::make() no match"
sys.stderr.write("SoapySDR: exception in Device::make: %s\r\nFailed to open radio stream.\r\n" % message)
sys.exit(1)
"""

# Runs verify_release_tree.ps1 and prints a failure's message whole.
VERIFY = r"""param([string]$Script, [string]$Root, [string]$QtKit, [switch]$SkipProgramRuns)
try {
    & $Script -Root $Root -QtKit $QtKit -TimeoutSeconds 60 -SkipProgramRuns:$SkipProgramRuns
} catch {
    [Console]::Error.WriteLine('FAILED: ' + $_.Exception.Message)
    exit 1
}
"""

# A release tree's binaries and what each imports (dumpbin /DEPENDENTS).
RELEASE_DEPENDENTS = dict(DEPENDENCIES, **{
    "libusb-1.0.dll": ["KERNEL32.dll"], "pthreadVC3.dll": ["KERNEL32.dll"], "portaudio.dll": ["KERNEL32.dll"],
    "MSVCP140.dll": ["VCRUNTIME140.dll", "KERNEL32.dll"], "VCRUNTIME140.dll": ["KERNEL32.dll"],
})

# Runs a script and prints a failure's message whole: pwsh breaks one it reports itself at the console's width.
WHOLE_ERROR = r"""param({params})
try {{
    {call}
}} catch {{
    [Console]::Error.WriteLine('FAILED: ' + $_.Exception.Message)
    exit 1
}}
exit $LASTEXITCODE
"""

# What Qt's windeployqt puts beside the window, in small, and what each file imports. Only the QML plugin asks for
# MSVCP140_2.dll, so that DLL is staged only when the plugins are read too.
WINDOW_FILES = {
    "Qt6Core.dll": ["icuuc.dll", "VCRUNTIME140.dll", "KERNEL32.dll"],
    "Qt6Quick.dll": ["Qt6Core.dll", "MSVCP140.dll", "KERNEL32.dll"],
    "plugins/platforms/qwindows.dll": ["Qt6Core.dll", "d3d9.dll", "dwmapi.dll", "KERNEL32.dll"],
    "qml/QtQuick/qtquick2plugin.dll": ["Qt6Quick.dll", "MSVCP140_2.dll", "KERNEL32.dll"],
    "qml/QtQuick/qmldir": None,
    "qml/QtQuick/plugins.qmltypes": None,
    "qml/QtQuick/Controls/Basic/Button.qml": None,
    "qml/QtQuick/Controls/FluentWinUI3/light/images/button.png": None,
}
WINDOW_DEPENDENCIES = {Path(name).name: imports for name, imports in WINDOW_FILES.items() if imports}
WINDOW_DEPENDENCIES["dsd-neo-gui.exe"] = ["Qt6Quick.dll", "Qt6Core.dll", "portaudio.dll", "SHELL32.dll", "KERNEL32.dll"]

# windeployqt: copies the kit's deploy/ to where its options say, and notes how it was called.
FAKE_WINDEPLOYQT = r"""#!{python} -IS
import json
import os
import shutil
import sys
from pathlib import Path

here = Path(sys.argv[0]).resolve().parent
args = sys.argv[1:]
(here / "called.json").write_text(json.dumps({{"args": args, "path": os.environ["PATH"]}}))
if (here / "fail").exists():
    print("Unable to find the platform plugin.")
    sys.exit(1)
target = Path(args[-1]).parent
for source in (here.parent / "deploy").iterdir():
    place = {{"plugins": Path(args[args.index("--plugindir") + 1]),
             "qml": Path(args[args.index("--qml-deploy-dir") + 1])}}.get(source.name)
    if place:
        shutil.copytree(source, place)
    else:
        shutil.copy(source, target)
"""

# python, for the scripts that call the repository's tools: notes each call, writes the file --output names, and fails
# for the tool named in "fail" beside it. The tools have tests of their own.
FAKE_PYTHON = r"""#!{python} -IS
import json
import sys
from pathlib import Path

here = Path(sys.argv[0]).resolve().parent
tool, args = Path(sys.argv[1]).name, sys.argv[2:]
with open(here / "python.log", "a", encoding="utf-8") as log:
    log.write(json.dumps([tool] + args) + "\n")
if "--output" in args:
    Path(args[args.index("--output") + 1]).write_text("directions for " + args[args.index("--package") + 1] + "\n")
if (here / "fail").exists() and (here / "fail").read_text() == tool:
    print("ERROR: the fixture's reason")
    sys.exit(1)
"""


@unittest.skipUnless(PWSH or REQUIRE_TOOLS, "pwsh is required")
class SoapyReleaseScripts(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pwsh_cache = pwsh_cache_folder(cls)

    def setUp(self):
        if not PWSH:
            self.fail("pwsh is required (DSD_NEO_REQUIRE_TEST_TOOLS=1)")
        self.temp = tempfile.TemporaryDirectory(prefix="dsd-soapy-release-")
        self.addCleanup(self.temp.cleanup)
        self.work = Path(self.temp.name)

    def pwsh(self, script_text, *args, env=None):
        script = self.work / f"run-{len(list(self.work.glob('run-*.ps1')))}.ps1"
        script.write_text(script_text, encoding="utf-8")
        result = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(script), *map(str, args)],
                                env=pwsh_env(self.pwsh_cache, env), cwd=self.work, check=False,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        return (result.returncode, normalized(result.stdout.decode("utf-8", "replace")),
                normalized(result.stderr.decode("utf-8", "replace")))

    def test_scripts_parse(self):
        names = ("stage_runtime_dlls.ps1", "stage_release_tree.ps1", "verify_release_tree.ps1",
                 "release_tree_checks.psm1")
        check = "\n".join(
            f"$e = $null; [void][System.Management.Automation.Language.Parser]::ParseFile('{ROOT / 'tools/windows' / n}',"
            f" [ref]$null, [ref]$e); '{n} ' + $e.Count" for n in names)
        rc, out, err = self.pwsh(check)
        self.assertEqual(rc, 0, err)
        self.assertEqual(out.split(), [word for n in names for word in (n, "0")])

    def test_readers_on_windows_output(self):
        fixtures = self.work / "fixtures"
        fixtures.mkdir()
        for name, text in (("info_one_module", INFO_ONE_MODULE), ("info_load_failed", INFO_LOAD_FAILED),
                           ("info_no_modules", INFO_NO_MODULES), ("info_release", INFO_RELEASE),
                           ("check_load_failed_stderr", CHECK_LOAD_FAILED_STDERR), ("probe_airspy", PROBE_AIRSPY),
                           ("probe_bare_no_modules", PROBE_BARE_NO_MODULES), ("dependents", DEPENDENTS),
                           ("kinds", "\r\n".join(DLL_KINDS))):
            (fixtures / f"{name}.txt").write_bytes(text.encode("utf-8"))
        rc, out, err = self.pwsh(READERS, "-Module", ROOT / "tools/windows/release_tree_checks.psm1",
                                 "-Fixtures", fixtures)
        self.assertEqual(rc, 0, err)
        result = json.loads(out.strip().splitlines()[-1])
        self.assertEqual(result["info_one_module"], {
            "InstallRoot": "D:\\t\\mingw", "Factories": ["airspy"],
            "Modules": ["D:\\t\\mingw/lib/SoapySDR/modules0.8/libairspySupport.dll"]})
        self.assertEqual(result["info_load_failed"]["Factories"], [])
        self.assertEqual(len(result["info_load_failed"]["Modules"]), 1)
        self.assertEqual(result["info_no_modules"], {"InstallRoot": "D:\\t\\mingw-nolib", "Modules": [],
                                                     "Factories": []})
        self.assertEqual(result["info_release"]["Factories"], ["airspy", "hackrf"])
        self.assertEqual([m.rsplit("/", 1)[1] for m in result["info_release"]["Modules"]], list(MODULE_FILES))
        self.assertIsNone(result["error_info_one_module"])
        self.assertEqual(result["error_info_load_failed"], "LoadLibrary() failed")
        self.assertEqual(result["error_check_load_failed_stderr"], "LoadLibrary() failed")
        self.assertIsNone(result["error_probe_airspy"])
        self.assertNotIn("\r", result["check_text"])
        self.assertNotIn("\x1b", result["check_text"])
        self.assertEqual(result["path"], "D:\\t\\mingw\\lib\\SoapySDR\\modules0.8")
        # The probe expectations are what dsd-neo printed.
        self.assertIn(result["probe_messages"]["airspy"], normalized(PROBE_AIRSPY))
        self.assertIn(result["no_match"], normalized(PROBE_BARE_NO_MODULES))
        self.assertNotIn(result["no_match"], normalized(PROBE_AIRSPY))
        self.assertEqual(list(result["probe_messages"]), ["airspy", "hackrf", ""])
        self.assertEqual(result["dependents"], ["hackrf.dll", "SoapySDR.dll", "MSVCP140.dll", "KERNEL32.dll",
                                                "WS2_32.dll"])
        self.assertEqual(result["kinds"], DLL_KINDS)

    def read_dumpbin(self, text, reader="Get-DumpbinDependents"):
        report = self.work / f"report-{len(list(self.work.glob('report-*.txt')))}.txt"
        report.write_bytes(text.encode("utf-8"))
        rc, out, err = self.pwsh(STRICT_READER, "-Module", ROOT / "tools/windows/release_tree_checks.psm1",
                                 "-File", report, "-Reader", reader)
        if rc != 0:
            return None, out + err
        return json.loads(out.strip().splitlines()[-1])["result"], out + err

    def test_dumpbin_readers_read_every_name(self):
        result, output = self.read_dumpbin(DEPENDENTS_SPACED)
        self.assertEqual(result, ["hackrf.dll", "SoapySDR.dll", "MSVCP140.dll", "KERNEL32.dll", "WS2_32.dll",
                                  "Vendor Support.dll"], output)
        # A DLL that imports nothing: a clean report with only the summary is an empty list, not a refusal.
        result, output = self.read_dumpbin(DEPENDENTS_NONE)
        self.assertEqual(result, [], output)
        result, output = self.read_dumpbin(HEADERS, reader="Get-DumpbinMachine")
        self.assertEqual(result, [0x8664], output)

    def test_dumpbin_readers_refuse_lines_they_cannot_read(self):
        # A line of a dependency list that the reader cannot place stops it: skipped, it could hide a DLL.
        cases = (
            ("a path in the dependency list", DEPENDENTS.replace("    WS2_32.dll", "    C:\\vendor\\late.dll"),
             "C:\\vendor\\late.dll"),
            ("a warning in the dependency list",
             DEPENDENTS.replace("    WS2_32.dll", "    LINK : warning LNK4048: Invalid format file; ignored"),
             "LNK4048"),
            # dumpbin exits 0 after a warning, and MSVC names the file it read, not the tool, before the severity.
            # Such a line before the dependency list or after the summary means it read the image only in part,
            # however empty or complete the list looks.
            ("a file's warning before the dependency list",
             DEPENDENTS.replace("  Image has the following dependencies:",
                                FILE_WARNING + "\r\n  Image has the following dependencies:"), FILE_WARNING),
            ("a file's warning after the summary", DEPENDENTS + FILE_WARNING + "\r\n", FILE_WARNING),
            ("a file's warning in a report with no imports", DEPENDENTS_NONE + FILE_WARNING + "\r\n", FILE_WARNING),
            ("a full path's error before the dependency list",
             DEPENDENTS.replace("  Image has the following dependencies:",
                                "C:\\Program Files\\x\\HackRFSupport.dll : fatal error LNK1107: invalid or corrupt file"
                                "\r\n  Image has the following dependencies:"), "LNK1107"),
            ("a lower-case tool name", DEPENDENTS + "dumpbin : error LNK1104: cannot open file\r\n", "LNK1104"),
        )
        # The header reader refuses the same: a machine line read from part of the headers says nothing.
        header_cases = (
            ("a file's warning before the headers",
             HEADERS.replace("PE signature found", FILE_WARNING + "\r\nPE signature found"), FILE_WARNING),
            ("a file's warning after the summary", HEADERS + FILE_WARNING + "\r\n", FILE_WARNING),
            ("a tool's error", HEADERS + "DUMPBIN : fatal error LNK1106: invalid file or disk full\r\n", "LNK1106"),
        )
        readers = [(case, "Get-DumpbinDependents") for case in cases]
        readers += [(case, "Get-DumpbinMachine") for case in header_cases]
        for (label, text, words), reader in readers:
            with self.subTest(case=label, reader=reader):
                result, output = self.read_dumpbin(text, reader=reader)
                self.assertIsNone(result, output)
                self.assertIn("FAILED: ", output)
                self.assertIn(words, output)

    def test_isolated_process_runner(self):
        module = ROOT / "tools/windows/release_tree_checks.psm1"
        child = ("import os, sys; sys.stdout.write('out one\\r\\nout two\\r\\n'); sys.stderr.write('err\\r\\n');"
                 "print(repr([os.environ.get('SOAPY_SDR_ROOT'), os.environ.get('SOAPY_SDR_PLUGIN_PATH'),"
                 "os.environ.get('DSD_NEO_CONFIG'), os.environ.get('PATH'), os.listdir('.'), sys.argv[1:],"
                 "os.path.samefile(os.path.dirname(os.environ['APPDATA']) or '/', '.')]));"
                 "sys.exit(3)")
        env = dict(os.environ, SOAPY_SDR_ROOT="elsewhere", SOAPY_SDR_PLUGIN_PATH="elsewhere", DSD_NEO_CONFIG="x.ini",
                   APPDATA="elsewhere")
        rc, out, err = self.pwsh(RUNNER, "-Module", module, "-Program", sys.executable, "-Mode", child, env=env)
        self.assertEqual(rc, 0, out + err)
        run = json.loads(out.strip().splitlines()[-1])
        self.assertEqual(run["ExitCode"], 3)
        self.assertEqual(run["StdErr"], "err\n")
        self.assertTrue(run["StdOut"].startswith("out one\nout two\n"), run["StdOut"])
        self.assertIn("[None, None, None, 'only-this', [], ['a=b c'], True]", run["StdOut"])
        rc, out, err = self.pwsh(RUNNER, "-Module", module, "-Program", sys.executable,
                                 "-Mode", "import time; time.sleep(60)")
        self.assertEqual(rc, 1, out + err)
        self.assertIn("did not finish within 5 s", out)

    def write_dumpbin(self, tools, deps):
        (tools / "dumpbin").write_text(FAKE_DUMPBIN.format(python=sys.executable, deps=deps), encoding="utf-8")
        (tools / "dumpbin").chmod(0o755)

    def fake_tree(self):
        tools = self.work / "tools"
        tools.mkdir()
        self.write_dumpbin(tools, DEPENDENCIES)
        (tools / "cmake").write_text(FAKE_CMAKE.format(python=sys.executable, root=str(ROOT)), encoding="utf-8")
        (tools / "cmake").chmod(0o755)
        build = self.work / "build"
        (build / "apps/dsd-cli/Release").mkdir(parents=True)
        (build / "apps/dsd-cli/Release/dsd-neo.exe").write_bytes(pe_image(b"dsd-neo", dll=False))
        for directory, names in (("pffft-licenses", ("pffft-neo-README.md", "pffft-neo-LICENSE.txt", "pffft-LICENSE.txt")),
                                 ("tetra_crypto-licenses", ("tetra_crypto-LICENSE.txt",))):
            (build / directory).mkdir()
            for name in names:
                (build / directory / name).write_text(name + "\n")
        installed = self.work / "vcpkg_installed/x64-windows-dynamic-release"
        (installed / "bin").mkdir(parents=True)
        for name in INSTALLED_BIN:
            (installed / "bin" / name).write_bytes(pe_image(name.encode()))
        (installed / "share/portaudio").mkdir(parents=True)
        (installed / "share/portaudio/copyright").write_bytes(PORTAUDIO_COPYRIGHT)
        for port, text in PORT_COPYRIGHTS.items():
            (installed / "share" / port).mkdir(parents=True)
            (installed / "share" / port / "copyright").write_bytes(text)
        (installed / "include/SoapySDR").mkdir(parents=True)
        (installed / "include/SoapySDR/Version.h").write_text(
            '#pragma once\r\n#define SOAPY_SDR_API_VERSION 0x00080000\r\n#define SOAPY_SDR_ABI_VERSION "0.8"\r\n')
        modules = installed / "lib/SoapySDR/modules0.8"
        modules.mkdir(parents=True)
        for name in MODULE_FILES:
            (modules / name).write_bytes(pe_image(name.encode()))
        # vcpkg_copy_tools deploys the tool's DLLs beside it; the ZIP takes them from bin\ instead.
        (installed / "tools/soapysdr").mkdir(parents=True)
        (installed / "tools/soapysdr/SoapySDRUtil.exe").write_bytes(pe_image(b"SoapySDRUtil", dll=False))
        (installed / "tools/soapysdr/SoapySDR.dll").write_bytes(pe_image(b"tool-folder copy"))
        windows = self.work / "windows"
        (windows / "System32").mkdir(parents=True)
        (windows / "System32/KERNEL32.dll").write_bytes(pe_image(b"system"))
        self.program_files = self.work / "pf86"
        installer = self.program_files / "Microsoft Visual Studio/Installer"
        installer.mkdir(parents=True)
        (installer / "vswhere.exe").write_text(f"#!/bin/sh\necho '{self.work / 'vs'}'\n", encoding="utf-8")
        (installer / "vswhere.exe").chmod(0o755)
        self.crt = self.work / "vs/VC/Redist/MSVC/14.50.35719/x64/Microsoft.VC145.CRT"
        self.crt.mkdir(parents=True)
        for name in RUNTIME_DLLS:
            (self.crt / name).write_bytes(pe_image(name.encode()))
        # The developer shell of the toolset that built the tree: its compilers, as CMake records them, and the
        # variables it sets. Its runtime folder has a version of its own, which the installation's version files pair
        # with the toolset's, as the developer shell reads them.
        self.toolset = self.toolset_folder(self.work / "vs", "14.51.36231")
        self.version_files(self.work / "vs", "14.51.36231", "14.50.35719")
        self.shell = {"VCToolsInstallDir": f"{self.toolset}/", "VCToolsRedistDir": f"{self.crt.parent.parent}/"}
        self.installed = installed
        self.write_cache(build, self.toolset)
        return tools, build, installed, windows

    def toolset_folder(self, install, version):
        """A Visual Studio installation's toolset folder VC/Tools/MSVC/<version> with its compilers."""
        toolset = install / "VC/Tools/MSVC" / version
        (toolset / "bin/Hostx64/x64").mkdir(parents=True, exist_ok=True)
        for name in ("cl.exe", "link.exe"):
            (toolset / "bin/Hostx64/x64" / name).write_bytes(pe_image(name.encode(), dll=False))
        return toolset

    def version_files(self, install, tools_version, redist_version, name="default"):
        """The version files in VC/Auxiliary/Build that pair a toolset with its runtime folder."""
        folder = install / "VC/Auxiliary/Build"
        folder.mkdir(parents=True, exist_ok=True)
        (folder / f"Microsoft.VCToolsVersion.{name}.txt").write_text(tools_version + "\r\n")
        (folder / f"Microsoft.VCRedistVersion.{name}.txt").write_text(redist_version + "\r\n")

    def write_cache(self, build, toolset, installed=None, compiler=None):
        """The CMakeCache.txt of a build whose compilers are toolset's cl.exe, as CMake records the preset's cl, and
        whose vcpkg tree is installed: its VCPKG_INSTALLED_DIR and its triplet."""
        compiler = compiler or f"{toolset}/bin/Hostx64/x64/cl.exe"
        installed = installed or self.installed
        (build / "CMakeCache.txt").write_text(
            "# This is the CMakeCache file.\r\n"
            f"CMAKE_CXX_COMPILER:STRING={compiler}\r\nCMAKE_CXX_COMPILER_LAUNCHER:STRING=sccache\r\n"
            f"CMAKE_C_COMPILER:STRING={compiler}\r\nCMAKE_LINKER:FILEPATH={toolset}/bin/Hostx64/x64/link.exe\r\n"
            f"VCPKG_INSTALLED_DIR:PATH={installed.parent}\r\nVCPKG_TARGET_TRIPLET:STRING={installed.name}\r\n"
            "VCPKG_TARGET_TRIPLET-ADVANCED:INTERNAL=1\r\n")

    def write_program(self, path, text):
        path.write_text(text.format(python=sys.executable), encoding="utf-8")
        path.chmod(0o755)

    def python_calls(self, tools):
        return [json.loads(line) for line in (tools / "python.log").read_text(encoding="utf-8").splitlines()]

    def stage(self, tools, build, installed, windows, repo=ROOT, folder="dsd-neo-msvc", kit=None):
        stage = self.work / "dist" / folder
        env = dict(os.environ, PATH=str(tools), SystemRoot=str(windows))
        env["ProgramFiles(x86)"] = str(self.program_files)
        for name in ("VCToolsInstallDir", "VCToolsRedistDir"):
            env.pop(name, None)
        env.update(self.shell)
        rc, out, err = self.pwsh(STAGE, "-Script", repo / "tools/windows/stage_release_tree.ps1", "-Build", build,
                                 "-Stage", stage, "-Installed", installed, *(["-QtKit", kit] if kit else []), env=env)
        return rc, out + err, stage

    def test_stage_release_tree(self):
        tools, build, installed, windows = self.fake_tree()
        rc, output, stage = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 0, output)
        bin_files = sorted(p.name for p in (stage / "bin").iterdir())
        self.assertEqual(bin_files, sorted(["dsd-neo.exe", "SoapySDRUtil.exe", "dlls-manifest.txt"]
                                           + [n for n in INSTALLED_BIN if n != "unused.dll"] + list(RUNTIME_DLLS)))
        for name in RUNTIME_DLLS:
            self.assertEqual((stage / "bin" / name).read_bytes(), (self.crt / name).read_bytes())
        self.assertEqual((stage / "bin/SoapySDR.dll").read_bytes(), pe_image(b"SoapySDR.dll"))
        self.assertEqual(sorted(p.relative_to(stage).as_posix() for p in (stage / "lib").rglob("*")),
                         ["lib/SoapySDR", "lib/SoapySDR/modules0.8"]
                         + sorted(f"lib/SoapySDR/modules0.8/{m}" for m in MODULE_FILES))
        licenses = stage / "share/doc/dsd-neo/licenses"
        for source, shipped in WINDOWS_NOTICES.items():
            self.assertEqual((licenses / shipped).read_bytes(), (ROOT / source).read_bytes(), shipped)
        self.assertEqual((licenses / "BSL-1.0.txt").read_bytes(), (ROOT / "LICENSES/BSL-1.0.txt").read_bytes())
        # A library vcpkg builds from its own port: the ZIP carries the copyright file the port installs, and the
        # notices of its pinned sources from the repository (codec2's kiss_fft and Mozilla notices, libsndfile's GSM
        # 06.10, ALAC and G.72x terms, the holders of Opus's x86 code, OpenSSL's AUTHORS.md and KISA's terms).
        self.assertEqual((licenses / "portaudio-copyright.txt").read_bytes(), PORTAUDIO_COPYRIGHT)
        for port, text in PORT_COPYRIGHTS.items():
            self.assertEqual((licenses / f"{port}-copyright.txt").read_bytes(), text)
        for name in ("portaudio.dll", "codec2.dll", "sndfile.dll", "opus.dll", "libcrypto-3-x64.dll"):
            shipped = ""
            for notice, source in VCPKG_LIBRARY_NOTICES[name].items():
                with self.subTest(file=name, notice=notice):
                    if source.startswith("repo:"):
                        self.assertEqual((licenses / notice).read_bytes(), (ROOT / source[5:]).read_bytes())
                        shipped += (licenses / notice).read_text(encoding="utf-8") + "\n"
            for words in VCPKG_LIBRARY_WORDS[name]:
                with self.subTest(file=name, words=words):
                    self.assertIn(words, shipped)
        # The Visual C++ runtime the tree carries comes with Microsoft's terms for it.
        self.assertEqual((stage / "share/doc/dsd-neo" / RUNTIME_NOTICE).read_bytes(),
                         (ROOT / RUNTIME_NOTICE_SOURCE).read_bytes())
        # The tree records the SHA-256 of each notice it carries that no record reviews: those from the build tree,
        # vcpkg and the legal component, and the notices every tree carries that no record lists.
        docs = stage / "share/doc/dsd-neo"
        expected = [f"{notice_hash((docs / name).read_bytes())}  {name}"
                    for name, (_, reviewed) in release_notices(stage).items() if reviewed is None]
        self.assertEqual((docs / NOTICE_MANIFEST).read_text(encoding="utf-8").splitlines(), expected)
        for name in ("licenses/portaudio-copyright.txt", "licenses/pffft-LICENSE.txt", "licenses/mbelib-neo/ISC.txt",
                     "COPYRIGHT", "legal/components.json"):
            self.assertTrue(any(line.endswith("  " + name) for line in expected), name)
        self.assertFalse(any(line.endswith("  licenses/portaudio-NOTICES.txt") for line in expected))
        log = normalized((tools / "cmake.log").read_text(encoding="utf-8"))
        self.assertEqual(log, f"--install {build} --prefix {stage} --component legal\n")

    def window_build(self, tools, build):
        """The window in the fake build tree, and a Qt kit whose windeployqt lays out WINDOW_FILES."""
        (build / "apps/dsd-gui").mkdir()
        (build / "apps/dsd-gui/dsd-neo-gui.exe").write_bytes(pe_image(b"dsd-neo-gui", dll=False))
        (build / "qt-source").mkdir()
        (build / "qt-source/qt-source.txt").write_text("where Qt's source is\n")
        self.write_dumpbin(tools, dict(DEPENDENCIES, **WINDOW_DEPENDENCIES))
        (tools / "python3").symlink_to(sys.executable)
        (self.crt / "MSVCP140_2.dll").write_bytes(pe_image(b"MSVCP140_2.dll"))
        kit = self.work / "qt kit"
        for name, imports in WINDOW_FILES.items():
            path = kit / "deploy" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(pe_image(name.encode()) if imports else b"a file of Qt's\n")
        (kit / "bin").mkdir()
        self.write_program(kit / "bin/windeployqt.exe", FAKE_WINDEPLOYQT)
        return kit

    def test_stage_release_tree_with_the_window(self):
        tools, build, installed, windows = self.fake_tree()
        kit = self.window_build(tools, build)
        rc, output, stage = self.stage(tools, build, installed, windows, folder="Radio [new]", kit=kit)
        self.assertEqual(rc, 0, output)
        for name in WINDOW_FILES:
            self.assertEqual((stage / "bin" / name).read_bytes(), (kit / "deploy" / name).read_bytes(), name)
        self.assertEqual((stage / "bin/dsd-neo-gui.exe").read_bytes(), pe_image(b"dsd-neo-gui", dll=False))
        self.assertEqual((stage / "README-windows.txt").read_bytes(), read_bytes("packaging/windows/README-windows.txt"))
        # The runtime DLLs only a plugin of Qt's asks for come from the toolset too.
        self.assertEqual((stage / "bin/MSVCP140_2.dll").read_bytes(), (self.crt / "MSVCP140_2.dll").read_bytes())
        # Qt's tool sees the kit and Windows alone, and is told what a release leaves out.
        called = json.loads((kit / "bin/called.json").read_text())
        self.assertEqual(called["path"], f"{kit}/bin;{windows}/System32;{windows}")
        for option in ("--release", "--no-translations", "--no-compiler-runtime", "--no-opengl-sw",
                       "--no-system-d3d-compiler", "--no-system-dxc-compiler"):
            self.assertIn(option, called["args"])
        self.assertIn("qmltooling", called["args"][called["args"].index("--skip-plugin-types") + 1])
        self.assertEqual(Path(called["args"][called["args"].index("--qmldir") + 1]).resolve(), (ROOT / "src/ui/qt/qml").resolve())
        # The notices of the window's Qt and fonts, and the index the Licenses screen reads, which names every other file.
        docs = stage / "share/doc/dsd-neo"
        self.assertEqual((docs / "licenses/Qt-SOURCE.txt").read_text(), "where Qt's source is\n")
        self.assertEqual((docs / "licenses/Qt-NOTICES.txt").read_bytes(), (ROOT / "packaging/qt/Qt-NOTICES.txt").read_bytes())
        self.assertTrue((docs / "licenses/ibm-plex-OFL-1.1.txt").is_file())
        index = (docs / "notice-index.txt").read_text(encoding="utf-8").splitlines()
        self.assertEqual(sorted(index), sorted(p.relative_to(docs).as_posix() for p in docs.rglob("*")
                                               if p.is_file() and p.name != "notice-index.txt"))
        self.assertIn(NOTICE_MANIFEST, index)

    def test_stage_release_tree_refuses_a_window_it_cannot_vouch_for(self):
        tools, build, installed, windows = self.fake_tree()
        kit = self.window_build(tools, build)
        deploy, bin_dir = kit / "deploy", self.work / "dist/dsd-neo-msvc/bin"

        def put(name, data):
            return lambda: (deploy / name).write_bytes(data), lambda: (deploy / name).unlink()

        def hold(path):
            return lambda: path.rename(self.work / "held"), lambda: (self.work / "held").rename(path)

        cases = (
            ("Qt's tool fails", put("../bin/fail", b""), ("windeployqt failed (exit 1)", "Unable to find the platform plugin.")),
            ("Qt's tool leaves out a DLL", hold(deploy / "Qt6Core.dll"), ("Missing DLL dependencies", "Qt6Core.dll (imported by")),
            ("no window was built", hold(build / "apps/dsd-gui/dsd-neo-gui.exe"), ("dsd-neo-gui.exe not found under",)),
            ("no directions to Qt's source", hold(build / "qt-source/qt-source.txt"), ("licenses/Qt-SOURCE.txt of qt-windows",)),
            ("a runtime DLL beside a QML plugin", put("qml/QtQuick/MSVCP140.dll", pe_image(b"another toolset's")),
             ("Visual C++ runtime DLLs outside", str(bin_dir / "qml/QtQuick/MSVCP140.dll"))),
            ("a debug runtime DLL beside a plugin", put("plugins/platforms/VCRUNTIME140D.dll", pe_image(b"debug")),
             ("Visual C++ runtime DLLs outside", str(bin_dir / "plugins/platforms/VCRUNTIME140D.dll"))),
            ("a plugin no record names", put("plugins/platforms/qextra.dll", pe_image(b"extra")),
             ("No component record", str(bin_dir / "plugins/platforms/qextra.dll"))),
        )
        for label, (break_it, repair), words in cases:
            with self.subTest(case=label):
                break_it()
                rc, output, stage = self.stage(tools, build, installed, windows, kit=kit)
                repair()
                shutil.rmtree(stage)
                self.assertEqual(rc, 1, output)
                for word in words:
                    self.assertIn(word, output)

    def scripts_repo(self, *scripts):
        """A repository of the named scripts and what they read, whose other scripts a test writes itself."""
        repo = self.work / "repo"
        (repo / "tools/windows").mkdir(parents=True)
        for name in ("windows/release_tree_checks.psm1", "ci-dependency-pins.env", *scripts):
            shutil.copyfile(ROOT / "tools" / name, repo / "tools" / name)
        tools = self.work / "tools"
        tools.mkdir()
        return repo, tools

    def test_package_release(self):
        repo, tools = self.scripts_repo("windows/package_release.ps1")
        self.write_program(tools / "python", FAKE_PYTHON)
        (repo / "tools/windows/stage_release_tree.ps1").write_text(
            "param($BuildDir, $StageDir, $InstalledDir, $QtKit)\n"
            "New-Item -ItemType Directory -Force -Path (Join-Path $StageDir 'bin/qml') | Out-Null\n"
            "Copy-Item -LiteralPath (Join-Path $BuildDir 'qt-source/qt-source.txt') -Destination (Join-Path $StageDir 'bin/qml')\n"
            "Write-Host \"stage $InstalledDir $QtKit\"\n")
        (repo / "tools/windows/verify_release_tree.ps1").write_text(
            "param($Root, $QtKit)\n"
            "Write-Host \"verify $Root $QtKit $(Get-Content -LiteralPath (Join-Path $Root 'bin/qml/qt-source.txt'))\"\n"
            "if ($env:DSD_TEST_REFUSE -and $Root -match 'dsd-neo-msvc-[0-9a-f]{32}') { throw 'the unpacked ZIP is refused' }\n"
            "$global:LASTEXITCODE = 7\n")
        for name in ("build", "kit", "temp"):
            (self.work / name).mkdir()
        archive = self.work / "dist/dsd-neo-1.zip"
        run = WHOLE_ERROR.format(params="$Script, $Work", call=(
            "& $Script -BuildDir $Work/build -InstalledDir installed -QtKit $Work/kit -StageDir $Work/stage "
            "-Zip $Work/dist/dsd-neo-1.zip -DsdSource https://example.org/tree/1"))
        env = dict(os.environ, PATH=str(tools), RUNNER_TEMP=str(self.work / "temp"))
        rc, out, err = self.pwsh(run, repo / "tools/windows/package_release.ps1", self.work, env=env)
        self.assertEqual(rc, 0, out + err)
        version = pins()["ANDROID_QT_VERSION"]
        self.assertEqual(self.python_calls(tools), [[
            "qt_source_directions.py", "directions", "--qt-version", version, "--qt-kit", f"{self.work}/kit", "--system",
            "windows", "--package", "dsd-neo-1.zip", "--dsd-source", "https://example.org/tree/1", "--output",
            f"{self.work}/build/qt-source/qt-source.txt"]])
        # The same directions are inside the ZIP and beside it.
        self.assertEqual(Path(f"{archive}.qt-source.txt").read_text(), "directions for dsd-neo-1.zip\n")
        with zipfile.ZipFile(archive) as unpacked:
            self.assertEqual(unpacked.read("bin/qml/qt-source.txt").decode(), "directions for dsd-neo-1.zip\n")
        checked = re.findall(r"(?m)^verify (\S+) (\S+) directions for dsd-neo-1\.zip$", out)
        self.assertEqual([kit for _, kit in checked], [f"{self.work}/kit"] * 2, out)
        self.assertEqual(checked[0][0], f"{self.work}/stage")
        self.assertRegex(checked[1][0], rf"^{re.escape(str(self.work))}/temp/dsd-neo-msvc-[0-9a-f]{{32}}$")
        self.assertEqual(list((self.work / "temp").iterdir()), [])
        # What the unpacked ZIP fails stops the job, and nothing stays behind.
        shutil.rmtree(self.work / "stage")
        rc, out, err = self.pwsh(run, repo / "tools/windows/package_release.ps1", self.work,
                                 env=dict(env, DSD_TEST_REFUSE="1"))
        self.assertNotEqual(rc, 0, out + err)
        self.assertIn("the unpacked ZIP is refused", out + err)
        self.assertEqual(list((self.work / "temp").iterdir()), [])

    def test_build_release(self):
        repo, tools = self.scripts_repo("windows/build_release.ps1")
        (repo / "tools/check_release_hardening.ps1").write_text('param($Artifact)\nWrite-Host "hardening $Artifact"\n')
        self.write_program(tools / "cmake", "#!{python} -IS\nimport os, sys\nprint('cmake', os.getcwd(), *sys.argv[1:], sep='|')\n"
                           "sys.exit(3 if os.environ.get('DSD_TEST_FAIL') == sys.argv[1] else 0)\n")
        for kit in ("kit", "kit-old"):
            for package in ("Qt6", "Qt6Core", "Qt6Quick"):
                (self.work / kit / "lib/cmake" / package).mkdir(parents=True)
        cache = repo / "build/win-msvc-release/CMakeCache.txt"
        cache.parent.mkdir(parents=True)

        def write_cache(**folders):
            # As CMake writes it: a line without a value, or for a package not found, says nothing of the kit used.
            found = dict({"Qt6": "kit", "Qt6Core": "kit", "Qt6Quick": "kit"}, **folders)
            lines = [f"{name}_DIR:PATH={self.work}/{kit}/lib/cmake/{name}" for name, kit in found.items() if kit]
            lines += ["Qt6QmlTools_DIR:PATH=Qt6QmlTools_DIR-NOTFOUND", "Qt6Empty_DIR:PATH=", "CURL_DIR:PATH=/usr/lib/CURL"]
            cache.write_text("".join(line + "\n" for line in lines))

        write_cache()
        run = WHOLE_ERROR.format(params="$Script, $Kit", call="& $Script -QtKit $Kit -CompilerLauncher sccache")
        env = dict(os.environ, PATH=str(tools))
        rc, out, err = self.pwsh(run, repo / "tools/windows/build_release.ps1", self.work / "kit", env=env)
        self.assertEqual(rc, 0, out + err)
        configure, build, *checks = out.splitlines()
        folder, *options = configure.removeprefix("cmake|").split("|")
        self.assertEqual(Path(folder).resolve(), repo.resolve())
        self.assertEqual(options[:2], ["--preset", "win-msvc-release"])
        for option in ("-DDSD_ENABLE_NATIVE=OFF", "-DDSD_ENABLE_QT_UI=ON", f"-DCMAKE_PREFIX_PATH={self.work}/kit",
                       "-DCMAKE_C_COMPILER_LAUNCHER=sccache", "-DCMAKE_CXX_COMPILER_LAUNCHER=sccache",
                       "-DDSD_REQUIRE_RTLSDR=ON", "-DDSD_REQUIRE_AIRSPY=ON", "-DDSD_REQUIRE_SOAPYSDR=ON"):
            self.assertIn(option, options)
        self.assertTrue(build.endswith("|--build|--preset|win-msvc-release"), build)
        self.assertEqual(checks, ["hardening build/win-msvc-release/apps/dsd-cli/dsd-neo.exe",
                                  "hardening build/win-msvc-release/apps/dsd-gui/dsd-neo-gui.exe"])
        for step, words in (("--preset", "could not configure"), ("--build", "did not build")):
            rc, out, err = self.pwsh(run, repo / "tools/windows/build_release.ps1", self.work / "kit",
                                     env=dict(env, DSD_TEST_FAIL=step))
            self.assertNotEqual(rc, 0)
            self.assertIn(words, out + err)
            self.assertNotIn("hardening", out)
        # CMake keeps the Qt a build folder already knows, whatever kit it is given now. A folder whose name only
        # starts like the kit's is another one.
        for label, folders, words in (
                ("another kit", {"Qt6": "kit-old", "Qt6Core": "kit-old"}, ("Qt6_DIR = ", "Qt6Core_DIR = ")),
                ("one module of another kit", {"Qt6Quick": "kit-old"}, ("Qt6Quick_DIR = ",)),
                ("a kit that is gone", {"Qt6Core": "gone"}, ("Qt6Core_DIR = ",)),
                ("no Qt", {"Qt6": None}, ("names no Qt6_DIR",))):
            with self.subTest(case=label):
                write_cache(**folders)
                rc, out, err = self.pwsh(run, repo / "tools/windows/build_release.ps1", self.work / "kit", env=env)
                self.assertNotEqual(rc, 0, out + err)
                self.assertNotIn("|--build|", out)
                for word in words:
                    self.assertIn(word, out + err)
        # Another spelling of the same folder is the same kit.
        write_cache()
        cache.write_text(cache.read_text().replace(f"{self.work}/kit/lib", f"{self.work}/kit-old/..\\kit\\lib"))
        rc, out, err = self.pwsh(run, repo / "tools/windows/build_release.ps1", self.work / "kit", env=env)
        self.assertEqual(rc, 0, out + err)

    def test_stage_release_tree_in_a_folder_with_brackets(self):
        # PowerShell reads [ ] in a -Path as a wildcard: staging into a folder such as "Radio [new]" must take the
        # folder, the binaries it stages and the DLLs it lists literally.
        tools, build, installed, windows = self.fake_tree()
        rc, output, stage = self.stage(tools, build, installed, windows, folder="Radio [new]")
        self.assertEqual(rc, 0, output)
        manifest = (stage / "bin/dlls-manifest.txt").read_text(encoding="utf-8-sig").split()
        self.assertEqual(sorted(manifest), sorted(p.name for p in (stage / "bin").glob("*.dll")))
        self.assertIn("SoapySDR.dll", manifest)

    def test_stage_release_tree_needs_an_empty_folder(self):
        tools, build, installed, windows = self.fake_tree()
        stage = self.work / "dist/dsd-neo-msvc"
        stage.mkdir(parents=True)
        rc, output, _ = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 0, output)
        # A second staging into the same folder would keep the first run's DLLs: the runtime staging keeps a DLL
        # already in bin\, so a module from the new run would ship beside the old hackrf.dll.
        (installed / "bin/hackrf.dll").write_bytes(pe_image(b"a newer hackrf.dll"))
        rc, output, _ = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn(f"is not empty: {stage}", output)
        self.assertEqual((stage / "bin/hackrf.dll").read_bytes(), pe_image(b"hackrf.dll"))

    def test_stage_release_tree_refusals(self):
        tools, build, installed, windows = self.fake_tree()
        modules = installed / "lib/SoapySDR/modules0.8"
        cases = (
            ("an unexpected module", lambda: (modules / "SoapyRemoteSupport.dll").write_bytes(b"MZ"),
             lambda: (modules / "SoapyRemoteSupport.dll").unlink(), "SoapyRemoteSupport.dll"),
            ("a missing module", lambda: (modules / "HackRFSupport.dll").rename(self.work / "held.dll"),
             lambda: (self.work / "held.dll").rename(modules / "HackRFSupport.dll"), "HackRFSupport.dll"),
            ("no SoapySDRUtil", lambda: (installed / "tools/soapysdr/SoapySDRUtil.exe").rename(self.work / "u.exe"),
             lambda: (self.work / "u.exe").rename(installed / "tools/soapysdr/SoapySDRUtil.exe"),
             "SoapySDRUtil.exe not found"),
            ("no ABI version", lambda: (installed / "include/SoapySDR/Version.h").write_text("#pragma once\n"),
             lambda: None, "No SOAPY_SDR_ABI_VERSION"),
        )
        for label, break_tree, repair, message in cases:
            with self.subTest(case=label):
                break_tree()
                rc, output, stage = self.stage(tools, build, installed, windows)
                self.assertEqual(rc, 1, output)
                self.assertIn(message, output)
                repair()
                shutil.rmtree(stage, ignore_errors=True)
        (installed / "include/SoapySDR/Version.h").write_text('#define SOAPY_SDR_ABI_VERSION "0.8"\n')
        # A staged library whose notice is not where its record says, and a staged DLL no record lists.
        copyright = installed / "share/portaudio/copyright"
        copyright.unlink()
        rc, output, stage = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn(f"licenses/portaudio-copyright.txt of portaudio comes from {copyright}", output)
        copyright.write_bytes(PORTAUDIO_COPYRIGHT)
        shutil.rmtree(stage)
        (installed / "bin/vendor.dll").write_bytes(pe_image(b"vendor"))
        self.write_dumpbin(tools, dict(DEPENDENCIES, **{"dsd-neo.exe": DEPENDENCIES["dsd-neo.exe"] + ["vendor.dll"]}))
        rc, output, stage = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn("No component record", output)
        self.assertIn(str(stage / "bin/vendor.dll"), output)
        self.write_dumpbin(tools, DEPENDENCIES)
        shutil.rmtree(stage)
        # A module DLL the staging cannot find in bin\ or vcpkg's bin\ stops it, as for dsd-neo.exe.
        (installed / "bin/hackrf.dll").unlink()
        rc, output, _ = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn("Missing DLL dependencies", output)
        self.assertIn("hackrf.dll", output)

    def test_stage_release_tree_keeps_notice_sources_in_their_roots(self):
        # A record's repo: or build: source names a file inside the repository or the build tree: staging refuses one
        # that climbs out of it, even to a file that exists. The staging reads the inventory of the repository its
        # script is in, so the script runs from a copy whose other folders are the repository's.
        tools, build, installed, windows = self.fake_tree()
        repo = self.work / "repo"
        (repo / "tools").mkdir(parents=True)
        shutil.copytree(ROOT / "tools/windows", repo / "tools/windows")
        shutil.copytree(ROOT / "legal", repo / "legal")
        for entry in ROOT.iterdir():
            if entry.name not in ("tools", "legal", ".git"):
                (repo / entry.name).symlink_to(entry)
        (self.work / "outside.txt").write_text("not a notice of the release\n")
        components = repo / "legal/components.json"
        original = components.read_text(encoding="utf-8")
        for source in ("build:../outside.txt", "repo:../outside.txt", "repo:legal/../../outside.txt",
                       "build:./../outside.txt", "repo:legal//components.json"):
            with self.subTest(source=source):
                shutil.rmtree(self.work / "dist", ignore_errors=True)
                inventory = json.loads(original)
                portaudio = next(c for c in inventory["components"] if c["id"] == "portaudio")
                portaudio["windows_release"]["notices"]["licenses/outside.txt"] = source
                components.write_text(json.dumps(inventory), encoding="utf-8")
                rc, output, stage = self.stage(tools, build, installed, windows, repo=repo)
                self.assertEqual(rc, 1, output)
                self.assertIn(f"names a source outside its root: '{source}'", output)
                self.assertFalse((stage / "share/doc/dsd-neo/licenses/outside.txt").exists())
        components.write_text(original, encoding="utf-8")
        shutil.rmtree(self.work / "dist", ignore_errors=True)
        rc, output, _ = self.stage(tools, build, installed, windows, repo=repo)
        self.assertEqual(rc, 0, output)

    def test_stage_release_tree_checks_the_text_of_repository_notices(self):
        # A notice staging takes from the repository must hold the text its record reviewed (notice_sha256, CRLF
        # folded to LF): a checkout whose notice changed since the review does not ship. The staging reads the
        # repository its script is in, so the script runs from a copy whose notice files can change.
        tools, build, installed, windows = self.fake_tree()
        repo = self.work / "repo"
        (repo / "tools").mkdir(parents=True)
        shutil.copytree(ROOT / "tools/windows", repo / "tools/windows")
        for name in ("legal", "packaging"):
            shutil.copytree(ROOT / name, repo / name)
        for entry in ROOT.iterdir():
            if entry.name not in ("tools", "legal", "packaging", ".git"):
                (repo / entry.name).symlink_to(entry)
        notice = repo / "packaging/windows/portaudio-NOTICES.txt"
        original = notice.read_bytes()
        # Windows line endings in the checkout hold the same text.
        notice.write_bytes(original.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
        rc, output, stage = self.stage(tools, build, installed, windows, repo=repo)
        self.assertEqual(rc, 0, output)
        shutil.rmtree(self.work / "dist")
        notice.write_bytes(original + b"A line added after the review.\n")
        rc, output, stage = self.stage(tools, build, installed, windows, repo=repo)
        self.assertEqual(rc, 1, output)
        self.assertIn(f"{stage / 'share/doc/dsd-neo/licenses/portaudio-NOTICES.txt'}: SHA-256", output)
        self.assertIn("not the reviewed", output)
        # Two records that put different texts under one name: whichever staging copied last would ship.
        notice.write_bytes(original)
        shutil.rmtree(self.work / "dist")
        components = repo / "legal/components.json"
        inventory = json.loads(components.read_text(encoding="utf-8"))
        opus = next(c for c in inventory["components"] if c["id"] == "opus")
        opus["windows_release"]["notices"]["licenses/portaudio-NOTICES.txt"] = "repo:LICENSES/opus-NOTICES.txt"
        components.write_text(json.dumps(inventory), encoding="utf-8")
        rc, output, stage = self.stage(tools, build, installed, windows, repo=repo)
        self.assertEqual(rc, 1, output)
        # Whichever record staging reads first, the refusal names both files.
        self.assertIn("The notice licenses/portaudio-NOTICES.txt comes from both ", output)
        self.assertIn(", whose texts differ", output)
        for source in (notice, repo / "LICENSES/opus-NOTICES.txt"):
            self.assertIn(str(source), output)

    def test_stage_release_tree_takes_the_runtime_from_the_toolset(self):
        # The Visual C++ runtime comes from the toolset's redistributable folder, the files Microsoft's terms cover
        # (legal/components.json, msvc-runtime), not from a copy vcpkg's bin\ or the build machine's System32 holds.
        tools, build, installed, windows = self.fake_tree()
        for name in RUNTIME_DLLS:
            (installed / "bin" / name).write_bytes(pe_image(b"vcpkg copy"))
            (windows / "System32" / name).write_bytes(pe_image(b"system copy"))
        rc, output, stage = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 0, output)
        for name in RUNTIME_DLLS:
            self.assertEqual((stage / "bin" / name).read_bytes(), pe_image(name.encode()), name)
        shutil.rmtree(stage)
        (self.crt / "MSVCP140.dll").unlink()
        rc, output, _ = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn("MSVCP140.dll (imported by", output)
        self.assertIn(f"not in the Visual C++ runtime folder {self.crt}", output)


    def test_stage_release_tree_needs_the_developer_shell_of_the_build(self):
        # The runtime the release carries is that of the toolset that built it: staging takes it from the developer
        # shell's VCToolsRedistDir, so the build's compilers must be that shell's, under its VCToolsInstallDir, and
        # that runtime folder must be the one the same installation pairs with that toolset.
        tools, build, installed, windows = self.fake_tree()
        shell = dict(self.shell)
        older = self.toolset_folder(self.work / "vs", "14.44.35207")
        # A folder whose name starts like the toolset's, and a folder in the toolset that links out of it.
        lookalike = self.toolset_folder(self.work / "vs", "14.51.36231-old")
        (self.toolset / "bin/Hostx64/arm64").symlink_to(older / "bin/Hostx64/x64", target_is_directory=True)
        # Another Visual Studio installation with the same toolset and its runtime, and another runtime folder of this
        # installation that its version files do not pair with the toolset.
        other_install = self.work / "vs-other"
        self.toolset_folder(other_install, "14.51.36231")
        self.version_files(other_install, "14.51.36231", "14.50.35719")
        other_crt = other_install / "VC/Redist/MSVC/14.50.35719/x64/Microsoft.VC145.CRT"
        older_crt = self.work / "vs/VC/Redist/MSVC/14.44.35112/x64/Microsoft.VC143.CRT"
        for crt in (other_crt, older_crt):
            crt.mkdir(parents=True)
            for name in RUNTIME_DLLS:
                (crt / name).write_bytes(pe_image(b"another runtime"))
        versions = self.work / "vs/VC/Auxiliary/Build"
        cases = (
            ("built with another toolset", lambda: self.write_cache(build, older),
             [f"was built with {older}/bin/Hostx64/x64/cl.exe", self.shell["VCToolsInstallDir"]]),
            ("built with a toolset whose name starts like the shell's", lambda: self.write_cache(build, lookalike),
             [f"was built with {lookalike}/bin/Hostx64/x64/cl.exe", self.shell["VCToolsInstallDir"]]),
            ("built with another toolset's compiler linked into the shell's",
             lambda: self.write_cache(build, self.toolset, compiler=f"{self.toolset}/bin/Hostx64/arm64/cl.exe"),
             [f"was built with {self.toolset}/bin/Hostx64/arm64/cl.exe "
              f"({os.path.realpath(older / 'bin/Hostx64/x64/cl.exe')})"]),
            ("built with a compiler not on this machine",
             lambda: self.write_cache(build, self.work / "vs/VC/Tools/MSVC/14.29.30133"),
             ["14.29.30133/bin/Hostx64/x64/cl.exe, which is not on this machine"]),
            ("no VCToolsRedistDir", lambda: self.shell.pop("VCToolsRedistDir"), ["VCToolsRedistDir is not set"]),
            ("no VCToolsInstallDir", lambda: self.shell.pop("VCToolsInstallDir"), ["VCToolsInstallDir is not set"]),
            ("no CMake cache", lambda: (build / "CMakeCache.txt").unlink(), ["No CMakeCache.txt in"]),
            ("the runtime of another installation",
             lambda: self.shell.update(VCToolsRedistDir=f"{other_crt.parent.parent}/"),
             ["is not in the Visual Studio installation of VCToolsInstallDir", str(other_crt.parent.parent)]),
            ("the runtime of another toolset of the installation",
             lambda: self.shell.update(VCToolsRedistDir=f"{older_crt.parent.parent}/"),
             ["is runtime 14.44.35112, which no Microsoft.VCRedistVersion.*.txt", "toolset 14.51.36231"]),
            ("version files that pair the toolset with another runtime",
             lambda: self.version_files(self.work / "vs", "14.51.36231", "14.44.35112"),
             ["is runtime 14.50.35719, which no Microsoft.VCRedistVersion.*.txt"]),
            ("no version files", lambda: shutil.rmtree(versions),
             ["No Microsoft.VCToolsVersion.*.txt", "names the toolset 14.51.36231"]),
        )
        for label, break_shell, words in cases:
            with self.subTest(case=label):
                break_shell()
                try:
                    rc, output, stage = self.stage(tools, build, installed, windows)
                    self.assertEqual(rc, 1, output)
                    for word in words:
                        self.assertIn(word, output)
                    self.assertFalse((stage / "bin/VCRUNTIME140.dll").exists(), output)
                finally:
                    self.shell = dict(shell)
                    self.write_cache(build, self.toolset)
                    self.version_files(self.work / "vs", "14.51.36231", "14.50.35719")
                    shutil.rmtree(self.work / "dist/dsd-neo-msvc", ignore_errors=True)
        # A cache that spells the toolset's folder with backslashes, as on Windows, names the same compilers.
        cache = build / "CMakeCache.txt"
        cache.write_text(cache.read_text().replace(f"{self.toolset}/bin/Hostx64/x64/",
                                                   f"{self.toolset}\\bin\\Hostx64\\x64\\"))
        rc, output, _ = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 0, output)
        shutil.rmtree(self.work / "dist/dsd-neo-msvc")
        # So does a cache that reaches the toolset through another path to the same folder: on Windows a short 8.3
        # name (C:/PROGRA~1/Microsoft Visual Studio/...) or a junction, here a symbolic link standing in for them.
        alias = self.work / "PROGRA~1"
        alias.symlink_to(self.work / "vs", target_is_directory=True)
        self.write_cache(build, alias / "VC/Tools/MSVC/14.51.36231")
        rc, output, stage = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 0, output)
        self.assertEqual((stage / "bin/VCRUNTIME140.dll").read_bytes(), (self.crt / "VCRUNTIME140.dll").read_bytes())
        shutil.rmtree(self.work / "dist/dsd-neo-msvc")
        # And a developer shell that names its folders through that other path.
        self.write_cache(build, self.toolset)
        self.shell = {"VCToolsInstallDir": f"{alias}/VC/Tools/MSVC/14.51.36231/",
                      "VCToolsRedistDir": f"{alias}/VC/Redist/MSVC/14.50.35719/"}
        rc, output, _ = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 0, output)

    def test_stage_release_tree_takes_the_vcpkg_tree_of_the_build(self):
        # The vcpkg tree must be the one the build was configured with (VCPKG_INSTALLED_DIR and VCPKG_TARGET_TRIPLET in
        # its CMakeCache.txt): another workspace's tree of the same triplet, or another triplet's, would pair this
        # build's dsd-neo.exe with another build's modules and DLLs. Nothing is staged then.
        tools, build, installed, windows = self.fake_tree()
        other_workspace = self.work / "other-workspace/vcpkg_installed" / installed.name
        other_triplet = installed.parent / "x64-windows-dynamic"
        for copy in (other_workspace, other_triplet):
            shutil.copytree(installed, copy, symlinks=True)
        cache = build / "CMakeCache.txt"
        cases = (
            ("another workspace's tree", other_workspace, lambda: None,
             [f"{other_workspace} is not the vcpkg tree {build} was built against ({installed}, from VCPKG_INSTALLED_DIR and VCPKG_TARGET_TRIPLET"]),
            ("another triplet's tree", other_triplet, lambda: None,
             [f"{other_triplet} is not the vcpkg tree {build} was built against ({installed}, from VCPKG_INSTALLED_DIR and VCPKG_TARGET_TRIPLET"]),
            ("a build of another triplet", installed, lambda: self.write_cache(build, self.toolset, other_triplet),
             [f"{installed} is not the vcpkg tree {build} was built against ({other_triplet}, from VCPKG_INSTALLED_DIR and VCPKG_TARGET_TRIPLET"]),
            ("no VCPKG_INSTALLED_DIR", installed,
             lambda: cache.write_text(re.sub(r"VCPKG_INSTALLED_DIR:PATH=[^\n]*\n", "", cache.read_text())),
             ["names 0 VCPKG_INSTALLED_DIR entries"]),
            ("no VCPKG_TARGET_TRIPLET", installed,
             lambda: cache.write_text(re.sub(r"VCPKG_TARGET_TRIPLET:STRING=[^\n]*\n", "", cache.read_text())),
             ["names 0 VCPKG_TARGET_TRIPLET entries"]),
        )
        for label, tree, break_cache, words in cases:
            with self.subTest(case=label):
                break_cache()
                try:
                    rc, output, stage = self.stage(tools, build, tree, windows)
                    self.assertEqual(rc, 1, output)
                    for word in words:
                        self.assertIn(word, output)
                    self.assertFalse(stage.exists(), output)
                finally:
                    self.write_cache(build, self.toolset)
                    shutil.rmtree(self.work / "dist", ignore_errors=True)
        # The build's own tree through another path to it, and a cache that spells its folder with backslashes.
        alias = self.work / "vcpkg-alias"
        alias.symlink_to(installed.parent, target_is_directory=True)
        cache.write_text(cache.read_text().replace(f"VCPKG_INSTALLED_DIR:PATH={installed.parent}",
                                                   f"VCPKG_INSTALLED_DIR:PATH={installed.parent}\\".replace("/", "\\")))
        rc, output, _ = self.stage(tools, build, alias / installed.name, windows)
        self.assertEqual(rc, 0, output)

    def test_stage_release_tree_sees_hidden_modules(self):
        # A hidden file in vcpkg's module folder is a module SoapySDR loads like any other: staging must see it.
        tools, build, installed, windows = self.fake_tree()
        (installed / "lib/SoapySDR/modules0.8/.SoapyRemoteSupport.dll").write_bytes(pe_image(b"hidden module"))
        rc, output, _ = self.stage(tools, build, installed, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn(".SoapyRemoteSupport.dll", output)

    def release_tree(self, folder="release"):
        """A release tree as stage_release_tree.ps1 leaves it, in folder, with fake programs and a fake dumpbin.exe."""
        tools = self.work / "verify-tools"
        tools.mkdir()
        (tools / "dumpbin.exe").write_text(FAKE_VERIFY_DUMPBIN.format(python=sys.executable), encoding="utf-8")
        (tools / "dumpbin.exe").chmod(0o755)
        self.report = {"dependents": json.loads(json.dumps(RELEASE_DEPENDENTS))}
        self.write_report(tools)
        root = self.work / folder
        bin_dir = root / "bin"
        bin_dir.mkdir(parents=True)
        for name in INSTALLED_BIN + RUNTIME_DLLS:
            if name != "unused.dll":
                (bin_dir / name).write_bytes(b"MZ " + name.encode())
        (bin_dir / "rtlsdr.dll").write_bytes(b"MZ ... no transfer left, canceling ... rtlsdr: receiver wedged ... "
                                             b"rtlsdr: tuner power-down incomplete ...")
        (bin_dir / "airspy.dll").write_bytes(b"MZ ... airspy: receiver wedged ...")
        for name in ("SoapySDRUtil.exe", "dsd-neo.exe"):
            (bin_dir / name).write_text(FAKE_SOAPY_PROGRAM.format(python=sys.executable), encoding="utf-8")
            (bin_dir / name).chmod(0o755)
        modules = root / "lib/SoapySDR/modules0.8"
        modules.mkdir(parents=True)
        for name in MODULE_FILES:
            (modules / name).write_bytes(b"MZ " + name.encode())
        self.write_notices(root)
        windows = self.work / "verify-windows"
        (windows / "System32").mkdir(parents=True)
        (windows / "System32/KERNEL32.dll").write_bytes(b"MZ system")
        return tools, root, windows

    def write_notices(self, root):
        # The legal component's components.json, which holds the records of the tree's files and the runtime DLLs a
        # tree may carry, then the notices every tree carries and those the records of its files name, as staging
        # leaves them: a notice from the repository is the repository's file, which its record reviewed; the others
        # (from the build, vcpkg or the legal component) are fixtures whose hashes the tree's manifest records.
        docs = root / "share/doc/dsd-neo"
        (docs / "legal").mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / "legal/components.json", docs / "legal/components.json")
        for name, (source, _) in release_notices(root).items():
            if name == "legal/components.json":
                continue
            (docs / name).parent.mkdir(parents=True, exist_ok=True)
            if source and source.startswith("repo:"):
                shutil.copyfile(ROOT / source[5:], docs / name)
            elif name in ("COPYRIGHT", "THIRD_PARTY.md") or (name.startswith("legal/") and (ROOT / name).is_file()):
                shutil.copyfile(ROOT / name, docs / name)
            else:
                (docs / name).write_text(f"{name} from {source}\n")
        self.write_manifest(root)

    def write_manifest(self, root):
        """The notice manifest staging writes: the SHA-256 of each notice the tree carries that no record reviews."""
        docs = root / "share/doc/dsd-neo"
        lines = [f"{notice_hash((docs / name).read_bytes())}  {name}\n"
                 for name, (_, reviewed) in release_notices(root).items() if reviewed is None]
        (docs / NOTICE_MANIFEST).write_text("".join(lines), encoding="utf-8")

    def record_files(self, root, *names):
        """Lists more files in the tree's components.json, in a record with no notices, as staging would ship it."""
        components = root / "share/doc/dsd-neo/legal/components.json"
        inventory = json.loads(components.read_text(encoding="utf-8"))
        inventory["components"].append({"id": "test-files", "windows_release": {"binaries": list(names), "notices": {}}})
        components.write_text(json.dumps(inventory), encoding="utf-8")
        self.write_manifest(root)

    def write_report(self, tools):
        (tools / "report.json").write_text(json.dumps(self.report), encoding="utf-8")

    def verify(self, tools, root, windows, programs=True, kit=None):
        """Runs verify_release_tree.ps1 on the tree. programs=False stops it after steps 0-3 (-SkipProgramRuns): only
        for a passing run that shows a tree passes those steps before or after a test changes something they check;
        test_verify_release_tree and every refusal run the whole script."""
        env = dict(os.environ, PATH=str(tools), SystemRoot=str(windows), RUNNER_TEMP=str(self.work))
        switch = [] if programs else ["-SkipProgramRuns"]
        rc, out, err = self.pwsh(VERIFY, "-Script", ROOT / "tools/windows/verify_release_tree.ps1", "-Root", root,
                                 *(["-QtKit", kit] if kit else []), *switch, env=env)
        if not programs and rc == 0:
            self.assertIn(f"no program of the tree was run (-SkipProgramRuns), so it is not verified: {root}", out)
            self.assertNotIn("Release tree verified", out)
            self.assertNotIn(".exe --", out)
        return rc, out + err

    def test_verify_release_tree(self):
        tools, root, windows = self.release_tree()
        rc, output = self.verify(tools, root, windows)
        self.assertEqual(rc, 0, output)
        self.assertIn(f"Release tree verified: {root}", output)
        for line in ("OK: rtlsdr.dll is built with the librtlsdr transfer patches",
                     "OK: the SoapySDR modules, their libraries and every DLL they import are in place"):
            self.assertIn(line, output)
        # Every program ran: the drivers, --info, -h, three probes, and both damaged copies.
        self.assertEqual(output.count("SoapySDRUtil.exe --check="), 6)
        self.assertEqual(output.count("dsd-neo.exe --frontend none -i soapy"), 6)
        # Each image's headers are read once, for the machine check and the hardening check alike.
        calls = (tools / "calls.log").read_text(encoding="utf-8").splitlines()
        self.assertTrue(calls)
        self.assertEqual(len(calls), len(set(calls)), calls)
        self.assertEqual({call.split(" ", 1)[0] for call in calls}, {"/HEADERS", "/DEPENDENTS"})
        self.assertEqual(sorted(call.split(" ", 1)[1] for call in calls if call.startswith("/HEADERS ")),
                         sorted(call.split(" ", 1)[1] for call in calls if call.startswith("/DEPENDENTS ")))
        # The baselines' switch runs steps 0-3, the hardening check included, and no program of the tree.
        (tools / "calls.log").unlink()
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)
        self.assertIn(f"Windows PE hardening OK: {root / 'bin/dsd-neo.exe'}", output)
        self.assertIn("OK: every notice holds its reviewed or staged text", output)
        self.report["unhardened"] = ["hackrf.dll"]
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 1, output)
        self.assertIn(f"missing PE NX compatible: {root / 'bin/hackrf.dll'}", output)

    def test_verify_release_tree_in_a_folder_with_brackets(self):
        # The ZIP may be unpacked into a folder such as "Radio [new]". PowerShell reads [ ] in a -Path as a wildcard,
        # so a check that took the tree's folders that way would find no DLL or module in them.
        tools, root, windows = self.release_tree("Radio [new]")
        rc, output = self.verify(tools, root, windows)
        self.assertEqual(rc, 0, output)
        self.assertIn(f"Release tree verified: {root}", output)
        self.assertIn("OK: rtlsdr.dll is built with the librtlsdr transfer patches", output)
        self.assertIn("OK: airspy.dll is built with the libairspy transfer patches", output)

    def test_verify_release_tree_refusals(self):
        tools, root, windows = self.release_tree()
        cases = (
            ("a missing library", root / "bin/hackrf.dll", "Expected one hackrf.dll"),
            ("a missing module", root / "lib/SoapySDR/modules0.8/HackRFSupport.dll",
             "modules0.8; found airspySupport.dll"),
            ("an unpatched librtlsdr", root / "bin/rtlsdr.dll", "lacks the reader's 'no transfer left' message"),
            ("a librtlsdr without 0004", root / "bin/rtlsdr.dll", "lacks the 'rtlsdr: receiver wedged' message"),
            ("a librtlsdr without 0008", root / "bin/rtlsdr.dll",
             "lacks the 'rtlsdr: tuner power-down incomplete' message"),
            ("an unpatched libairspy", root / "bin/airspy.dll", "lacks the 'airspy: receiver wedged' message"),
        )
        replacements = {
            "an unpatched librtlsdr": b"MZ rtlsdr",
            "a librtlsdr without 0004": b"MZ ... no transfer left, canceling ...",
            "a librtlsdr without 0008": b"MZ ... no transfer left, canceling ... rtlsdr: receiver wedged ...",
            "an unpatched libairspy": b"MZ airspy",
        }
        for label, path, message in cases:
            with self.subTest(case=label):
                saved = path.read_bytes()
                if label in replacements:
                    path.write_bytes(replacements[label])
                else:
                    path.unlink()
                try:
                    rc, output = self.verify(tools, root, windows)
                finally:
                    path.write_bytes(saved)
                self.assertEqual(rc, 1, output)
                self.assertIn(message, output)
        # A ZIP that lost a notice, or every notice.
        notice = root / "share/doc/dsd-neo/licenses/PThreads4W-NOTICE.txt"
        notice.unlink()
        rc, output = self.verify(tools, root, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn(f"Missing or empty required license file: {notice}", output)
        shutil.rmtree(root / "share")
        rc, output = self.verify(tools, root, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn("Missing or empty required license file", output)
        self.write_notices(root)
        # A Visual C++ runtime DLL the tree lacks, which the build machine's System32 happens to hold: a clean Windows
        # does not have it.
        (windows / "System32/MSVCP140_ATOMIC_WAIT.dll").write_bytes(b"MZ redistributable")
        self.report["dependents"]["SoapySDR.dll"].append("MSVCP140_ATOMIC_WAIT.dll")
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn("SoapySDR.dll -> MSVCP140_ATOMIC_WAIT.dll", output)
        self.report["dependents"]["SoapySDR.dll"].remove("MSVCP140_ATOMIC_WAIT.dll")
        # A dependency report that is not about an image (an object file named like a DLL).
        self.report["types"] = {"hackrf.dll": "COFF OBJECT"}
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn("did not report", output)
        self.assertIn("hackrf.dll", output)
        del self.report["types"]

    def add_window(self, tools, root):
        """The window in a release tree, with fakes of the program and of python. Returns its Qt kit."""
        for name, imports in WINDOW_FILES.items():
            path = root / "bin" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"MZ from platform windows" if imports else b"a file of Qt's\n")
        (root / "bin/MSVCP140_2.dll").write_bytes(b"MZ MSVCP140_2.dll")
        self.write_program(root / "bin/dsd-neo-gui.exe", FAKE_SOAPY_PROGRAM)
        self.report["dependents"].update(json.loads(json.dumps(WINDOW_DEPENDENCIES)))
        self.write_report(tools)
        self.write_program(tools / "python", FAKE_PYTHON)
        self.write_notices(root)
        kit = self.work / "kit"
        kit.mkdir()
        return kit

    def test_verify_release_tree_with_the_window(self):
        tools, root, windows = self.release_tree()
        kit = self.work / "no window"
        kit.mkdir()
        rc, output = self.verify(tools, root, windows, kit=kit)
        self.assertEqual(rc, 1, output)
        self.assertIn("has no bin\\dsd-neo-gui.exe", output)
        kit = self.add_window(tools, root)
        rc, output = self.verify(tools, root, windows)
        self.assertEqual(rc, 1, output)
        self.assertIn("carries the window: pass -QtKit", output)
        rc, output = self.verify(tools, root, windows, kit=kit)
        self.assertEqual(rc, 0, output)
        self.assertIn(f"Release tree verified: {root}", output)
        # Qt's plugins and QML plugins are read and checked as the DLLs in bin\ are.
        for name in ("plugins/platforms/qwindows.dll", "qml/QtQuick/qtquick2plugin.dll"):
            self.assertIn(f"Windows PE hardening OK: {root / 'bin' / name}", output)
        # The window opened from a path with a space and a letter outside ASCII, where dsd-neo.exe ran too.
        self.assertIn("self-test: drawn on platform 'windows', graphics API 3, 1280x800 in 'Digital r\\xe1dio'", output)
        self.assertEqual(output.count("dsd-neo.exe -h"), 2)
        window, notices = self.python_calls(tools)
        self.assertEqual(window, [
            "check_window_package.py", "--system", "windows", "--root", str(root), "--plugins", f"{root}/bin/plugins", "--qml",
            f"{root}/bin/qml", "--core", f"{root}/bin/Qt6Core.dll", "--kit", str(kit), "--qt-version",
            pins()["ANDROID_QT_VERSION"]])
        self.assertEqual(notices, [
            "check_release_notices.py", "--platform", "windows", "--doc-dir", f"{root}/share/doc/dsd-neo", "--index",
            "notice-index.txt", "--binary-tree", f"{root}/bin", f"{root}/lib"])
        # A window that opened nowhere a user sees it has not passed.
        (root / "bin/Qt6Core.dll").write_bytes(b"MZ from platform offscreen")
        rc, output = self.verify(tools, root, windows, kit=kit)
        self.assertEqual(rc, 1, output)
        self.assertIn("did not print 'self-test: drawn on platform 'windows''", output)

    def test_verify_release_tree_refuses_a_window_it_cannot_vouch_for(self):
        tools, root, windows = self.release_tree()
        kit = self.add_window(tools, root)
        rc, output = self.verify(tools, root, windows, programs=False, kit=kit)
        self.assertEqual(rc, 0, output)
        bin_dir = root / "bin"
        # Only the parts of a QML module go without a line of their own, and only in the folder a record names: no DLL
        # or program, whatever its name, and no other kind of file.
        for name, data in (("qml/QtQuick/vendorplugin.dll", b"MZ vendor"), ("qml/QtQuick/Helper.qml", b"MZ a program"),
                           ("qml/QtQuick/run.cmd", b"@echo off\n"), ("qml/QtQuick/tool.exe", b"text"),
                           ("Button.qml", b"Item {}\n"), ("plugins/qmldir", b"module X\n"), ("qml.png", b"png")):
            with self.subTest(file=name):
                (bin_dir / name).write_bytes(data)
                try:
                    self.assert_verify_refuses(tools, root, windows, "No component record", str(bin_dir / name), kit=kit)
                finally:
                    (bin_dir / name).unlink()
        # A runtime DLL has its name in a record, but its place is bin\ alone.
        for name in ("bin/qml/QtQuick/MSVCP140.dll", "bin/plugins/vcruntime140d.dll", "lib/ucrtbased.dll",
                     "share/MSVCP140_1.dll", "VCRUNTIME140.dll"):
            with self.subTest(runtime=name):
                (root / name).write_bytes(b"MZ runtime")
                try:
                    self.assert_verify_refuses(tools, root, windows, "Visual C++ runtime DLLs outside", str(root / name), kit=kit)
                finally:
                    (root / name).unlink()
        # A DLL only a plugin of Qt's asks for has to be in bin\ too.
        self.report["dependents"]["qwindows.dll"].append("d3dcompiler_99.dll")
        self.assert_verify_refuses(tools, root, windows, "qwindows.dll -> d3dcompiler_99.dll", kit=kit)
        self.report["dependents"]["qwindows.dll"].pop()
        for tool in ("check_window_package.py", "check_release_notices.py"):
            with self.subTest(tool=tool):
                (tools / "fail").write_text(tool)
                self.assert_verify_refuses(tools, root, windows, f"{tool} failed (exit 1)", "the fixture's reason", kit=kit)
        (tools / "fail").unlink()
        (bin_dir / "plugins/platforms/qwindows.dll").unlink()
        self.assert_verify_refuses(tools, root, windows, "dsd-neo-gui.exe --self-test exited with 1", kit=kit)

    def assert_verify_refuses(self, tools, root, windows, *messages, kit=None):
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows, kit=kit)
        self.assertEqual(rc, 1, output)
        for message in messages:
            self.assertIn(message, output)

    def test_verify_release_tree_refuses_the_debug_runtime(self):
        tools, root, windows = self.release_tree()
        # A library built with /MDd imports Microsoft's debug runtime, which may not be redistributed, even when the
        # tree carries a copy.
        for name in ("MSVCP140D.dll", "ucrtbased.dll"):
            with self.subTest(dll=name):
                (root / "bin" / name).write_bytes(b"MZ debug runtime")
                self.report["dependents"][name] = ["KERNEL32.dll"]
                self.report["dependents"]["SoapySDR.dll"].append(name)
                try:
                    self.assert_verify_refuses(tools, root, windows, f"SoapySDR.dll -> {name}",
                                               "debug Visual C++ runtime")
                finally:
                    self.report["dependents"]["SoapySDR.dll"].remove(name)
                    (root / "bin" / name).unlink()

    def test_verify_release_tree_refuses_dlls_only_the_build_machine_has(self):
        tools, root, windows = self.release_tree()
        # A DLL a driver package put in the build machine's System32 is not part of Windows: a clean machine lacks it.
        (windows / "System32/libusbK.dll").write_bytes(b"MZ driver package")
        self.report["dependents"]["libusb-1.0.dll"] = ["libusbK.dll", "KERNEL32.dll"]
        self.assert_verify_refuses(tools, root, windows, "libusb-1.0.dll -> libusbK.dll")
        # The listed Windows DLLs need no copy anywhere.
        (windows / "System32/KERNEL32.dll").unlink()
        self.report["dependents"]["libusb-1.0.dll"] = ["KERNEL32.dll", "ADVAPI32.dll"]
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)

    def test_verify_release_tree_refuses_unrecorded_runtime_dlls(self):
        # Every Visual C++ runtime DLL the tree carries, imported or not, must be one the msvc-runtime record the tree
        # ships lists with Microsoft's terms for it.
        tools, root, windows = self.release_tree()
        bin_dir = root / "bin"
        (bin_dir / "vcomp140.dll").write_bytes(b"MZ OpenMP runtime")
        self.report["dependents"]["vcomp140.dll"] = ["KERNEL32.dll"]
        self.report["dependents"]["SoapySDR.dll"].append("vcomp140.dll")
        self.assert_verify_refuses(tools, root, windows, "SoapySDR.dll -> vcomp140.dll", "msvc-runtime record")
        self.report["dependents"]["SoapySDR.dll"].remove("vcomp140.dll")
        self.assert_verify_refuses(tools, root, windows, "\nvcomp140.dll", "msvc-runtime record")
        (bin_dir / "vcomp140.dll").unlink()
        # A tree whose inventory has no such record names no runtime it may carry.
        components = root / "share/doc/dsd-neo/legal/components.json"
        inventory = json.loads(components.read_text(encoding="utf-8"))
        inventory["components"] = [c for c in inventory["components"] if c["id"] != "msvc-runtime"]
        components.write_text(json.dumps(inventory), encoding="utf-8")
        self.assert_verify_refuses(tools, root, windows, f"{components} has no msvc-runtime record")
        self.write_notices(root)
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)

    def test_verify_release_tree_reads_every_dependency_name(self):
        # A DLL whose name holds a space or does not end in .dll is a dependency like any other: the tree must carry it.
        tools, root, windows = self.release_tree()
        for name in ("Vendor Support.dll", "vendor.drv"):
            with self.subTest(dll=name):
                self.report["dependents"]["SoapySDR.dll"].append(name)
                try:
                    self.assert_verify_refuses(tools, root, windows, f"SoapySDR.dll -> {name}")
                finally:
                    self.report["dependents"]["SoapySDR.dll"].remove(name)
        # A dependency list line that is no DLL name stops the check.
        self.report["dependents"]["SoapySDR.dll"].append("C:\\vendor\\late.dll")
        self.assert_verify_refuses(tools, root, windows, "C:\\vendor\\late.dll", str(root / "bin/SoapySDR.dll"))

    def test_verify_release_tree_follows_imports_whatever_the_suffix(self):
        # Windows loads the file an import names whatever its suffix: a vendor.drv in bin\ that SoapySDR.dll imports
        # is a binary of the release like a DLL. The DLLs it imports must be in bin\ as files, and it must be hardened.
        tools, root, windows = self.release_tree()
        bin_dir = root / "bin"
        (bin_dir / "vendor.drv").write_bytes(b"MZ vendor driver")
        self.report["dependents"]["SoapySDR.dll"].append("vendor.drv")
        self.report["dependents"]["vendor.drv"] = ["late.dll", "KERNEL32.dll"]
        self.assert_verify_refuses(tools, root, windows, "vendor.drv -> late.dll")
        # A folder of that name is no DLL.
        (bin_dir / "late.dll").mkdir()
        self.assert_verify_refuses(tools, root, windows, "vendor.drv -> late.dll")
        (bin_dir / "late.dll").rmdir()
        (bin_dir / "late.dll").write_bytes(b"MZ late")
        self.report["dependents"]["late.dll"] = ["KERNEL32.dll"]
        self.record_files(root, "vendor.drv", "late.dll")
        for name in ("vendor.drv", "late.dll"):
            with self.subTest(unhardened=name):
                self.report["unhardened"] = [name]
                self.assert_verify_refuses(tools, root, windows, "missing PE NX compatible", str(bin_dir / name))
        del self.report["unhardened"]
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)
        self.assertIn(f"Windows PE hardening OK: {bin_dir / 'vendor.drv'}", output)

    def test_verify_release_tree_needs_a_record_and_notices_for_every_file(self):
        # Every file of bin\ and lib\ must be one a component record lists, and the tree must carry the notices of
        # the records of its files.
        tools, root, windows = self.release_tree()
        for path in (root / "bin/vendor.dll", root / "lib/SoapySDR/vendor.txt"):
            with self.subTest(file=path.name):
                path.write_bytes(b"MZ vendor")
                try:
                    self.assert_verify_refuses(tools, root, windows, "No component record", str(path))
                finally:
                    path.unlink()
        notice = root / "share/doc/dsd-neo/licenses/portaudio-copyright.txt"
        notice.unlink()
        self.assert_verify_refuses(tools, root, windows, f"portaudio.dll (portaudio): {notice}")
        notice.write_text("")
        self.assert_verify_refuses(tools, root, windows, f"portaudio.dll (portaudio): {notice}")
        self.write_notices(root)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)
        self.assertIn("OK: every file in bin\\ and lib\\ has a component record, and the tree carries its notices",
                      output)

    def test_verify_release_tree_checks_the_text_of_every_notice(self):
        # A file at a notice's path is not the notice: a placeholder, a truncated copy or another component's text
        # passes every check of presence. A notice from the repository must hold the text its record reviewed
        # (notice_sha256 in the tree's components.json, CRLF folded to LF); any other the text staging recorded in the
        # tree's notices.sha256.
        tools, root, windows = self.release_tree()
        docs = root / "share/doc/dsd-neo"
        notices = release_notices(root)
        reviewed = ("licenses/portaudio-NOTICES.txt", "LICENSE", RUNTIME_NOTICE, "licenses/ISC.txt")
        staged = ("licenses/portaudio-copyright.txt", "licenses/pffft-LICENSE.txt", "licenses/mbelib-neo/ISC.txt",
                  "THIRD_PARTY.md", "legal/components.json")
        for name in reviewed:
            self.assertIsNotNone(notices[name][1], name)
        for name in staged:
            self.assertIsNone(notices[name][1], name)
        # A reviewed notice with Windows line endings holds the same text.
        crlf = docs / "licenses/portaudio-NOTICES.txt"
        crlf.write_bytes(crlf.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)
        # Every wrong notice is named, so one run shows each kind refused.
        for name in reviewed:
            (docs / name).write_text(name + "\n")
        for name in staged[:-1]:
            with open(docs / name, "a", encoding="utf-8") as notice:
                notice.write("one more line\n")
        self.assert_verify_refuses(tools, root, windows, "Notices whose text is not the one the release must carry",
                                   *[f"{docs / name}: SHA-256" for name in reviewed + staged[:-1]],
                                   "not the reviewed", "not the staged")
        self.write_notices(root)
        # A notice the manifest does not list, and a tree without the manifest.
        manifest = docs / NOTICE_MANIFEST
        manifest.write_text("".join(line + "\n" for line in manifest.read_text().splitlines()
                                    if not line.endswith("  THIRD_PARTY.md")))
        self.assert_verify_refuses(tools, root, windows, f"{docs / 'THIRD_PARTY.md'}: no reviewed hash",
                                   f"no line in {manifest}")
        manifest.unlink()
        self.assert_verify_refuses(tools, root, windows, f"No notice manifest at {manifest}")

    def test_verify_release_tree_needs_the_runtime_notice_with_the_runtime(self):
        # A tree that carries a Visual C++ runtime DLL carries the notice of Microsoft's terms for it; a tree without
        # the runtime does not need it.
        tools, root, windows = self.release_tree()
        notice = root / "share/doc/dsd-neo" / RUNTIME_NOTICE
        notice.unlink(missing_ok=True)
        self.assert_verify_refuses(tools, root, windows, f"MSVCP140.dll (msvc-runtime): {notice}",
                                   f"VCRUNTIME140.dll (msvc-runtime): {notice}")
        for name in RUNTIME_DLLS:
            (root / "bin" / name).unlink()
            del self.report["dependents"][name]
        for dependents in self.report["dependents"].values():
            dependents[:] = [name for name in dependents if name not in RUNTIME_DLLS]
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)

    def test_verify_release_tree_refuses_images_of_another_machine(self):
        # An x64 process cannot load a DLL of another machine: a DLL delay-loaded only when a receiver is opened would
        # pass the hardware-free runs below and fail on the user's machine. Every image the checks walk must be x64.
        tools, root, windows = self.release_tree()
        bin_dir = root / "bin"
        (bin_dir / "late.dll").write_bytes(b"MZ late")
        self.record_files(root, "late.dll")
        self.report["dependents"]["late.dll"] = ["KERNEL32.dll"]
        self.report["dependents"]["airspy.dll"].append("late.dll")
        self.write_report(tools)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)
        for image, machine, label in (("late.dll", "14C machine (x86)", "0x014C"),
                                      ("hackrf.dll", "AA64 machine (ARM64)", "0xAA64"),
                                      ("airspySupport.dll", "14C machine (x86)", "0x014C"),
                                      ("dsd-neo.exe", "AA64 machine (ARM64)", "0xAA64")):
            with self.subTest(image=image, machine=machine):
                self.report["machines"] = {image: machine}
                self.assert_verify_refuses(tools, root, windows, f"{image} is built for COFF machine {label}",
                                           "not x64")
        # A header report that names no machine says nothing of the image.
        self.report["machines"] = {"late.dll": ""}
        self.assert_verify_refuses(tools, root, windows, "named 0 machine types", str(bin_dir / "late.dll"))
        del self.report["machines"]

    def test_verify_release_tree_sees_hidden_files(self):
        # The ZIP carries hidden files and folders, and Windows loads them: every check of the tree must see them.
        tools, root, windows = self.release_tree()
        bin_dir = root / "bin"
        modules = root / "lib/SoapySDR/modules0.8"
        cases = (
            ("an unrecorded file", bin_dir / ".vendor.txt", None, ["No component record", str(bin_dir / ".vendor.txt")]),
            ("an unexpected module", modules / ".SoapyRemoteSupport.dll", None,
             [f"Expected exactly airspySupport.dll, HackRFSupport.dll in {modules}", ".SoapyRemoteSupport.dll"]),
            ("a second copy", root / "lib/.cache/airspy.dll", None,
             ["Expected one airspy.dll", str(root / "lib/.cache/airspy.dll")]),
            ("a binary with a missing import", bin_dir / ".vendor.dll", ["missing.dll", "KERNEL32.dll"],
             [".vendor.dll -> missing.dll"]),
        )
        self.record_files(root, ".vendor.dll")
        for label, path, imports, words in cases:
            with self.subTest(case=label):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"MZ hidden")
                if imports:
                    self.report["dependents"][path.name] = imports
                try:
                    self.assert_verify_refuses(tools, root, windows, *words)
                finally:
                    path.unlink()
                    if imports:
                        del self.report["dependents"][path.name]
        shutil.rmtree(root / "lib/.cache")
        self.write_report(tools)

    def test_verify_release_tree_needs_the_runtime_record_with_the_runtime(self):
        # legal/msvc-runtime.md, which records Microsoft's terms for the runtime DLLs and how the release meets them,
        # ships with those DLLs: a tree that lost it fails, like one that lost the end-user notice.
        tools, root, windows = self.release_tree()
        record = root / "share/doc/dsd-neo/legal/msvc-runtime.md"
        self.assertEqual(record.read_bytes(), (ROOT / "legal/msvc-runtime.md").read_bytes())
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)
        # Another text than the one staged.
        record.write_text("Visual C++ runtime terms\n")
        self.assert_verify_refuses(tools, root, windows, f"{record}: SHA-256", "not the staged")
        record.unlink()
        self.assert_verify_refuses(tools, root, windows, f"MSVCP140.dll (msvc-runtime): {record}",
                                   f"VCRUNTIME140.dll (msvc-runtime): {record}")
        record.write_text("")
        self.assert_verify_refuses(tools, root, windows, f"MSVCP140.dll (msvc-runtime): {record}")
        self.write_notices(root)
        rc, output = self.verify(tools, root, windows, programs=False)
        self.assertEqual(rc, 0, output)

    def test_verify_release_tree_needs_one_copy_of_each_shared_library(self):
        # dsd-neo.exe's native Airspy input and librtlsdr must load the airspy.dll and libusb-1.0.dll the modules and
        # their libraries load, not copies of them under another name.
        tools, root, windows = self.release_tree()
        bin_dir = root / "bin"
        for importer, shared, copy in (("dsd-neo.exe", "airspy.dll", "libairspy.dll"),
                                       ("rtlsdr.dll", "libusb-1.0.dll", "usb-1.0.dll"),
                                       # Unpatched, and named so that the patch check looks only at rtlsdr.dll.
                                       ("dsd-neo.exe", "rtlsdr.dll", "rtl-sdr.dll"),
                                       ("dsd-neo.exe", "SoapySDR.dll", "libSoapySDR.dll"),
                                       ("SoapySDRUtil.exe", "SoapySDR.dll", "libSoapySDR.dll")):
            with self.subTest(importer=importer, copy=copy):
                saved = list(self.report["dependents"][importer])
                (bin_dir / copy).write_bytes(b"MZ " + copy.encode())
                self.report["dependents"][copy] = list(self.report["dependents"].get(shared, ["KERNEL32.dll"]))
                self.report["dependents"][importer] = [copy if name == shared else name for name in saved]
                try:
                    self.assert_verify_refuses(tools, root, windows, f"{bin_dir / importer} does not import {shared}")
                finally:
                    self.report["dependents"][importer] = saved
                    del self.report["dependents"][copy]
                    (bin_dir / copy).unlink()


# The SoapyReleaseScripts tests each entry TOOLS_SOAPY_RELEASE_SCRIPTS_1 to _4 runs (DSD_NEO_TEST_SHARD), chosen from
# measured times so the four take about as long: 40 to 60 s each when ten tests run at once on a 32-thread desktop,
# where the whole class takes about 190 s. A test this table does not name still runs in exactly one entry
# (unittest_shards).
RELEASE_SCRIPT_SHARDS = (
    ("test_build_release", "test_stage_release_tree_refuses_a_window_it_cannot_vouch_for",
     "test_stage_release_tree_refusals", "test_verify_release_tree_needs_a_record_and_notices_for_every_file",
     "test_verify_release_tree", "test_verify_release_tree_reads_every_dependency_name",
     "test_verify_release_tree_needs_the_runtime_notice_with_the_runtime",
     "test_verify_release_tree_refuses_the_debug_runtime", "test_dumpbin_readers_refuse_lines_they_cannot_read"),
    ("test_stage_release_tree_with_the_window", "test_package_release", "test_verify_release_tree_follows_imports_whatever_the_suffix",
     "test_verify_release_tree_needs_the_runtime_record_with_the_runtime", "test_isolated_process_runner",
     "test_stage_release_tree_takes_the_vcpkg_tree_of_the_build", "test_verify_release_tree_sees_hidden_files",
     "test_stage_release_tree", "test_verify_release_tree_in_a_folder_with_brackets", "test_scripts_parse"),
    ("test_verify_release_tree_with_the_window", "test_stage_release_tree_keeps_notice_sources_in_their_roots",
     "test_verify_release_tree_checks_the_text_of_every_notice",
     "test_verify_release_tree_refuses_unrecorded_runtime_dlls",
     "test_stage_release_tree_takes_the_runtime_from_the_toolset",
     "test_verify_release_tree_refuses_dlls_only_the_build_machine_has",
     "test_verify_release_tree_needs_one_copy_of_each_shared_library", "test_dumpbin_readers_read_every_name"),
    ("test_verify_release_tree_refuses_a_window_it_cannot_vouch_for",
     "test_stage_release_tree_needs_the_developer_shell_of_the_build",
     "test_stage_release_tree_checks_the_text_of_repository_notices",
     "test_verify_release_tree_refuses_images_of_another_machine", "test_verify_release_tree_refusals",
     "test_stage_release_tree_needs_an_empty_folder", "test_stage_release_tree_in_a_folder_with_brackets",
     "test_stage_release_tree_sees_hidden_modules", "test_readers_on_windows_output"),
)


class ReleaseScriptShards(unittest.TestCase):
    def test_the_shards_run_every_test_once(self):
        unittest_shards.check_shards(self, SoapyReleaseScripts, RELEASE_SCRIPT_SHARDS, (ReleaseScriptShards,),
                                     read("tests/CMakeLists.txt"), "TOOLS_SOAPY_RELEASE_SCRIPTS")


load_tests = unittest_shards.load_tests_for(SoapyReleaseScripts, RELEASE_SCRIPT_SHARDS, (ReleaseScriptShards,))


if __name__ == "__main__":
    unittest.main()
