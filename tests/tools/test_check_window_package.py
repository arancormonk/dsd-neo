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
sys.path.insert(0, str(TOOL.parent))  # it shares code with the tool beside it
SPEC = importlib.util.spec_from_file_location("check_window_package", TOOL)
tool = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(tool)
VERSION = "6.11.3"


def plugin(system, minor=11):
    """The start of a library of the system, and what makes it a plugin of Qt 6.<minor>."""
    if system == "linux":
        return b"\x7fELF\0Qt_6.%d\0qt-project!\0\x01\x06%c\x02" % (minor, minor)
    if system == "macos":
        return b"\xcf\xfa\xed\xfe\0_qt_version_tag_6_%d\0QTMETADATA !\x01\x06%c\0" % (minor, minor)
    return b"MZ\0QTMETADATA !\x01\x06%c\x01" % minor + library_version(f"6.{minor}.0.0")


def library_version(version):
    return b"\0" + "FileVersion\0".encode("utf-16-le") + b"\0\0" + (version + "\0").encode("utf-16-le")


def library(system, minor=11):
    if system == "windows":
        return b"MZ" + library_version(f"6.{minor}.3.0")
    return plugin(system, minor).split(b"qt-project!" if system == "linux" else b"QTMETADATA !")[0]


class CheckWindowPackage(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.work = Path(self.tmp.name).resolve()

    def tearDown(self):
        self.tmp.cleanup()

    @staticmethod
    def write(path, data):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def package(self, system):
        """A complete package, and the kit it comes from."""
        root, kit = self.work / system / "package", self.work / system / "kit"
        shutil.rmtree(self.work / system, ignore_errors=True)
        for kind, names in tool.PLUGINS[system].items():
            for name in names:
                self.write(root / "plugins" / kind / tool.LIBRARY[system].format(name), plugin(system))
        for module in (*tool.MODULES, "QtQml/Models"):
            name = module.replace("/", "").lower() + "plugin"
            lines = [f"module {module.replace('/', '.')}", f"optional plugin {name}"]
            lines += {"QtQuick/Controls": ["optional import QtQuick.Controls.Material auto",
                                           "default import QtQuick.Controls.Basic auto"],
                      "QtQml": ["import QtQml.Models auto"],
                      "QtQuick/Dialogs": ["depends QtQuick.Layouts auto"]}.get(module, [])
            for place in (root, kit):
                self.write(place / "qml" / module / "qmldir", "\n".join(lines).encode() + b"\n")
            self.write(root / "qml" / module / tool.LIBRARY[system].format(name), plugin(system))
        self.write(root / "lib/core", library(system)[:4] + b"\0Qt_6.8\0qt_version_tag_6_2\0Qt " + VERSION.encode()
                   + b" (x86_64-little_endian-lp64 shared)\0")
        self.write(root / "lib/Qt6Gui.dll", library(system))
        self.write(root / "lib/other", library(system)[:4] + library_version("1.2.0.0"))  # no file of Qt's
        return root

    def run_tool(self, system, root, version=VERSION):
        return subprocess.run(
            [sys.executable, str(TOOL), "--system", system, "--root", str(root), "--plugins", str(root / "plugins"),
             "--qml", str(root / "qml"), "--core", str(root / "lib/core"), "--kit", str(root.parent / "kit"),
             "--qt-version", version], capture_output=True, text=True, check=False)

    def refused(self, system, root, words, **more):
        result = self.run_tool(system, root, **more)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(words, result.stderr)

    def test_a_complete_package_passes(self):
        for system in tool.PLUGINS:
            with self.subTest(system=system):
                result = self.run_tool(system, self.package(system))
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_each_plugin_has_to_be_there_and_be_one(self):
        for system, kinds in tool.PLUGINS.items():
            for kind, names in kinds.items():
                for name in names:
                    path = Path("plugins") / kind / tool.LIBRARY[system].format(name)
                    for data, words in ((None, "is not there"), (b"", "is no Qt plugin"),
                                        (library(system), "is no Qt plugin"),
                                        (plugin(system, 10), "is a plugin of another Qt")):
                        with self.subTest(system=system, plugin=name, words=words):
                            root = self.package(system)
                            if data is None:
                                (root / path).unlink()
                            else:
                                self.write(root / path, data)
                            self.refused(system, root, f"the plugin {kind}/{path.name} {words}")

    def test_a_missing_module_or_its_library_is_named(self):
        root = self.package("linux")
        shutil.rmtree(root / "qml/QtQuick/Dialogs/quickimpl")
        self.refused("linux", root, "no QML module QtQuick.Dialogs.quickimpl")
        # A module that only another one imports or depends on counts as well; an optional one does not (Material).
        root = self.package("linux")
        shutil.rmtree(root / "qml/QtQml/Models")
        self.refused("linux", root, "no QML module QtQml.Models, which QtQml needs")
        root = self.package("macos")
        (root / "qml/QtQml/Models/libqtqmlmodelsplugin.dylib").unlink()
        self.refused("macos", root, "libqtqmlmodelsplugin.dylib of the QML module QtQml.Models is not there")
        root = self.package("windows")
        self.write(root / "qml/QtQuick/qtquickplugin.dll", b"")
        self.refused("windows", root, "qtquickplugin.dll of the QML module QtQuick is no Qt plugin")

    def test_a_module_that_says_less_than_the_kits_is_refused(self):
        # Without its plugin line the module asks for no library, and Qt finds nothing in it.
        root = self.package("linux")
        self.write(root / "qml/QtQuick/Controls/qmldir", b"module QtQuick.Controls\n")
        (root / "qml/QtQuick/Controls/libqtquickcontrolsplugin.so").unlink()
        self.refused("linux", root, "the QML module QtQuick.Controls is not the kit's")
        self.refused("linux", root, "libqtquickcontrolsplugin.so of the QML module QtQuick.Controls is not there")

    def test_debugging_plugins_and_debug_builds_are_refused_in_any_folder(self):
        for place in (*(f"plugins/{kind}/x" for kind in tool.REFUSED), "bin/qmltooling/x", "PlugIns/quick/libqmldbg_tcp.dylib",
                      "bin/qmldbg_debugger.dll"):
            root = self.package("macos")
            self.write(root / place, b"x")
            with self.subTest(place=place):
                self.refused("macos", root, "which a release does not carry")
        for place in ("plugins/platforms/qwindowsd.dll", "qml/QtQuick/xd.dll", "bin/Qt6Guid.dll"):
            root = self.package("windows")
            self.write(root / place, b"MZ\0Qt6Cored.dll\0")
            with self.subTest(place=place):
                self.refused("windows", root, f"{place} is of a debug build of Qt")

    def test_a_file_of_another_qt_is_refused(self):
        for system in tool.PLUGINS:
            for place, data in (("lib/Qt6Quick.dll", library(system, 10)), ("plugins/imageformats/qx", plugin(system, 12))):
                root = self.package(system)
                self.write(root / place, data)
                with self.subTest(system=system, place=place):
                    self.refused(system, root, f"{place} is of Qt 6.1")
        root = self.package("linux")
        self.refused("linux", root, f"is Qt {VERSION}, not 6.11.4", version="6.11.4")
        self.write(root / "lib/core", b"\x7fELF not Qt")
        self.refused("linux", root, "of no known version")
        (root / "lib/core").unlink()
        self.refused("linux", root, "is not there")

    def test_the_checked_folders_are_the_packages(self):
        root = self.package("linux")
        shutil.move(root / "plugins", root.parent / "plugins")
        if os.name == "posix":
            (root / "plugins").symlink_to("../plugins")
            self.refused("linux", root, "is outside the package")
        else:
            self.refused("linux", root, "is not there")

    @unittest.skipUnless(os.name == "posix", "makes symbolic links")
    def test_links_have_to_stay_in_the_package(self):
        # macdeployqt moves a module's library to PlugIns/ and leaves a link: fine as long as it leads there.
        root = self.package("macos")
        module = root / "qml/QtQuick/libqtquickplugin.dylib"
        moved = root / "PlugIns/quick/libqtquickplugin.dylib"
        moved.parent.mkdir(parents=True)
        module.rename(moved)
        module.symlink_to("../../PlugIns/quick/libqtquickplugin.dylib")
        result = self.run_tool("macos", root)
        self.assertEqual(result.returncode, 0, result.stderr)
        outside = root.parent / "kit/libqtquickplugin.dylib"
        shutil.copy(moved, outside)
        for target in (str(outside), str(moved), "../../../kit/libqtquickplugin.dylib"):
            module.unlink()
            module.symlink_to(target)
            with self.subTest(target=target):
                self.refused("macos", root, "the link qml/QtQuick/libqtquickplugin.dylib leads to")
        module.unlink()
        module.symlink_to("../../PlugIns/quick/libqtquickplugin.dylib")
        (root / "lib/libgone.dylib").symlink_to("libgone.1.dylib")
        self.refused("macos", root, "the link lib/libgone.dylib leads to")

    def test_the_modules_are_those_configure_asks_for(self):
        # One list decides whether a build can have the window (AUTO), the other whether a package has all of it.
        probe = (ROOT / "cmake/qt_ui_probe/CMakeLists.txt").read_text(encoding="utf-8")
        listed = re.search(r"foreach\(\s*_module\s+IN\s+ITEMS\s+(.*?)\)", probe, re.S)[1].split()
        self.assertEqual(sorted(listed), sorted(tool.MODULES))


if __name__ == "__main__":
    unittest.main()
