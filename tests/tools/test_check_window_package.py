#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/check_window_package.py on made-up packages, one per desktop system, and its list of QML modules."""

import importlib.util
import os
import re
import shutil
import struct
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


PROCESSORS = {"linux": (0x3E, 0xB7), "macos": (0x01000007, 0x0100000C), "windows": (0x8664, 0xAA64)}


def elf(text, path=b"", processor=0x3E, second=b".dynstr"):
    """A 64-bit ELF file with @p text for its code and @p path, in the section @p second, for what re-linking changes."""
    parts = [(b"", b""), (b".text", text), (second, path)]
    names = b"\0.text\0" + second + b"\0.shstrtab\0"
    data, sections = b"", b""
    for name, content in [*parts, (b".shstrtab", names)]:
        sections += struct.pack("<II8x8xQQ24x", names.index(name + b"\0") if name else 0, 1, 64 + len(data), len(content))
        data += content
    return struct.pack("<4sBBB9xHHI8x8xQI6xHHH", b"\x7fELF", 2, 1, 1, 3, processor, 1, 64 + len(data), 0, 64,
                       len(parts) + 1, len(parts)) + data + sections


def macho(text, path=b"", processor=0x01000007):
    command = struct.pack("<II16s32xIIII", 0x19, 72 + 80, b"__TEXT", 7, 5, 1, 0)
    start = 32 + 72 + 80
    section = struct.pack("<16s16sQQI28x", b"__text", b"__TEXT", 0, len(text), start)
    return struct.pack("<4sIIIII8x", b"\xcf\xfa\xed\xfe", processor, 0, 6, 1, 72 + 80) + command + section + text + path


def universal(text, path=b"", processors=PROCESSORS["macos"]):
    slices, head = b"", struct.pack(">4sI", b"\xca\xfe\xba\xbe", len(processors))
    start = 8 + 20 * len(processors)
    for processor in processors:
        one = macho(text + str(processor).encode(), path, processor)
        head += struct.pack(">IIIII", processor, 0, start + len(slices), len(one), 0)
        slices += one
    return head + slices


def pe(text, path=b"", processor=0x8664):
    head = b"MZ".ljust(0x3C, b"\0") + struct.pack("<I", 0x40) + b"PE\0\0" + struct.pack("<HH12xHH", processor, 2, 0, 0x2022)
    start = len(head) + 80
    table = struct.pack("<8sIIII16x", b".text", len(text), 0, len(text), start)
    table += struct.pack("<8sIIII16x", b".rdata", len(path), 0, len(path), start + len(text))
    return head + table + text + path


