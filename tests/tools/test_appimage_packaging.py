#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The AppImage's packaging tools on made-up packages and kits, and the two workflows that run its build.

tools/appimage_libraries.py runs against stand-ins for dpkg, apt-get and readelf; tools/appimage_qt_parts.py against a
kit with a few modules. TOOLS_APPIMAGE_SCRIPTS covers the scripts inside the AppImage.
"""

import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import unittest.mock
from pathlib import Path

from test_check_window_package import elf

ROOT = Path(os.environ.get("DSD_TEST_SOURCE_ROOT", Path(__file__).resolve().parents[2]))
PACKAGING = ROOT / "packaging/appimage"
sys.path.insert(0, str(ROOT / "tools"))


def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / f"tools/{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


libraries = load("appimage_libraries")
parts = load("appimage_qt_parts")
LAUNCHPAD = "https://launchpad.net/ubuntu/+archive/primary/+sourcefiles"


class Case(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.work = Path(self.tmp.name).resolve()

    def write(self, path, data):
        path = self.work / path
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(data, bytes):
            path.write_bytes(data)
        else:
            path.write_text(data, encoding="utf-8")
        return path


class Collect(Case):
    """An installed Ubuntu with two packages: libdemo of the source demo, and libother."""

    def setUp(self):
        super().setUp()
        self.deployed = self.work / "AppDir/usr/lib"
        self.installed = {}
        self.needs = {}
        self.add("libdemo1:amd64", "demo", "1:2.0~rc1+dfsg-1ubuntu2", "libdemo.so.1",
                 "demo's terms\nSee /usr/share/common-licenses/LGPL-2.1.\n")
        self.write("common/LGPL-2.1", "the LGPL 2.1\n")
        self.write("common/CC0-1.0", "the CC0\n")
        for name, value in (("DOC", self.work / "doc"), ("COMMON", self.work / "common")):
            patch = unittest.mock.patch.object(libraries, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        for name, value in (("output_of", self.output_of), ("ubuntu_release", lambda: "22.04")):
            patch = unittest.mock.patch.object(libraries, name, value)
            patch.start()
            self.addCleanup(patch.stop)

    def add(self, package, source, version, library, text=None, deployed=None):
        file = self.write(f"installed/{package.partition(':')[0]}/{library}", elf(library.encode(), b"as built"))
        self.installed[package] = (source, version, file)
        if text is not None:
            self.write(f"doc/{package.partition(':')[0]}/copyright", text)
        self.write(self.deployed / library, elf(deployed or library.encode(), b"stripped and re-linked"))

    def output_of(self, *command):
        """dpkg, dpkg-query, apt-get and readelf, as far as the tool uses them."""
        if command[0] == "dpkg":
            name = command[2].removeprefix("*/")
            found = [f"{package}: {file}\n" for package, (_, _, file) in self.installed.items() if file.name == name]
            if not found:
                raise libraries.LibraryError("no path found")
            return "".join(found)
        if command[0] == "dpkg-query":
            source, version, _ = self.installed[command[-1]]
            return f"{source} {version}"
        if command[0] == "apt-get":
            source, _, version = command[-1].partition("=")
            plain = version.partition(":")[2] or version
            return "Reading package lists...\n" + "".join(
                f"'http://archive.ubuntu.com/ubuntu/pool/main/d/{source}/{name}' {name} 1234 SHA512:00\n"
                for name in (f"{source}_{plain}.dsc", f"{source}_{plain.split('-')[0]}.orig.tar.xz"))
        if command[0] == "sha1sum":
            return hashlib.new("sha1", Path(command[1]).read_bytes(), usedforsecurity=False).hexdigest() + "  file\n"
        self.assertEqual(command[:2], ("readelf", "--dynamic"))
        return "".join(f" 0x01 (NEEDED)             Shared library: [{name}]\n"
                       for name in self.needs.get(Path(command[2]).name, ()))

    def collect(self, own=()):
        output = self.work / "window.json"
        libraries.collect("window", self.deployed, own, output)
        return json.loads(output.read_text(encoding="utf-8"))

    def test_each_library_is_traced_to_its_source_package(self):
        self.add("libdemo-extra1:amd64", "demo", "1:2.0~rc1+dfsg-1ubuntu2", "libdemo-extra-2.0.so.1",
                 "demo's terms\nSee /usr/share/common-licenses/LGPL-2.1.\n")
        self.add("libother3:amd64", "other", "3.1-2", "libother.so.3", "see /usr/share/common-licenses/CC0-1.0'")
        record = self.collect()
        self.assertEqual((record["program"], record["release"]), ("window", "22.04"))
        self.assertEqual(record["packages"]["demo"], {
            "version": "1:2.0~rc1+dfsg-1ubuntu2", "compiled_in": False, "libraries": ["libdemo-extra-2.0.so.1", "libdemo.so.1"],
            "copyright": ["demo's terms\nSee /usr/share/common-licenses/LGPL-2.1.\n"],
            "sources": [f"{LAUNCHPAD}/demo/1:2.0~rc1+dfsg-1ubuntu2/demo_2.0~rc1+dfsg-1ubuntu2.dsc",
                        f"{LAUNCHPAD}/demo/1:2.0~rc1+dfsg-1ubuntu2/demo_2.0~rc1+dfsg.orig.tar.xz"]})
        self.assertEqual(record["packages"]["other"]["libraries"], ["libother.so.3"])
        self.assertEqual(record["common_licenses"], {"LGPL-2.1": "the LGPL 2.1\n", "CC0-1.0": "the CC0\n"})

    def test_a_library_from_pinned_source_is_not_ubuntus(self):
        self.write("own/lib/libours.so.1.2", elf(b"ours"))
        (self.work / "own/lib/libours.so.1").symlink_to("libours.so.1.2")
        self.write(self.deployed / "libours.so.1", elf(b"ours", b"re-linked"))
        self.assertEqual(list(self.collect([self.work / "own"])["packages"]), ["demo"])
        # The system's file under that name is refused, even when a package has it.
        self.add("libours1:amd64", "ours", "1.2-1", "libours.so.1", "terms", b"the system's")
        with self.assertRaisesRegex(libraries.LibraryError, "libours.so.1 is not the one built from pinned source"):
            self.collect([self.work / "own"])

    def test_what_cannot_be_traced_is_refused(self):
        self.add("libother3:amd64", "other", "3.1-2", "libother.so.3", "terms", b"another build")
        with self.assertRaisesRegex(libraries.LibraryError, "libother.so.3 is not the file of that name in"):
            self.collect()
        (self.deployed / "libother.so.3").unlink()
        self.add("libdemo-old1:amd64", "demo", "1.0-1", "libdemo-old.so.1", "terms")
        with self.assertRaisesRegex(libraries.LibraryError, "libraries of demo are from"):
            self.collect()
        (self.deployed / "libdemo-old.so.1").unlink()
        (self.deployed / "liblink.so").symlink_to("libdemo.so.1")
        with self.assertRaisesRegex(libraries.LibraryError, "is not a file"):
            self.collect()

    def test_a_list_compiled_into_a_library_is_traced_to_its_package(self):
        data = self.write("installed/list.dat", "// the list\n")
        digest = self.output_of("sha1sum", str(data)).split()[0].encode()
        self.add("libpsl5:amd64", "libpsl", "0.21-1", "libpsl.so.5", "MIT terms", b"code " + digest)
        self.installed["libpsl5:amd64"][2].write_bytes(elf(b"code " + digest))
        self.installed["publicsuffix"] = ("publicsuffix", "20211207.1025-1", data)
        self.write("doc/publicsuffix/copyright", "MPL terms")
        with unittest.mock.patch.object(libraries, "COMPILED_IN", {"libpsl": ("publicsuffix", data)}):
            packages = self.collect()["packages"]
            self.assertEqual((packages["publicsuffix"]["version"], packages["publicsuffix"]["libraries"],
                              packages["publicsuffix"]["compiled_in"]), ("20211207.1025-1", ["libpsl.so.5"], True))
            self.assertFalse(packages["libpsl"]["compiled_in"])
            self.assertTrue(packages["publicsuffix"]["sources"][0].endswith("/publicsuffix_20211207.1025-1.dsc"))
            data.write_text("// a newer list\n", encoding="utf-8")
            with self.assertRaisesRegex(libraries.LibraryError, "libpsl.so.5 was not built with the list.dat of the inst"):
                self.collect()

    def test_libraries_nothing_asks_for_are_removed(self):
        for name in ("libused.so.1", "libunused.so.1", "libonly-for-unused.so.1"):
            self.write(self.deployed / name, elf(name.encode()))
        self.write("AppDir/usr/bin/program", elf(b"program"))
        self.write("AppDir/usr/plugins/libplugin.so", elf(b"plugin"))
        self.needs = {"program": ["libdemo.so.1", "libc.so.6"], "libplugin.so": ["libused.so.1"],
                      "libunused.so.1": ["libonly-for-unused.so.1", "libused.so.1"]}
        self.assertEqual(libraries.prune(self.work / "AppDir/usr", self.deployed),
                         ["libonly-for-unused.so.1", "libunused.so.1"])
        self.assertEqual(sorted(path.name for path in self.deployed.iterdir()), ["libdemo.so.1", "libused.so.1"])
        # A plugin is nobody's library, so nothing has to ask for it.
        self.assertTrue((self.work / "AppDir/usr/plugins/libplugin.so").is_file())


class Notices(Case):
    def setUp(self):
        super().setUp()
        self.terminal = self.record("terminal", "20.04", demo=("1.0-1", ["libdemo-1.0.so.1"], "old terms\n"),
                                    shared=("5-1", ["libshared.so.5"], "the same terms\n"))
        self.window = self.record("window", "22.04", demo=("2.0-1", ["libdemo-2.0.so.1"], "new terms\n"),
                                  shared=("6-1", ["libshared.so.6"], "the same terms\n"))
        self.reviewed = {
            "demo": {"license": "MIT", "terminal": ["libdemo-1.0"], "window": ["libdemo-2.0"], "copyright_sha256": {
                "20.04": libraries.digest(["old terms\n"]), "22.04": libraries.digest(["new terms\n"])}},
            "shared": {"license": "curl", "terminal": ["libshared"], "window": ["libshared"], "copyright_sha256": {
                "20.04": libraries.digest(["the same terms\n"]), "22.04": libraries.digest(["the same terms\n"])}}}

    @staticmethod
    def record(program, release, **packages):
        return {"program": program, "release": release, "common_licenses": {"GPL-2": "the GPL 2\n"}, "packages": {
            source: {"version": version, "libraries": names, "copyright": [text], "compiled_in": source == "data",
                     "sources": [f"https://example.org/{source}_{version}.dsc"]}
            for source, (version, names, text) in packages.items()}}

    def run_tool(self, *more):
        shutil.rmtree(self.work / "doc", ignore_errors=True)
        (self.work / "doc").mkdir()
        arguments = []
        for name, record in (("terminal", self.terminal), ("window", self.window)):
            arguments += ["--collected", str(self.write(f"{name}.json", json.dumps(record)))]
        reviewed = self.write("reviewed.json", json.dumps({"packages": self.reviewed}))
        return subprocess.run(
            [sys.executable, str(ROOT / "tools/appimage_libraries.py"), "notices", *arguments, "--doc-dir",
             str(self.work / "doc"), "--overview", str(self.work / "overview.txt"), "--sources",
             str(self.work / "sources.json"), "--reviewed", str(reviewed), *more], capture_output=True, text=True, check=False)

    def test_the_package_gets_each_text_and_the_directions_each_source(self):
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result.stderr)
        folder = self.work / "doc/licenses/ubuntu"
        self.assertEqual(sorted(path.relative_to(folder).as_posix() for path in folder.rglob("*") if path.is_file()),
                         ["common-licenses/GPL-2.txt", "demo.txt", "shared.txt"])
        demo = (folder / "demo.txt").read_text(encoding="utf-8")
        self.assertLess(demo.index("demo 1.0-1 (Ubuntu 20.04)"), demo.index("old terms"))
        self.assertLess(demo.index("demo 2.0-1 (Ubuntu 22.04)"), demo.index("new terms"))
        # One text for both versions is there once, under both.
        shared = (folder / "shared.txt").read_text(encoding="utf-8")
        self.assertEqual(shared.count("the same terms"), 1)
        self.assertIn("shared 5-1 (Ubuntu 20.04), shared 6-1 (Ubuntu 22.04)\n", shared)
        overview = (self.work / "overview.txt").read_text(encoding="utf-8")
        self.assertIn("usr/lib, from Ubuntu 20.04, for the terminal program:\n\ndemo 1.0-1\n  MIT\n  libdemo-1.0.so.1\n",
                      overview)
        self.assertIn("usr/gui/lib, from Ubuntu 22.04, for the window program:\n", overview)
        self.assertEqual(json.loads((self.work / "sources.json").read_text(encoding="utf-8"))[:2], [
            {"name": "demo", "version": "1.0-1", "license": "MIT", "sources": ["https://example.org/demo_1.0-1.dsc"]},
            {"name": "demo", "version": "2.0-1", "license": "MIT", "sources": ["https://example.org/demo_2.0-1.dsc"]}])

    def test_terms_can_differ_by_release_and_say_what_they_rest_on(self):
        self.reviewed["demo"]["license"] = {"20.04": "LGPL-2.1-or-later", "22.04": "LGPL-3.0-or-later"}
        self.reviewed["demo"]["basis"] = "the sources say so"
        self.window["packages"]["data"] = {**self.window["packages"]["shared"], "compiled_in": True}
        self.reviewed["data"] = {**self.reviewed["shared"], "license": "MPL-2.0"}
        further = {"name": "the runtime", "version": "1", "license": "MIT", "sources": ["https://example.org/r.tar.gz"]}
        more = self.write("further.json", json.dumps([further]))
        result = self.run_tool("--further-sources", str(more))
        self.assertEqual(result.returncode, 0, result.stderr)
        overview = (self.work / "overview.txt").read_text(encoding="utf-8")
        self.assertIn("demo 1.0-1\n  LGPL-2.1-or-later\n  (the sources say so)\n  libdemo-1.0.so.1\n", overview)
        self.assertIn("demo 2.0-1\n  LGPL-3.0-or-later\n", overview)
        self.assertIn("data 6-1\n  MPL-2.0\n  compiled into libshared.so.6\n", overview)
        listed = json.loads((self.work / "sources.json").read_text(encoding="utf-8"))
        self.assertEqual({(entry["name"], entry["version"]): entry["license"] for entry in listed}, {
            ("data", "6-1"): "MPL-2.0", ("demo", "1.0-1"): "LGPL-2.1-or-later", ("demo", "2.0-1"): "LGPL-3.0-or-later",
            ("shared", "5-1"): "curl", ("shared", "6-1"): "curl", ("the runtime", "1"): "MIT"})
        self.assertEqual(listed[-1], further)

    def test_what_nobody_has_reviewed_stops_the_build(self):
        def without(source):
            del self.reviewed[source]

        def another_text():
            self.window["packages"]["demo"]["copyright"] = ["changed terms\n"]

        def another_release():
            self.window["release"] = "26.04"

        def another_library():
            self.window["packages"]["shared"]["libraries"].append("libshared-new.so.1")

        def only_for_the_window():
            self.reviewed["demo"]["terminal"] = []

        for change, words in ((lambda: without("shared"), "shared is not there; it brings libshared.so.5"),
                              (another_text, f"is another: {libraries.digest(['changed terms' + chr(10)])}"),
                              (another_release, "in Ubuntu 26.04 is another"),
                              (another_library, "shared does not list libshared-new for the window program"),
                              (only_for_the_window, "demo does not list libdemo-1.0 for the terminal program")):
            self.setUp()
            change()
            with self.subTest(words=words):
                result = self.run_tool()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(words, result.stderr)
                self.assertFalse((self.work / "overview.txt").exists())


class Runtime(Case):
    def take(self, start, pinned, size):
        appimage = self.write("dsd.AppImage", start + b"hsqs and the file system")
        with unittest.mock.patch.object(libraries, "output_of", lambda *command: f"{size}\n"):
            libraries.take_runtime(appimage, self.write("pinned", pinned), self.work / "runtime")

    def test_the_runtime_is_taken_off_the_finished_file_and_compared(self):
        def runtime(code, digest, tail=b""):
            return elf(code, digest, second=b".digest_md5") + tail

        pinned, start = runtime(b"the runtime", bytes(16), b"more"), runtime(b"the runtime", b"a digest of it..", b"more")
        self.take(start, pinned, len(start))
        self.assertEqual((self.work / "runtime").read_bytes(), start)
        for label, other in (("another program", runtime(b"some runtime", bytes(16), b"more")),
                             ("a longer one", start + b"more"),
                             ("one that differs outside its code", start[:-1] + b"!")):
            with self.subTest(label), self.assertRaisesRegex(libraries.LibraryError, "not start with the pinned runtime"):
                self.take(other, pinned, len(other))
        for label, other in (("no program", b"x" * len(start)), ("a program without the field", elf(b"the runtime")),
                             ("an empty one", b"")):
            with self.subTest(label), self.assertRaisesRegex(libraries.LibraryError, "no field for its digest"):
                self.take(other, pinned, len(other))


class QtParts(Case):
    def setUp(self):
        super().setUp()
        self.kit = self.work / "kit"
        for kind, names in parts.PLUGINS["linux"].items():
            for name in names:
                self.write(self.kit / f"plugins/{kind}/lib{name}.so", name)
        self.write(self.kit / "plugins/qmltooling/libqmldbg_debugger.so", "no")
        for module in {*parts.MODULES, "QtQml/Models"}:
            name = module.replace("/", "").lower()
            self.write(self.kit / f"qml/{module}/qmldir",
                       f"module {module.replace('/', '.')}\nplugin {name}plugin\nprefer :/qt-project.org/imports/{module}/\n"
                       + ("depends QtQml.Models auto\n" if module == "Qt/labs/folderlistmodel" else "")
                       + ("optional import QtQuick.Controls.Fusion auto\n" if module == "QtQuick/Controls" else "")
                       + "Thing 6.0 Thing.qml\n")
            self.write(self.kit / f"qml/{module}/lib{name}plugin.so", name)
            self.write(self.kit / f"qml/{module}/Thing.qml", "Item {}")
        self.write(self.kit / "qml/QtQuick/Controls/Fusion/qmldir", "module QtQuick.Controls.Fusion\nplugin fusion\n")

    def copy(self):
        return subprocess.run([sys.executable, str(ROOT / "tools/appimage_qt_parts.py"), "--kit", str(self.kit), "--to",
                               str(self.work / "gui")], capture_output=True, text=True, check=False)

    def test_what_the_window_needs_is_copied_and_nothing_else(self):
        result = self.copy()
        self.assertEqual(result.returncode, 0, result.stderr)
        copied = {path.relative_to(self.work / "gui").as_posix() for path in (self.work / "gui").rglob("*")
                  if path.is_file()}
        wanted = {f"plugins/{kind}/lib{name}.so" for kind, names in parts.PLUGINS["linux"].items() for name in names}
        for module in {*parts.MODULES, "QtQml/Models"}:
            wanted |= {f"qml/{module}/qmldir", f"qml/{module}/lib{module.replace('/', '').lower()}plugin.so"}
        self.assertEqual(copied, wanted)

    def test_a_kit_that_lacks_a_part_is_refused(self):
        (self.kit / "plugins/platforms/libqwayland.so").unlink()
        result = self.copy()
        self.assertEqual(result.returncode, 1)
        self.assertIn("libqwayland.so", result.stderr)

    def test_a_module_whose_qml_files_are_outside_its_library_is_refused(self):
        qmldir = self.kit / "qml/QtQuick/Layouts/qmldir"
        qmldir.write_text(re.sub(r"(?m)^prefer .*\n", "", qmldir.read_text(encoding="utf-8")), encoding="utf-8")
        result = self.copy()
        self.assertEqual(result.returncode, 1)
        self.assertIn("QtQuick/Layouts does not have its QML files in its library", result.stderr)


class Workflows(unittest.TestCase):
    RELEASE = (ROOT / ".github/workflows/linux-appimage.yaml").read_text(encoding="utf-8")
    PULL_REQUEST = (ROOT / ".github/workflows/linux-appimage-pr.yaml").read_text(encoding="utf-8")

    def test_both_build_with_the_one_script_on_each_processors_own_runner(self):
        for name, text in (("release", self.RELEASE), ("pull request", self.PULL_REQUEST)):
            with self.subTest(workflow=name):
                self.assertEqual(text.count("run: packaging/appimage/build_appimage.sh "), 1)
                self.assertEqual(re.findall(r"- arch: (\S+)\n +runner: (\S+)\n", text),
                                 [("x86_64", "ubuntu-latest"), ("aarch64", "ubuntu-24.04-arm")])
                # The containers are the scripts' business.
                self.assertNotIn("docker run", text)

    def test_the_pull_request_job_always_runs_and_can_only_read(self):
        text = self.PULL_REQUEST
        self.assertRegex(text, r"(?m)^on:\n  pull_request:\n    branches: \[main, master\]\n\n")
        self.assertNotRegex(text, r"(?m)^\s+(- )?(if|paths|paths-ignore|continue-on-error):")
        self.assertRegex(text, r"(?m)^permissions:\n  contents: read\n\njobs:")
        self.assertEqual(text.count("permissions:"), 1)
        self.assertNotIn("secrets.", text)
        self.assertIn("persist-credentials: false", text)
        self.assertNotRegex(text, r"uses: actions/cache@")

    def test_the_source_addresses_are_asked_before_the_directions_are_published(self):
        self.assertIn('qt_source_directions.py links --directions "$APPIMAGE_FILE.qt-source.txt"', self.RELEASE)
        self.assertLess(self.RELEASE.index("qt_source_directions.py links"), self.RELEASE.index("- name: Upload artifact"))
        self.assertNotIn("qt_source_directions.py links", self.PULL_REQUEST)

    @unittest.skipUnless(os.name == "posix" and shutil.which("bash"), "the scripts are Bash")
    def test_the_cache_names_follow_the_pins(self):
        with tempfile.TemporaryDirectory() as folder:
            copy = Path(folder)
            for path in ("tools", "packaging/appimage", "android/third_party/patches"):
                shutil.copytree(ROOT / path, copy / path, ignore=shutil.ignore_patterns("__pycache__"))

            def names(arch):
                return [subprocess.run(["bash", str(copy / "packaging/appimage" / script), arch], capture_output=True,
                                       text=True, check=True).stdout for script in ("dependency_manifest.sh", "qt_kit.sh")]

            before = {arch: names(arch) for arch in ("x86_64", "aarch64")}
            self.assertNotEqual(before["x86_64"], before["aarch64"])
            self.assertRegex(before["aarch64"][1], r"\Aqt-linux-arm64-[0-9a-f]{16}\n\Z")
            pins = copy / "tools/ci-dependency-pins.env"
            original = pins.read_text(encoding="utf-8")
            for pin, arch, changed in (("OPENSSL_SHA", "x86_64", 0), ("SOAPY_SDR_SHA", "aarch64", 0),
                                       ("QT_LINUX_ARM64_ICU_SHA256", "aarch64", 1),
                                       ("QT_LINUX_X86_64_QTBASE_SHA256", "x86_64", 1)):
                with self.subTest(pin=pin):
                    text, count = re.subn(rf"(?m)^{pin}=.*$", f"{pin}={'0' * 40}", original)
                    self.assertEqual(count, 1)
                    pins.write_text(text, encoding="utf-8")
                    after = names(arch)
                    self.assertNotEqual(after[changed], before[arch][changed])
                    self.assertEqual(after[1 - changed], before[arch][1 - changed])
            pins.write_text(original, encoding="utf-8")


class Contents(unittest.TestCase):
    def test_the_entry_opens_the_window(self):
        entry = dict(line.split("=", 1) for line in (PACKAGING / "dsd-neo.desktop").read_text(encoding="utf-8").splitlines()
                     if "=" in line)
        self.assertEqual((entry["Exec"], entry["Terminal"], entry["Icon"]), ("dsd-neo --frontend gui", "false", "dsd-neo"))
        # But for the program's path it is the entry of an installation.
        installed = dict(line.split("=", 1) for line in
                         (ROOT / "apps/dsd-gui/dsd-neo.desktop.in").read_text(encoding="utf-8").splitlines() if "=" in line)
        self.assertEqual({**entry, "Exec": ""}, {**installed, "Exec": ""})

    def test_the_finished_file_is_checked_and_tried(self):
        window = (PACKAGING / "build_window.sh").read_text(encoding="utf-8")
        self.assertLess(window.index("appimagetool --runtime-file /tmp/appimage-runtime"), window.index("/check_package.sh "))
        check = (PACKAGING / "check_package.sh").read_text(encoding="utf-8")
        self.assertIn("--appimage-extract", check)
        self.assertIn("--index notice-index.txt --binary-tree \"$root\" --binary-dir \"$work/runtime\"", check)
        self.assertIn("(RUNPATH)", check)
        self.assertRegex((PACKAGING / "build_appimage.sh").read_text(encoding="utf-8"),
                         r'try_appimage\.sh" "\$repo/\$file" "\$terminal_image" "\$window_image"\n\Z')


if __name__ == "__main__":
    unittest.main()
