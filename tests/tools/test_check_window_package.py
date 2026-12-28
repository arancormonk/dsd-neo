#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/check_window_package.py on made-up packages, one per desktop system, and its list of QML modules."""

import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(os.environ.get("DSD_TEST_SOURCE_ROOT", Path(__file__).resolve().parents[2]))
TOOL = ROOT / "tools/check_window_package.py"
SPEC = importlib.util.spec_from_file_location("check_window_package", TOOL)
tool = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(tool)
VERSION = "6.99.1"


class CheckWindowPackage(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.work = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    @staticmethod
    def write(path, data=b"library\n"):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def package(self, system):
        root = self.work / system
        shutil.rmtree(root, ignore_errors=True)
        for kind, names in tool.PLUGINS[system].items():
            for name in names:
                self.write(root / "plugins" / kind / tool.LIBRARY[system].format(name))
        for module in tool.MODULES:
            name = module.replace("/", "").lower() + "plugin"
            lines = [f"module {module.replace('/', '.')}", f"optional plugin {name}"]
            if module == "QtQuick/Controls":
                lines += ["optional import QtQuick.Controls.Material auto", "default import QtQuick.Controls.Basic auto"]
            if module == "QtQml":
                lines += ["import QtQml.Models auto"]
            if module == "QtQuick/Dialogs":
                lines += ["depends QtQuick.Layouts auto"]
            self.write(root / "qml" / module / "qmldir", "\n".join(lines).encode())
            self.write(root / "qml" / module / tool.LIBRARY[system].format(name))
        self.write(root / "qml/QtQml/Models/qmldir", b"module QtQml.Models\nplugin modelsplugin\n")
        self.write(root / "qml/QtQml/Models" / tool.LIBRARY[system].format("modelsplugin"))
        self.write(root / "lib/core", b"\0Qt " + VERSION.encode() + b" (x86_64-little_endian-lp64 shared)\0")
        return root

    def run_tool(self, system, root, version=VERSION):
        return subprocess.run(
            [sys.executable, str(TOOL), "--system", system, "--plugins", str(root / "plugins"), "--qml",
             str(root / "qml"), "--core", str(root / "lib/core"), "--qt-version", version],
            capture_output=True, text=True, check=False)

    def refused(self, system, root, words, **more):
        result = self.run_tool(system, root, **more)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(words, result.stderr)

    def test_a_complete_package_passes(self):
        for system in tool.PLUGINS:
            with self.subTest(system=system):
                result = self.run_tool(system, self.package(system))
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_each_missing_plugin_is_named(self):
        for system, kinds in tool.PLUGINS.items():
            for kind, names in kinds.items():
                for name in names:
                    file = tool.LIBRARY[system].format(name)
                    with self.subTest(system=system, plugin=name):
                        root = self.package(system)
                        (root / "plugins" / kind / file).unlink()
                        self.refused(system, root, f"no plugin {kind}/{file}")

    def test_a_missing_module_or_its_library_is_named(self):
        root = self.package("linux")
        shutil.rmtree(root / "qml/QtQuick/Dialogs/quickimpl")
        self.refused("linux", root, "no QML module QtQuick.Dialogs.quickimpl")
        # A module that only another one imports or depends on counts as well; an optional one does not (Material).
        root = self.package("linux")
        shutil.rmtree(root / "qml/QtQml/Models")
        self.refused("linux", root, "no QML module QtQml.Models, which QtQml needs")
        root = self.package("macos")
        (root / "qml/QtQml/Models/libmodelsplugin.dylib").unlink()
        self.refused("macos", root, "the QML module QtQml.Models lacks its library libmodelsplugin.dylib")

    def test_debugging_plugins_and_debug_builds_are_refused(self):
        for kind in tool.REFUSED:
            root = self.package("linux")
            self.write(root / "plugins" / kind / "libx.so")
            with self.subTest(kind=kind):
                self.refused("linux", root, f"{kind} plugins")
        for place in ("plugins/platforms/qwindowsd.dll", "qml/QtQuick/xd.dll", "lib/Qt6Guid.dll"):
            root = self.package("windows")
            self.write(root / place, b"MZ\0Qt6Cored.dll\0")
            with self.subTest(place=place):
                self.refused("windows", root, "is of a debug build of Qt")

    def test_another_qt_version_is_refused(self):
        root = self.package("linux")
        self.refused("linux", root, f"is Qt {VERSION}, not 6.99.2", version="6.99.2")
        self.write(root / "lib/core", b"not Qt")
        self.refused("linux", root, "of no known version")
        (root / "lib/core").unlink()
        self.refused("linux", root, "not there")

    def test_the_modules_are_those_configure_asks_for(self):
        # One list decides whether a build can have the window (AUTO), the other whether a package has all of it.
        probe = (ROOT / "cmake/qt_ui_probe/CMakeLists.txt").read_text(encoding="utf-8")
        listed = re.search(r"foreach\(\s*_module\s+IN\s+ITEMS\s+(.*?)\)", probe, re.S)[1].split()
        self.assertEqual(sorted(listed), sorted(tool.MODULES))


if __name__ == "__main__":
    unittest.main()