BUILD = {"linux": elf, "macos": universal, "windows": pe}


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
        """A complete package whose files the deployment has re-linked, and the kit they come from."""
        root, kit = self.work / system / "package", self.work / system / "kit"
        shutil.rmtree(self.work / system, ignore_errors=True)

        def both(place, text=None):
            text = text or place.encode()
            self.write(kit / place, BUILD[system](text, b"as built"))
            self.write(root / place, BUILD[system](text, b"re-linked, longer than it was"))

        for kind, names in tool.PLUGINS[system].items():
            for name in names:
                both(f"plugins/{kind}/{tool.LIBRARY[system].format(name)}")
        for module in (*tool.MODULES, "QtQml/Models"):
            name = module.replace("/", "").lower() + "plugin"
            lines = [f"module {module.replace('/', '.')}", f"optional plugin {name}"]
            lines += {"QtQuick/Controls": ["optional import QtQuick.Controls.Material auto",
                                           "default import QtQuick.Controls.Basic auto"],
                      "QtQml": ["import QtQml.Models auto"],
                      "QtQuick/Dialogs": ["depends QtQuick.Layouts auto"]}.get(module, [])
            for place in (root, kit):
                self.write(place / "qml" / module / "qmldir", "\n".join(lines).encode() + b"\n")
            both(f"qml/{module}/{tool.LIBRARY[system].format(name)}")
        both(f"lib/{self.core(system)}", b"\0Qt " + VERSION.encode() + b" (x86_64-little_endian-lp64 shared)\0")
        both(f"lib/{self.gui(system)}")
        for kind in tool.REFUSED:
            self.write(kit / "plugins" / kind / tool.LIBRARY[system].format(f"{kind}_x"), BUILD[system](kind.encode()))
        # Beside Qt's files: the window's program and a library of dsd-neo's own.
        self.write(root / "bin/dsd-neo-gui", BUILD[system](b"the window"))
        self.write(root / "bin" / tool.LIBRARY[system].format("rtlsdr"), BUILD[system](b"a receiver"))
        self.write(root / "lib/Headers" / self.gui(system), b"#include <QtGui/qaction.h>\n")  # as in a framework
        # A folder named like the design-time plugins', in which the kit has pictures and QML.
        for place in (root, kit):
            self.write(place / "qml/QtQuick/Controls/designer/images/button.png", b"\x89PNG\r\n\x1a\n\0\0\0\r")
            self.write(place / "qml/QtQuick/Controls/Button.qml", b"import QtQuick\nItem {}\n")
        return root

    @staticmethod
    def core(system):
        return {"linux": "libQt6Core.so.6", "macos": "QtCore", "windows": "Qt6Core.dll"}[system]

    @staticmethod
    def gui(system):
        return {"linux": "libQt6Gui.so.6", "macos": "QtGui", "windows": "Qt6Gui.dll"}[system]

    def run_tool(self, system, root, version=VERSION):
        return subprocess.run(
            [sys.executable, str(TOOL), "--system", system, "--root", str(root), "--plugins", str(root / "plugins"),
             "--qml", str(root / "qml"), "--core", str(root / "lib" / self.core(system)), "--kit",
             str(root.parent / "kit"), "--qt-version", version], capture_output=True, text=True, check=False)

    def refused(self, system, root, words, **more):
        result = self.run_tool(system, root, **more)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(words, result.stderr)

    def test_a_complete_package_passes(self):
        for system in tool.PLUGINS:
            with self.subTest(system=system):
                result = self.run_tool(system, self.package(system))
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_each_plugin_has_to_be_the_kits(self):
        for system, kinds in tool.PLUGINS.items():
            root = self.package(system)
            good = {path: path.read_bytes() for path in (root / "plugins").rglob("*") if path.is_file()}
            for kind, names in kinds.items():
                for name in names:
                    path = root / "plugins" / kind / tool.LIBRARY[system].format(name)
                    with self.subTest(system=system, plugin=name):
                        path.unlink()
                        self.refused(system, root, f"the plugin {kind}/{path.name} is not there")
                        path.write_bytes(b"")
                        self.refused(system, root, f"the plugin {kind}/{path.name} is not the kit's file")
                        path.write_bytes(good[path])

    def test_every_file_of_qt_is_the_kits_code_for_code(self):
        # Another release or build, another file under the name, another processor, a cut off and an empty one.
        for system, build in BUILD.items():
            root = self.package(system)
            path = root / "lib" / self.gui(system)
            good, text = path.read_bytes(), path.relative_to(root).as_posix().encode()
            other = PROCESSORS[system][1]
            cases = {"another build": build(b"other code"), "cut off": good[:70],
                     "another processor": macho(text, b"", 0x0100000D) if system == "macos" else build(text, b"", other)}
            for label, data in cases.items():
                with self.subTest(system=system, case=label):
                    path.write_bytes(data)
                    self.refused(system, root, f"{text.decode()} is not the kit's file of that name")
        # Wherever it is, a file with a name of the kit's counts, and so does a library of Qt the kit lacks.
        root = self.package("linux")
        self.write(root / "other/libQt6Gui.so.6.10.2", elf(b"older"))
        self.refused("linux", root, "other/libQt6Gui.so.6.10.2 is not the kit's file of that name")
        # An empty file, and a link of that name to another library, count by their name.
        for system in BUILD:
            root = self.package(system)
            (root / "lib" / self.gui(system)).write_bytes(b"")
            with self.subTest(system=system, case="empty"):
                self.refused(system, root, f"lib/{self.gui(system)} is not the kit's file of that name")
        if os.name == "posix":
            root = self.package("linux")
            (root / "lib/libQt6Gui.so.6").unlink()
            (root / "lib/libQt6Gui.so.6").symlink_to("libQt6Core.so.6")
            self.refused("linux", root, "lib/libQt6Gui.so.6 is not the kit's file of that name")
        # So does a plugin the kit lacks, from another Qt on the build machine.
        root = self.package("linux")
        self.write(root / "plugins/imageformats/libqtiff.so", elf(b"code", b"qt-project!\0"))
        self.refused("linux", root, "plugins/imageformats/libqtiff.so is a Qt plugin that the kit does not have")
        for system, name in (("linux", "libQt5Core.so.5"), ("windows", "Qt5Core.dll"), ("macos", "QtWidgets")):
            root = self.package(system)
            self.write(root / "lib" / name, BUILD[system](b"no file of this kit"))
            with self.subTest(system=system, name=name):
                self.refused(system, root, f"lib/{name} is a library of Qt that the kit does not have")

    def test_a_file_without_its_end_is_refused(self):
        # What is missing is not among the parts that are compared, so these are all there.
        for system in BUILD:
            root = self.package(system)
            path = root / "lib" / self.gui(system)
            path.write_bytes(path.read_bytes()[:-1])
            with self.subTest(system=system):
                self.refused(system, root, f"lib/{self.gui(system)} is not the kit's file of that name")

    def test_the_folder_a_package_is_in_does_not_matter(self):
        root = self.package("windows")
        moved = root.parent / "designer"
        root.rename(moved)
        for path in [path for path in (moved / "lib").iterdir() if path.is_file()]:
            path.rename(moved / path.name)
        (moved / "lib").joinpath(self.core("windows")).write_bytes((moved / self.core("windows")).read_bytes())
        result = self.run_tool("windows", moved)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_universal_file_may_be_thinned_but_all_alike(self):
        root = self.package("macos")
        arm = PROCESSORS["macos"][1]
        for path in [path for path in root.rglob("*") if path.is_file()]:
            data = path.read_bytes()
            if data.startswith(b"\xca\xfe\xba\xbe"):
                at, size = struct.unpack_from(">8xII", data, 8 + 20)
                path.write_bytes(data[at:at + size])
        result = self.run_tool("macos", root)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.write(root / "lib/QtGui", macho(b"lib/QtGui" + str(PROCESSORS["macos"][0]).encode()))
        self.assertNotEqual(arm, PROCESSORS["macos"][0])
        self.refused("macos", root, "lib/QtGui is not for the processors Qt Core is for")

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
        shutil.copy(root / "qml/QtQml/qtqmlplugin.dll", root / "qml/QtQuick/qtquickplugin.dll")
        self.refused("windows", root, "qtquickplugin.dll of the QML module QtQuick is not the kit's file")

    def test_a_module_that_says_less_than_the_kits_is_refused(self):
        # Without its plugin line the module asks for no library, and Qt finds nothing in it.
        root = self.package("linux")
        self.write(root / "qml/QtQuick/Controls/qmldir", b"module QtQuick.Controls\n")
        (root / "qml/QtQuick/Controls/libqtquickcontrolsplugin.so").unlink()
        self.refused("linux", root, "the QML module QtQuick.Controls is not the kit's")
        self.refused("linux", root, "libqtquickcontrolsplugin.so of the QML module QtQuick.Controls is not there")

    def test_the_files_of_the_qml_folder_are_the_kits(self):
        # A screen would load an extra or changed file as readily as Qt's own, and no other check reads these.
        controls = "qml/QtQuick/Controls"
        for system in tool.PLUGINS:
            root = self.package(system)
            for name in ("Extra.qml", "images/extra.png", "extra.qmltypes", "Extra/qmldir", "empty.js"):
                path = root / controls / name
                self.write(path, b"" if name == "empty.js" else b"not Qt's")
                with self.subTest(system=system, extra=name):
                    self.refused(system, root, f"QtQuick/Controls/{name} in {root / 'qml'} is no file of the kit's QML modules")
                path.unlink()
            for name in ("Button.qml", "designer/images/button.png", "qmldir"):
                path = root / controls / name
                good = path.read_bytes()
                path.write_bytes(good + b"// more\n")
                with self.subTest(system=system, changed=name):
                    self.refused(system, root, f"QtQuick/Controls/{name} in {root / 'qml'} differs from the kit's")
                path.write_bytes(good)
            # At another place a file of the kit's is an extra one.
            shutil.copy(root / controls / "Button.qml", root / "qml/QtQuick/Button.qml")
            self.refused(system, root, f"QtQuick/Button.qml in {root / 'qml'} is no file of the kit's")
            (root / "qml/QtQuick/Button.qml").unlink()
        # Line ends make no difference to a text, but a picture is compared byte for byte.
        root = self.package("windows")
        self.write(root / controls / "Button.qml", b"import QtQuick\r\nItem {}\r\n")
        result = self.run_tool("windows", root)
        self.assertEqual(result.returncode, 0, result.stderr)
        picture = root / controls / "designer/images/button.png"
        picture.write_bytes(picture.read_bytes().replace(b"\r\n", b"\n"))
        self.refused("windows", root, "designer/images/button.png")

    def test_modules_outside_the_qml_folder_are_refused(self):
        root = self.package("windows")
        self.write(root / "bin/QtQuick/Controls/qmldir", b"module QtQuick.Controls\n")
        self.refused("windows", root, "bin/QtQuick/Controls/qmldir is a QML module outside")

    def test_debugging_plugins_and_debug_builds_are_refused_in_any_folder(self):
        for system in tool.PLUGINS:
            for kind in tool.REFUSED:
                name = tool.LIBRARY[system].format(f"{kind}_x")
                for place in (f"plugins/{kind}/{name}", f"bin/{name.upper() if system == 'windows' else name}"):
                    root = self.package(system)
                    self.write(root / place, BUILD[system](kind.encode()))
                    with self.subTest(system=system, place=place):
                        self.refused(system, root, f"{place} is a debugging or design-time plugin")
        # Those of another Qt too, which the kit does not name.
        for place in ("plugins/qmltooling/libqmldbg_quick3dprofiler.so", "lib/libqmldbg_other.so",
                      "plugins/designer/libqquickwidget.so"):
            root = self.package("linux")
            self.write(root / place, elf(b"code"))
            with self.subTest(place=place):
                self.refused("linux", root, f"{place} is a debugging or design-time plugin")
        for place in ("plugins/platforms/qwindowsd.dll", "bin/Qt6Guid.dll", "bin/dsd-neo-gui.exe"):
            root = self.package("windows")
            self.write(root / place, pe(b"code", b"Qt6Cored.dll\0"))
            with self.subTest(place=place):
                self.refused("windows", root, f"{place} is of a debug build of Qt")

    def test_the_version_is_the_one_asked_for(self):
        root = self.package("linux")
        self.refused("linux", root, f"is Qt {VERSION}, not 6.11.4", version="6.11.4")
        (root / "lib/libQt6Core.so.6").unlink()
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
        # The last one comes back into the package by the name it has here, and an AppImage is mounted under another.
        for target in (str(outside), str(moved), "../../../kit/libqtquickplugin.dylib",
                       "../../../package/PlugIns/quick/libqtquickplugin.dylib"):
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
