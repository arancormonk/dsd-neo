#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Hardware-free regressions for Airspy dependency and packaging contracts, and for the libairspy and librtlsdr
patches the desktop releases share with the Android app's vendored copies."""

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

from test_legal_inventory import mbelib_notice_fixture

ROOT = Path(os.environ.get("DSD_TEST_SOURCE_ROOT", Path(__file__).resolve().parents[2]))
NOTICE = "libairspy-LICENSE.txt"
# SHA256 of the unmodified upstream bd15be3 libairspy/src files. The vendored tree is that snapshot with the recorded
# android/third_party/patches/*-libairspy-*.patch series applied (paths from the airspyone_host root), as the librtlsdr
# tree is with its series.
UPSTREAM_HASHES = {
    "airspy.c": "f6fd2fe296819dc1e2b6655de32f53b7dde6d60d17ef3902297b96974b3109fa",
    "airspy.h": "b2ad0b944263ed91f947e111195da3dd906cd51c5b4455c603499d6741283e44",
    "airspy_commands.h": "36de20a93d07c593608acbd230880dd0468602f28592d36d8ccfe1247f79155e",
    "filters.h": "0e4414b46e53fa68d6388009b025f7d5dc93b89cdbc1a91633c9e2e8fe73f9cb",
    "iqconverter_float.c": "146489491b5c2d3003f3d0c74a943ff97aa7b40b3afde163d009e4fdfc54bd79",
    "iqconverter_float.h": "b4d3db2a9f76c79d2888ea743bd6d1ebf13a99717f3be9edf2941338a76704ec",
    "iqconverter_int16.c": "2c8b60fee70c5817338971ad6ffdb2a4eb61a2f272816dfc55459d4da6f4195a",
    "iqconverter_int16.h": "7fabb42ce4a40c2cf6df589a146029fd591c5de97ba595d45c54e909546296a5",
}
# SHA256 of the libusb v1.0.30 files the vendored android/third_party/libusb tree holds (its config.h is upstream's
# android/config.h). The vendored tree is that snapshot with the android/third_party/patches/*-libusb-*.patch series
# applied (paths from the libusb root).
LIBUSB_UPSTREAM_HASHES = {
    "AUTHORS": "27fd82b016838197d5276ba98d2187ed5a1ad0e171767322f356f0a9f6395941",
    "android/config.h": "3ecaf0bf1970b4ff2e67e60cb604529666800785038f3630d102fff927d9ca46",
    "COPYING": "5df07007198989c622f5d41de8d703e7bef3d0e79d62e24332ee739a452af62a",
    "libusb/core.c": "33db091fdf75b690f9c5daf65ca8e3124978e897c2824d97fbc97567afea1d7b",
    "libusb/descriptor.c": "4e80077f28a033ba07befceac0347a64ea0e23c34c93b96cfaf8b188d69e401d",
    "libusb/hotplug.c": "7cf1e723dbae5427dd93fe8419d8efa3f3502d6def30a763b8c210e9780529fb",
    "libusb/io.c": "c83a9e14b9ff8b9566e42d23d1e90c919e223fd1e04721c5ca1a3aff13239a3d",
    "libusb/libusb.h": "a61260ab145b051b86df2b0575956f01810190abe2c7df6aca831c33bdc8082c",
    "libusb/libusbi.h": "cc234f9532988e492459b877cfd2e5e90704555a2a0a5310ee4add39627c7ed9",
    "libusb/os/events_posix.c": "aabddcc6ca86faba726ca87862eef9fc5d3b3168faef99c5be22827ac5b66ec0",
    "libusb/os/events_posix.h": "f93e407eddc235375aace26fd17065e297cd963e60602002a6c100214a300b1b",
    "libusb/os/linux_netlink.c": "6ad9b928501ad36dd9fffdbe713a9cdd9d4533b8324190bd060001528d8374f0",
    "libusb/os/linux_usbfs.c": "ac4401cec575cc2f12b71377cced5e5943e72366eedeffbe42e951134b26bd54",
    "libusb/os/linux_usbfs.h": "a5deb9f3d62c1ec8fdeb9fa95717cb9d0717fdf1758aa2dad629e82906a3738e",
    "libusb/os/threads_posix.c": "779daa724575cd82c607563c9fe396b53d6f20c6a512444661e29ac30b82210a",
    "libusb/os/threads_posix.h": "a85fbf402195885a8b0484b881b27ad56e22059655e86cf101d67b40fe1ff261",
    "libusb/strerror.c": "17ee9b6cf5b07b39adce9806339799a5085fde8c5f17ed86af324b856ca7d1ec",
    "libusb/sync.c": "3bf6e788084956a3226933580f2cb2957c2de9e0a2ebeeec1a26e6c7529bfa68",
    "libusb/version.h": "8ef05de838404213f63f3a27a073aee0e2bc072dc4415734772e756d34def7f8",
    "libusb/version_nano.h": "243da8ad18f946e4ee896b296ac56834bf6b50c6211af1b62603483b60f58d50",
}
# SHA256 of the rtl-sdr v2.0.3 (797f8143266d983c56d8f35d2d442527529dd8a5, RTL_SDR_SHA) files the librtlsdr comparison
# starts from. The vendored android/third_party/librtlsdr reader and header are those files with the
# android/third_party/patches/*-librtlsdr-*.patch series applied (paths from the rtl-sdr root), so an edit outside the
# series' hunks fails here.
LIBRTLSDR_UPSTREAM_HASHES = {
    "src/librtlsdr.c": "8c872716cd6959b3cefb047c4808179b77bedb17dd9572ffc92445d3ded1275c",
    "src/tuner_r82xx.c": "4d890206ebdb4dff18bcf872a21f084200ba3190470965a864b661146ebbf6e3",
    "include/rtl-sdr.h": "e97437079f7de47414b565b75ccf48a59f51e2d61709ee21980f93a35ea630c6",
    "include/tuner_r82xx.h": "f5b86dd01228141856545d2ebb9284ceaae1169d21a5f59279a140050c6cadf4",
}
# SHA256 of upstream libairspy/LICENSE.md, which the vendored LICENSE ends with verbatim.
UPSTREAM_LICENSE_MD = "dc49b4210fb03af14b881f8f6fdea053446c28181854ed3712e2e5e73fb0f10c"
COPYRIGHT_HOLDERS = ("Michael Ossmann", "Jared Boone", "Youssef Touil", "Benjamin Vernoux", "Ian Gilmour")
PATCHES = ROOT / "android/third_party/patches"
USB_PATCHES = ROOT / "tools/usb_dependency_patches.sh"


def run(args, **kwargs):
    return subprocess.run(args, check=False, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, **kwargs)


class AirspyPackaging(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="dsd-airspy-packaging-")
        self.addCleanup(self.temp.cleanup)
        self.work = Path(self.temp.name)

    def assert_success(self, result):
        self.assertEqual(result.returncode, 0, result.stdout)

    def upstream_from_vendored(self):
        """Rebuild upstream libairspy/src by reverting the recorded patch series from the vendored tree."""
        vendor = ROOT / "android/third_party/libairspy"
        upstream = self.work / "airspyone_host"
        source = upstream / "libairspy/src"
        source.mkdir(parents=True)
        for name in UPSTREAM_HASHES:
            shutil.copyfile(vendor / name, source / name)
        patch = shutil.which("patch")
        self.assertIsNotNone(patch, "patch is required to check the vendored libairspy against upstream")
        series = sorted((ROOT / "android/third_party/patches").glob("*-libairspy-*.patch"))
        for path in reversed(series):
            with self.subTest(patch=path.name):
                # No fuzz: each patch must revert exactly, so the series records every vendored change. An offset
                # hunk leaves a .orig backup, which the file list check below rejects as well.
                self.assert_success(run([patch, "-R", "-p1", "-F0", "-i", str(path)], cwd=upstream))
        return source, series

    def git_tree(self, path):
        """Makes @p path the top of a Git work tree, as tools/fetch-pinned-git.sh leaves a checkout."""
        self.assert_success(run(["git", "init", "-q", str(path)]))

    def test_t15_vendored_libusb_is_upstream_with_its_series(self):
        """Reverting the libusb series from the vendored tree gives the v1.0.30 files back, byte for byte."""
        vendor = ROOT / "android/third_party/libusb"
        upstream = self.work / "libusb"
        for name in LIBUSB_UPSTREAM_HASHES:
            source = vendor / ("config.h" if name == "android/config.h" else name)
            (upstream / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, upstream / name)
        self.assertEqual(sorted(str(path.relative_to(vendor)) for path in vendor.rglob("*") if path.is_file()),
                         sorted("config.h" if name == "android/config.h" else name for name in LIBUSB_UPSTREAM_HASHES))
        series = sorted(PATCHES.glob("*-libusb-*.patch"))
        self.assertEqual([path.name for path in series], ["0001-libusb-bound-the-synchronous-control-wait.patch"])
        for path in reversed(series):
            self.assert_success(run(["patch", "-R", "-p1", "-F0", "-s", "-i", str(path)], cwd=upstream))
        for name, digest in LIBUSB_UPSTREAM_HASHES.items():
            with self.subTest(file=name):
                self.assertEqual(hashlib.sha256((upstream / name).read_bytes()).hexdigest(), digest)

    def upstream_librtlsdr_from_vendored(self):
        """Rebuild upstream librtlsdr's reader, R82xx tuner driver and header by reverting the Android series from the
        vendored tree, and check them against the pinned upstream files."""
        vendor = ROOT / "android/third_party/librtlsdr"
        upstream = self.work / "rtl-sdr"
        for name in LIBRTLSDR_UPSTREAM_HASHES:
            (upstream / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(vendor / name, upstream / name)
        for path in reversed(sorted(PATCHES.glob("*-librtlsdr-*.patch"))):
            self.assert_success(run(["patch", "-R", "-p1", "-F0", "-s", "-i", str(path)], cwd=upstream))
        for name, digest in LIBRTLSDR_UPSTREAM_HASHES.items():
            with self.subTest(file=name):
                self.assertEqual(hashlib.sha256((upstream / name).read_bytes()).hexdigest(), digest)
        return upstream

    def test_t15_desktop_series_matches_the_vendored_change(self):
        # The desktop libairspy is the vendored one: the same patch on the same upstream snapshot.
        airspy_src, _ = self.upstream_from_vendored()
        airspy = airspy_src.parents[1]
        self.git_tree(airspy)
        self.assert_success(run([str(USB_PATCHES), "apply", "libairspy", str(airspy)]))
        self.assertEqual((airspy_src / "airspy.c").read_bytes(),
                         (ROOT / "android/third_party/libairspy/airspy.c").read_bytes())

        # The desktop librtlsdr is the vendored one without the Android-only stop and open path: 0006, 0005, then 0001,
        # reverted from under the two patches both series end with (0007 and 0008, which touch none of their lines).
        rtlsdr = self.upstream_librtlsdr_from_vendored()
        self.git_tree(rtlsdr)
        self.assert_success(run([str(USB_PATCHES), "apply", "librtlsdr", str(rtlsdr)]))
        expected = self.work / "expected"
        for name in LIBRTLSDR_UPSTREAM_HASHES:
            (expected / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / "android/third_party/librtlsdr" / name, expected / name)
        for android_only in ("0006-librtlsdr-let-a-stopped-stream-finish.patch",
                             "0005-librtlsdr-report-a-wedge-while-opening.patch",
                             "0001-librtlsdr-add-rtlsdr_open_fd.patch"):
            self.assert_success(run(["patch", "-R", "-p1", "-F0", "-s", "-i", str(PATCHES / android_only)],
                                    cwd=expected))
        for name in LIBRTLSDR_UPSTREAM_HASHES:
            self.assertEqual((rtlsdr / name).read_bytes(), (expected / name).read_bytes(), name)
        # 0008 and 0007 really change the desktop tree: reverting each from it changes the files it names.
        without = self.work / "desktop-without"
        shutil.copytree(rtlsdr, without, ignore=shutil.ignore_patterns(".git"))
        for patch, names in (("0008-librtlsdr-repeat-a-refused-tuner-power-down.patch", ("src/librtlsdr.c",)),
                             ("0007-librtlsdr-record-an-r82xx-register-once-written.patch",
                              ("src/tuner_r82xx.c", "include/tuner_r82xx.h"))):
            before = {name: (without / name).read_bytes() for name in names}
            self.assert_success(run(["patch", "-R", "-p1", "-F0", "-s", "-i", str(PATCHES / patch)], cwd=without))
            for name in names:
                self.assertNotEqual((without / name).read_bytes(), before[name], f"{patch} changes {name}")

        series = run([str(USB_PATCHES), "series", "librtlsdr"])
        self.assert_success(series)
        self.assertEqual(series.stdout.split(), ["0002-librtlsdr-check-async-buffer-allocation.patch",
                                                 "0003-librtlsdr-account-for-every-transfer.patch",
                                                 "0004-librtlsdr-bound-the-transfer-drain.patch",
                                                 "0007-librtlsdr-record-an-r82xx-register-once-written.patch",
                                                 "0008-librtlsdr-repeat-a-refused-tuner-power-down.patch"])
        digest = run([str(USB_PATCHES), "digest", "librtlsdr"])
        self.assert_success(digest)
        joined = b"".join((PATCHES / name).read_bytes() for name in series.stdout.split())
        self.assertEqual(digest.stdout.strip(), hashlib.sha256(joined).hexdigest())

    def test_t15_patches_are_portable_and_keep_their_notices(self):
        # The first patch of each series brings the atomics shim; the next ones extend both of its branches.
        for name, brings_shim in (("0001-libairspy-wait-for-cancelled-transfers.patch", True),
                                  ("0002-libairspy-bound-the-transfer-drain.patch", False),
                                  ("0003-librtlsdr-account-for-every-transfer.patch", True),
                                  ("0004-librtlsdr-bound-the-transfer-drain.patch", False)):
            with self.subTest(patch=name):
                added = "\n".join(line for line in (PATCHES / name).read_text().splitlines()
                                  if line.startswith("+"))
                # MSVC's C compiler has neither the GCC builtins nor C11 atomics by default.
                self.assertNotIn("__atomic", added)
                self.assertNotIn("_Atomic", added)
                self.assertIn("#if defined(_MSC_VER)", added)
                self.assertIn("Interlocked", added)
                self.assertEqual("#include <stdatomic.h>" in added, brings_shim)
        # Only additions: the upstream licence headers stay as they are.
        for name, notice in (("0001-libairspy-wait-for-cancelled-transfers.patch", "All rights reserved."),
                             ("0002-libairspy-bound-the-transfer-drain.patch", "All rights reserved."),
                             ("0003-librtlsdr-account-for-every-transfer.patch", "GNU General Public License"),
                             ("0004-librtlsdr-bound-the-transfer-drain.patch", "GNU General Public License"),
                             ("0005-librtlsdr-report-a-wedge-while-opening.patch", "GNU General Public License"),
                             ("0006-librtlsdr-let-a-stopped-stream-finish.patch", "GNU General Public License"),
                             ("0007-librtlsdr-record-an-r82xx-register-once-written.patch",
                              "GNU General Public License"),
                             ("0008-librtlsdr-repeat-a-refused-tuner-power-down.patch", "GNU General Public License"),
                             ("0001-libusb-bound-the-synchronous-control-wait.patch", "GNU")):
            removed = [line for line in (PATCHES / name).read_text().splitlines()
                       if line.startswith("-") and not line.startswith("---")]
            self.assertFalse(any(notice in line for line in removed), name)
        self.assertIn("android/third_party/patches/*.patch text eol=lf",
                      (ROOT / ".gitattributes").read_text().splitlines())

    @unittest.skipUnless(shutil.which("cc") and shutil.which("nm") and sys.platform.startswith("linux"),
                         "a Linux C compiler and nm are required")
    def test_t15_patched_library_probe(self):
        libusb = ROOT / "android/third_party/libusb/libusb"
        probe = ROOT / "tools/check_patched_usb_libs.sh"

        def shared(name, sources, includes):
            out = self.work / name
            args = ["cc", "-std=gnu17", "-shared", "-fPIC", "-O2", "-w", "-o", str(out)]
            args += [f"-I{path}" for path in includes] + [str(path) for path in sources] + ["-lpthread"]
            self.assert_success(run(args))
            return out

        airspy_vendor = ROOT / "android/third_party/libairspy"
        airspy_upstream, _ = self.upstream_from_vendored()
        rtlsdr_vendor = ROOT / "android/third_party/librtlsdr"
        rtlsdr_upstream = self.upstream_librtlsdr_from_vendored()
        tuners = sorted((rtlsdr_vendor / "src").glob("tuner_*.c"))
        # The unpatched library is built from the reconstructed upstream tuner driver too, not the vendored one.
        upstream_tuners = [rtlsdr_upstream / "src" / path.name if path.name == "tuner_r82xx.c" else path
                           for path in tuners]
        converters = [airspy_vendor / "iqconverter_float.c", airspy_vendor / "iqconverter_int16.c"]
        patched = (shared("libairspy-patched.so", [airspy_vendor / "airspy.c"] + converters, [airspy_vendor, libusb]),
                   shared("librtlsdr-patched.so", [rtlsdr_vendor / "src/librtlsdr.c"] + tuners,
                          [rtlsdr_vendor / "include", libusb]))
        upstream = (shared("libairspy-upstream.so", [airspy_upstream / "airspy.c"] + converters,
                           [airspy_vendor, libusb]),
                    shared("librtlsdr-upstream.so", [rtlsdr_upstream / "src/librtlsdr.c"] + upstream_tuners,
                           [rtlsdr_upstream / "include", rtlsdr_vendor / "include", libusb]))
        self.assert_success(run([str(probe), "--airspy", str(patched[0]), "--rtlsdr", str(patched[1])]))
        for which, (airspy, rtlsdr) in (("airspy", (upstream[0], patched[1])), ("rtlsdr", (patched[0], upstream[1]))):
            with self.subTest(unpatched=which):
                result = run([str(probe), "--airspy", str(airspy), "--rtlsdr", str(rtlsdr)])
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("ERROR", result.stdout)

        # A librtlsdr built with the previous series, everything but 0008, keeps the older patches' markers: the probe
        # refuses it for 0008 alone, so the AppImage and macOS jobs cannot pass a library without the power-down fix.
        without_0008 = self.work / "rtl-sdr-without-0008"
        (without_0008 / "src").mkdir(parents=True)
        shutil.copyfile(rtlsdr_vendor / "src/librtlsdr.c", without_0008 / "src/librtlsdr.c")
        self.assert_success(run(["patch", "-R", "-p1", "-F0", "-s", "-i",
                                 str(PATCHES / "0008-librtlsdr-repeat-a-refused-tuner-power-down.patch")],
                                cwd=without_0008))
        rtlsdr_without_0008 = shared("librtlsdr-without-0008.so", [without_0008 / "src/librtlsdr.c"] + tuners,
                                     [rtlsdr_vendor / "include", libusb])
        result = run([str(probe), "--airspy", str(patched[0]), "--rtlsdr", str(rtlsdr_without_0008)])
        self.assertEqual(result.returncode, 1, result.stdout)
        errors = [line for line in result.stdout.splitlines() if line.startswith("ERROR")]
        self.assertEqual(len(errors), 1, result.stdout)
        self.assertIn('lacks the "rtlsdr: tuner power-down incomplete" message', errors[0])
        self.assertIn("0008-librtlsdr-repeat-a-refused-tuner-power-down.patch", errors[0])

    def test_t15_release_builds_apply_and_check_the_patches(self):
        packaging = ROOT / "packaging/appimage"
        recipe = (packaging / "build_dependencies.sh").read_text().replace("\\\n", " ")
        for repo, series in (("airspy/airspyone_host", "libairspy"), ("arancormonk/rtl-sdr", "librtlsdr")):
            with self.subTest(appimage=series):
                line = next(line for line in recipe.splitlines()
                            if line.startswith(f"build_dep https://github.com/{repo} "))
                self.assertEqual(line.split()[3], series, line)
                # Other patches make another build, and another cache.
                digest = run([str(USB_PATCHES), "digest", series])
                self.assert_success(digest)
                for arch in ("x86_64", "aarch64"):
                    manifest = run([str(packaging / "dependency_manifest.sh"), arch])
                    self.assert_success(manifest)
                    self.assertIn(f"{series.removeprefix('lib')}_patches={digest.stdout.strip()}",
                                  manifest.stdout.splitlines())
        self.assertIn('/work/tools/usb_dependency_patches.sh apply "$patches"', recipe)
        self.assertIn("/work/packaging/appimage/dependency_manifest.sh", recipe)
        for workflow in ("linux-appimage.yaml", "linux-appimage-pr.yaml"):
            text = (ROOT / ".github/workflows" / workflow).read_text()
            self.assertIn("packaging/appimage/dependency_manifest.sh", text)
            self.assertIn("steps.keys.outputs.deps }}", text)
            self.assertIn("packaging/appimage/build_appimage.sh", text)
        # Each program is checked twice: as it is linked, and as it is packaged.
        for script in ("build_terminal.sh", "build_window.sh"):
            text = (packaging / script).read_text()
            self.assertIn("\ncheck_linked_usb_libs ", text)
            self.assertIn("\ncheck_bundled_usb_libs ", text)
        self.assertEqual((packaging / "container_lib.sh").read_text().count("/work/tools/check_patched_usb_libs.sh"), 2)

        for workflow in ("macos-ci.yaml", "macos-pr.yaml"):
            with self.subTest(workflow=workflow):
                text = (ROOT / ".github/workflows" / workflow).read_text()
                if workflow == "macos-ci.yaml":
                    text = text[text.index("  package-portable-dmg:"):text.index("  publish-portable-dmg:")]
                installs = [line for line in text.splitlines() if "brew install" in line or "soapysdr" in line]
                self.assertTrue(installs)
                for line in installs:
                    self.assertNotIn("airspy", line)
                    self.assertNotIn("rtl-sdr", line)
                self.assertIn('tools/usb_dependency_patches.sh fetch "$lib"', text)
                self.assertIn("build_patched libairspy libairspy airspy", text)
                self.assertIn("build_patched librtlsdr librtlsdr rtlsdr", text)
                self.assertIn("steps.dep-shas.outputs.airspy_patches }}", text)
                self.assertIn("steps.dep-shas.outputs.rtlsdr_patches }}", text)
                # Both check what the build links and what the finished DMG holds.
                self.assertIn("tools/macos/configure.sh", text)
                self.assertIn("tools/macos/test_dmg.sh", text)
        for script in ("configure.sh", "check_package.sh"):
            self.assertIn("tools/check_patched_usb_libs.sh", (ROOT / "tools/macos" / script).read_text())
        self.assertIn("check_package.sh", (ROOT / "tools/macos/test_dmg.sh").read_text())

    def test_t15_desktop_librtlsdr_notices(self):
        """The release packages bundle a librtlsdr built with dsd-neo's patches: its GPL text, a note naming them and
        the holder lines of its compiled sources."""
        note = (ROOT / "packaging/librtlsdr-PATCHES.txt").read_text()
        series = run([str(USB_PATCHES), "series", "librtlsdr"])
        self.assert_success(series)
        for name in series.stdout.split():
            self.assertIn(name, note)
        self.assertNotIn("0001-librtlsdr", note)
        pins = dict(line.split("=", 1) for line in (ROOT / "tools/ci-dependency-pins.env").read_text().splitlines()
                    if line and not line.startswith("#"))
        self.assertIn(pins["RTL_SDR_SHA"], note)

        gpl, patches = "licenses/librtlsdr-GPL-2.0-or-later.txt", "licenses/librtlsdr-PATCHES.txt"
        # LICENSES/ reaches every package whole (the legal install component and the APK staging).
        holders = "licenses/librtlsdr-NOTICES.txt"
        # The AppImage's and the DMG's staging copy the notices of the record's maps.
        self.assert_appimage_stages_the_maps()
        linux = next(c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]
                     if c["id"] == "desktop-rtl")["linux_release"]
        self.assertEqual(linux, {"binaries": ["librtlsdr"],
                                 "notices": {gpl: "repo:android/third_party/librtlsdr/COPYING",
                                             patches: "repo:packaging/librtlsdr-PATCHES.txt",
                                             holders: "repo:LICENSES/librtlsdr-NOTICES.txt"}})
        self.assert_macos_stages_the_maps()
        macos = next(c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]
                     if c["id"] == "desktop-rtl")["macos_release"]
        self.assertEqual(macos, {"binaries": ["librtlsdr"],
                                 "notices": {gpl: "repo:android/third_party/librtlsdr/COPYING",
                                             patches: "repo:packaging/librtlsdr-PATCHES.txt",
                                             holders: "repo:LICENSES/librtlsdr-NOTICES.txt"}})
        # The Windows staging copies the notices the record of each staged file names.
        windows = next(c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]
                       if c["id"] == "desktop-rtl")["windows_release"]
        self.assertEqual(windows, {"binaries": ["rtlsdr.dll"],
                                   "notices": {gpl: "repo:android/third_party/librtlsdr/COPYING",
                                               patches: "repo:packaging/librtlsdr-PATCHES.txt",
                                               holders: "repo:LICENSES/librtlsdr-NOTICES.txt"}})
        notices = (ROOT / "tools/windows/release_tree_checks.psm1").read_text()
        self.assertIn(f"'{gpl}','{patches}'", notices)
        self.assertIn("no transfer left, canceling", (ROOT / "tools/windows/verify_release_tree.ps1").read_text())
        self.assert_windows_release_scripts()

        component = next(c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]
                         if c["id"] == "desktop-rtl")
        self.assertEqual(sorted(component["platforms"]), ["linux", "macos", "windows"])
        self.assertEqual(component["license_concluded"], "GPL-2.0-or-later")
        self.assertEqual(component["notices"],
                         ["android/third_party/librtlsdr/COPYING", "packaging/librtlsdr-PATCHES.txt",
                          "LICENSES/librtlsdr-NOTICES.txt"])
        # The desktop record, its note and its assessment name exactly the series the desktop builds apply: no patch
        # missing, and none of the Android-only ones.
        desktop = series.stdout.split()
        self.assertEqual(sorted(path for path in component["paths"] if path.startswith("android/third_party/patches/")),
                         sorted("android/third_party/patches/" + name for name in desktop))
        self.assertEqual(re.findall(r"^- (\d{4}-librtlsdr-[a-z0-9_-]+\.patch):",
                                    (ROOT / "packaging/librtlsdr-PATCHES.txt").read_text(), re.M),
                         desktop, "packaging/librtlsdr-PATCHES.txt's bullets: the desktop series, in order, once each")
        assessed = re.search(r"project patches ((?:\d{4}(?:, | and )?)+)", component["assessment"])
        self.assertIsNotNone(assessed, "the assessment lists the desktop series")
        self.assertEqual(re.findall(r"\d{4}", assessed.group(1)), [name[:4] for name in desktop],
                         "the assessment's desktop series, in order")
        self.assertEqual(component["pin"], "RTL_SDR_SHA")

    def test_t15_documented_librtlsdr_series(self):
        """THIRD_PARTY.md and android/README.md each keep a hand-written list of the librtlsdr patches: every patch
        file is named there, and the desktop lists name the series tools/usb_dependency_patches.sh applies."""
        files = sorted(path.name for path in PATCHES.glob("*-librtlsdr-*.patch"))
        series = run([str(USB_PATCHES), "series", "librtlsdr"])
        self.assert_success(series)
        desktop = [name[:4] for name in series.stdout.split()]
        name = re.compile(r"\d{4}-librtlsdr-[a-z0-9_-]+\.patch")
        numbers = re.compile(r"`(\d{4})`")
        listing = r"((?:`\d{4}`(?:,\s+|\s+and\s+)?)+)"

        def listed(text, pattern, what):
            """The patch numbers of the one list [pattern] finds in [text], in the order written."""
            found = re.search(pattern.format(list=listing), text)
            self.assertIsNotNone(found, what)
            return numbers.findall(found.group(1))

        third_party = (ROOT / "THIRD_PARTY.md").read_text()
        start = third_party.index("- **librtlsdr**")
        bullet = third_party[start:third_party.index("\n- **", start + 1)]
        self.assertEqual(name.findall(bullet), files, "THIRD_PARTY.md names every librtlsdr patch, in order, once")
        self.assertEqual(listed(bullet, r"revision with {list}\s+applied", "THIRD_PARTY.md lists the desktop series"),
                         desktop, "THIRD_PARTY.md's desktop series, in order")

        readme = (ROOT / "android/README.md").read_text()
        start = readme.index("### The librtlsdr patches")
        section = readme[start:readme.index("\n### ", start + 1)]
        self.assertEqual(name.findall(section), files, "android/README.md names every librtlsdr patch, in order, once")
        self.assertEqual(listed(section, r"apply {list}\s+to the same pinned upstream source",
                                "android/README.md's librtlsdr section lists the desktop series"),
                         desktop, "android/README.md's librtlsdr section: the desktop series, in order")
        start = readme.index("### Patches the desktop releases share")
        shared = readme[start:readme.index("\n## ", start + 1)]
        self.assertEqual(listed(shared, r"librtlsdr's {list}", "android/README.md lists librtlsdr's desktop series"),
                         desktop, "android/README.md's shared-patches section: the desktop series, in order")

    def test_t15_vendored_inventory_lists_every_patch(self):
        """Each vendored library's legal record lists every patch of its series, so the APK's inventory names what
        changed in the copy it ships, whatever the desktop records say."""
        components = {c["id"]: c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]}
        for component, library in (("android-rtl", "librtlsdr"), ("airspy", "libairspy"), ("android-libusb", "libusb")):
            with self.subTest(component=component):
                series = sorted(f"android/third_party/patches/{path.name}"
                                for path in PATCHES.glob(f"*-{library}-*.patch"))
                self.assertTrue(series)
                listed = sorted(path for path in components[component]["paths"]
                                if path.startswith("android/third_party/patches/"))
                self.assertEqual(listed, series)

    def test_b1_upstream_snapshot_and_notices(self):
        vendor = ROOT / "android/third_party/libairspy"
        source, series = self.upstream_from_vendored()
        self.assertTrue(series, "the vendored libairspy carries a recorded patch series")
        for name, digest in UPSTREAM_HASHES.items():
            with self.subTest(file=name):
                self.assertEqual(hashlib.sha256((source / name).read_bytes()).hexdigest(), digest)
        self.assertEqual(sorted(path.name for path in source.iterdir()), sorted(UPSTREAM_HASHES))
        notice = (vendor / "LICENSE").read_bytes()
        start = notice.index(b"The AirSpy library includes")
        self.assertEqual(hashlib.sha256(notice[start:]).hexdigest(), UPSTREAM_LICENSE_MD)
        # BSD-3 and MIT both require the copyright notice itself to accompany binaries.
        for holder in COPYRIGHT_HOLDERS:
            self.assertIn(holder.encode(), notice[:start])
        self.assertEqual(notice, (ROOT / "vcpkg-ports/airspy/copyright").read_bytes())
        port = json.loads((ROOT / "vcpkg-ports/airspy/vcpkg.json").read_text())
        self.assertEqual(port["license"], "BSD-3-Clause AND MIT")

    @unittest.skipUnless(shutil.which("cmake"), "cmake is required")
    def test_b1_android_stages_complete_notice(self):
        source = self.work / "package"
        source.mkdir()
        stage = self.work / "stage"
        build = self.work / "build"
        fft_notices = build / "pffft-licenses"
        fft_notices.mkdir(parents=True)
        for name in ("pffft-neo-README.md", "pffft-neo-LICENSE.txt", "pffft-LICENSE.txt"):
            (fft_notices / name).write_text("FFT notice fixture\n")
        tea_notices = build / "tetra_crypto-licenses"
        tea_notices.mkdir()
        (tea_notices / "tetra_crypto-LICENSE.txt").write_text("TEA notice fixture\n")
        # The directions to Qt's source the Android configure writes from its kit (tools/qt_source_directions.py).
        (build / "qt-source").mkdir()
        (build / "qt-source" / "qt-source.txt").write_text("Qt source directions fixture\n")
        share = self.work / "vcpkg-share"
        for port in ("openssl", "curl", "zlib", "expat", "libsndfile", "libflac", "libogg", "libvorbis", "opus",
                     "mp3lame", "mpg123"):
            (share / port).mkdir(parents=True)
            (share / port / "copyright").write_text("Port copyright fixture\n")
        result = run(["cmake", f"-DBUILD_DIR={build}",
                      f"-DMBELIB_NOTICE_DIR={mbelib_notice_fixture(self.work / 'mbelib-notices')}",
                      f"-DVCPKG_SHARE_DIR={share}",
                      f"-DREPO_DIR={ROOT}", f"-DSOURCE_DIR={source}",
                      f"-DSTAGE_DIR={stage}", "-P", str(ROOT / "cmake/stage_android_package.cmake")])
        self.assert_success(result)
        notice = stage / "assets/doc/dsd-neo/licenses" / NOTICE
        self.assertTrue(notice.is_file(), str(notice))
        self.assertEqual(notice.read_bytes(), (ROOT / "android/third_party/libairspy/LICENSE").read_bytes())

    def test_b1_release_notice_requirements(self):
        recipe = (ROOT / "packaging/appimage/build_dependencies.sh").read_text().replace("\\\n", " ")
        build_dep = next(line for line in recipe.splitlines()
                         if line.startswith("build_dep https://github.com/airspy/airspyone_host "))
        self.assertIn("-DCMAKE_POLICY_VERSION_MINIMUM=3.5", build_dep)
        self.assert_appimage_stages_the_maps()
        linux = next(c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]
                     if c["id"] == "airspy")["linux_release"]
        self.assertEqual(linux, {"binaries": ["libairspy"],
                                 "notices": {"licenses/" + NOTICE: "repo:android/third_party/libairspy/LICENSE"}})
        self.assert_macos_stages_the_maps()
        macos = next(c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]
                     if c["id"] == "airspy")["macos_release"]
        self.assertEqual(macos, {"binaries": ["libairspy"],
                                 "notices": {"licenses/" + NOTICE: "repo:android/third_party/libairspy/LICENSE"}})
        self.assertIn("'licenses/" + NOTICE + "'", (ROOT / "tools/windows/release_tree_checks.psm1").read_text())
        windows = next(c for c in json.loads((ROOT / "legal/components.json").read_text())["components"]
                       if c["id"] == "airspy")["windows_release"]
        self.assertEqual(windows, {"binaries": ["airspy.dll"],
                                   "notices": {"licenses/" + NOTICE: "repo:android/third_party/libairspy/LICENSE"}})
        self.assert_windows_release_scripts()

    def assert_appimage_stages_the_maps(self):
        """The AppImage's build stages each component's notices from its record's linux_release map, and checks them."""
        self.assertRegex((ROOT / "packaging/appimage/build_window.sh").read_text(),
                         r"cmake -DPLATFORM=linux [^\n]*\\\n +-P cmake/stage_release_notices.cmake")
        self.assertIn("check_release_notices.py\" --platform linux ",
                      (ROOT / "packaging/appimage/check_package.sh").read_text())

    def assert_macos_stages_the_maps(self):
        """The DMG job stages each component's notices from its record's macos_release map."""
        self.assertIn("tools/macos/stage_package.sh", (ROOT / ".github/workflows/macos-ci.yaml").read_text())
        macos = (ROOT / "tools/macos/stage_package.sh").read_text()
        self.assertIn("cmake -DPLATFORM=macos ", macos)
        self.assertIn('-P "$root/cmake/stage_release_notices.cmake"', macos)

    def assert_windows_release_scripts(self):
        """The Windows release job and the pull-request Release build stage and check the tree with the scripts."""
        for workflow in ("windows-ci.yaml", "windows-pr.yaml"):
            with self.subTest(workflow=workflow):
                self.assertIn("./tools/windows/package_release.ps1", (ROOT / ".github/workflows" / workflow).read_text())
        package = (ROOT / "tools/windows/package_release.ps1").read_text()
        for script in ("stage_release_tree.ps1", "verify_release_tree.ps1"):
            self.assertIn(f"& (Join-Path $PSScriptRoot '{script}')", package)

    @unittest.skipUnless(shutil.which("clang-format"), "clang-format is required")
    def test_b2_upstream_format_is_ignored(self):
        # Use a scratch copy: this also verifies format-on-save cannot rewrite it.
        vendor = self.work / "android/third_party/libairspy"
        vendor.mkdir(parents=True)
        for name in (".clang-format", ".clang-format-ignore"):
            shutil.copyfile(ROOT / name, self.work / name)
        source = vendor / "airspy.c"
        shutil.copyfile(ROOT / "android/third_party/libairspy/airspy.c", source)
        before = source.read_bytes()
        self.assert_success(run(["clang-format", "-n", "--Werror", str(source)]))
        self.assert_success(run(["clang-format", "-i", str(source)]))
        self.assertEqual(source.read_bytes(), before)
        self.assertIn("android/third_party/libairspy/** linguist-vendored",
                      (ROOT / ".gitattributes").read_text().splitlines())

    def installer_output(self, manager, mode):
        # Isolate PATH so host package managers cannot mask the selected fixture.
        bindir = self.work / f"{manager}-{mode}"
        bindir.mkdir()
        for name in ("dirname", "cat"):
            (bindir / name).symlink_to(shutil.which(name))
        for name, body in ((manager, "exit 99"), ("id", "echo 0")):
            script = bindir / name
            script.write_text("#!/bin/sh\n" + body + "\n")
            script.chmod(0o755)
        env = dict(os.environ, PATH=str(bindir), DSD_NEO_BUILD_JOBS="1")
        result = run(["/bin/sh", str(ROOT / "tools/install_linux.sh"), "--dry-run", "--yes",
                      "--radio", mode, "--codec2", "off", "--prefix", str(self.work / "prefix"),
                      "--build-dir", str(self.work / "build")], env=env)
        self.assert_success(result)
        self.assertIn("DSD-neo install complete.", result.stdout)
        return result.stdout

    def test_m5_installer_radio_modes(self):
        for mode, value in (("off", "OFF"), ("required", "ON")):
            with self.subTest(mode=mode):
                output = self.installer_output("apt-get", mode)
                configure = next(line for line in output.splitlines()
                                 if line.startswith(f"+ cmake -S {ROOT} -B "))
                for backend in ("AIRSPY", "RTLSDR", "SOAPYSDR"):
                    for flag in ("ENABLE", "REQUIRE"):
                        self.assertIn(f"-DDSD_{flag}_{backend}={value}", configure.split())

    def test_m6_distro_package_commands(self):
        for manager, expected, command in (("apk", "airspyone-host-dev", "+ apk add "),
                                           ("dnf", "airspyone_host-devel", "+ dnf -y install "),
                                           ("zypper", "airspy-devel", "+ zypper ")):
            with self.subTest(manager=manager):
                output = self.installer_output(manager, "required")
                packages = [word for line in output.splitlines() if line.startswith(command)
                            for word in line.split()]
                self.assertIn(expected, packages)
                self.assertNotIn("airspy-dev", packages)

    def copy_overlay_pin_check(self):
        for name in ("tools/ci-dependency-pins.env", "tools/check_vcpkg_overlay_pins.sh",
                     "tools/usb_dependency_patches.sh"):
            dest = self.work / name
            dest.parent.mkdir(exist_ok=True)
            shutil.copy2(ROOT / name, dest)
        shutil.copytree(ROOT / "vcpkg-ports", self.work / "vcpkg-ports")
        shutil.copytree(PATCHES, self.work / "android/third_party/patches")
        return ["bash", str(self.work / "tools/check_vcpkg_overlay_pins.sh")]

    def test_ncurses_archive_drift_is_rejected_and_repaired(self):
        # The ncurses overlay downloads a release archive, not a GitHub commit: its
        # manifest's version names the archive and its SHA512 pins it.
        command = self.copy_overlay_pin_check()
        self.assert_success(run(command, cwd=self.work))
        port = self.work / "vcpkg-ports/ncurses/portfile.cmake"
        manifest = self.work / "vcpkg-ports/ncurses/vcpkg.json"
        port_text = port.read_text()
        manifest_text = manifest.read_text()
        self.assertIn('/ncurses-${VERSION}.tar.gz"', port_text)
        cases = (
            (port, port_text, re.sub(r"(?m)^(\s*SHA512 )\S+", rf"\g<1>{'0' * 128}", port_text),
             "vcpkg-ports/ncurses/portfile.cmake: SHA512"),
            (manifest, manifest_text, manifest_text.replace('"version": "6.5"', '"version": "6.6"'),
             "vcpkg-ports/ncurses/vcpkg.json: version 6.6 does not match NCURSES_VERSION"),
        )
        for path, original, drifted, message in cases:
            with self.subTest(path=path.name):
                self.assertNotEqual(drifted, original)
                path.write_text(drifted)
                rejected = run(command, cwd=self.work)
                self.assertEqual(rejected.returncode, 1, rejected.stdout)
                self.assertIn(message, rejected.stdout)
                self.assert_success(run(command + ["--fix"], cwd=self.work))
                self.assertEqual(path.read_text(), original)
                self.assert_success(run(command, cwd=self.work))

    def test_m8_overlay_drift_is_rejected_and_repaired(self):
        command = self.copy_overlay_pin_check()
        self.assert_success(run(command, cwd=self.work))
        for port_name in ("airspy", "rtlsdr", "soapysdr", "soapy-airspy", "hackrf", "soapy-hackrf", "codec2",
                          "portaudio"):
            port = self.work / "vcpkg-ports" / port_name / "portfile.cmake"
            original = port.read_text()
            for key, length in (("REF", 40), ("SHA512", 128)):
                with self.subTest(port=port_name, key=key):
                    drifted = re.sub(rf"(?m)^(\s*{key} )\S+", rf"\g<1>{'0' * length}", original)
                    self.assertNotEqual(drifted, original)
                    port.write_text(drifted)
                    rejected = run(command, cwd=self.work)
                    self.assertEqual(rejected.returncode, 1, rejected.stdout)
                    self.assertIn(f"vcpkg-ports/{port_name}/portfile.cmake: {key}", rejected.stdout)
                    self.assert_success(run(command + ["--fix"], cwd=self.work))
                    self.assertEqual(port.read_text(), original)
                    self.assert_success(run(command, cwd=self.work))
        # A changed patch: its port's recorded digest is stale until --fix records the new one.
        android = "android/third_party/patches/"
        for port_name, patch_name in (("airspy", android + "0001-libairspy-wait-for-cancelled-transfers.patch"),
                                      ("rtlsdr", android + "0003-librtlsdr-account-for-every-transfer.patch")):
            with self.subTest(patch=patch_name):
                patch = self.work / patch_name
                # Bytes, so the patch's line endings stay as they are.
                patch_bytes = patch.read_bytes()
                portfile = self.work / "vcpkg-ports" / port_name / "portfile.cmake"
                port_text = portfile.read_text()
                patch.write_bytes(patch_bytes + b"\n")
                rejected = run(command, cwd=self.work)
                self.assertEqual(rejected.returncode, 1, rejected.stdout)
                self.assertIn(f"{port_name}/portfile.cmake: DSD_NEO_PATCH_SERIES_SHA256", rejected.stdout)
                self.assert_success(run(command + ["--fix"], cwd=self.work))
                self.assertNotEqual(portfile.read_text(), port_text)
                self.assert_success(run(command, cwd=self.work))
                patch.write_bytes(patch_bytes)
                portfile.write_text(port_text)
        # A port that stops passing the series to vcpkg_from_github() fails, whatever the recorded series says.
        for port_name in ("airspy", "rtlsdr"):
            with self.subTest(dropped=port_name):
                portfile = self.work / "vcpkg-ports" / port_name / "portfile.cmake"
                port_text = portfile.read_text()
                dropped = re.sub(r"(?m)^\s*(PATCHES )?\$\{dsd_neo_patches\}\n", "", port_text)
                self.assertNotEqual(dropped, port_text)
                portfile.write_text(dropped)
                for args in ([], ["--fix"]):
                    rejected = run(command + args, cwd=self.work)
                    self.assertEqual(rejected.returncode, 1, rejected.stdout)
                    self.assertIn(f"{port_name}/portfile.cmake: vcpkg_from_github() does not pass", rejected.stdout)
                portfile.write_text(port_text)
                self.assert_success(run(command, cwd=self.work))
        # A port that stops applying the series is a hard failure that --fix leaves alone.
        portfile = self.work / "vcpkg-ports/airspy/portfile.cmake"
        port_text = portfile.read_text()
        broken = port_text.replace("    0001-libairspy-wait-for-cancelled-transfers.patch\n",
                                   "    0009-libairspy-wait-for-cancelled-transfers.patch\n")
        self.assertNotEqual(broken, port_text)
        portfile.write_text(broken)
        for args in ([], ["--fix"]):
            rejected = run(command + args, cwd=self.work)
            self.assertEqual(rejected.returncode, 1, rejected.stdout)
            self.assertIn("does not list tools/usb_dependency_patches.sh series libairspy", rejected.stdout)

    def test_m9_aur_declares_and_requires_airspy(self):
        workflow = (ROOT / ".github/workflows/linux-ci.yaml").read_text()
        template = workflow.split("cat > PKGBUILD <<'PKGBUILD'\n", 1)[1].split("          PKGBUILD\n", 1)[0]
        pkgbuild = self.work / "PKGBUILD"
        pkgbuild.write_text(textwrap.dedent(template))
        # Execute the generated build function; the shell function records CMake args.
        script = '''
set -eu
source "$1"
printf 'DEPENDENCY=%s\n' "${depends[@]}"
cmake() { printf 'CMAKE_ARG=%s\n' "$@"; }
build
'''
        result = run(["bash", "-c", script, "test", str(pkgbuild)], cwd=self.work)
        self.assert_success(result)
        self.assertIn("CMAKE_ARG=--build", result.stdout.splitlines())
        self.assertIn("DEPENDENCY=airspy", result.stdout.splitlines())
        self.assertIn("CMAKE_ARG=-DDSD_REQUIRE_AIRSPY=ON", result.stdout.splitlines())


if __name__ == "__main__":
    unittest.main()
