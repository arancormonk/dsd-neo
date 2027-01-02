#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The scripts in tools/macos that make and test the macOS DMG, with stand-ins for Apple's and Qt's tools.

A "Mach-O" file here is text: "id", "dep" and "rpath" lines stand for its load commands and "archs" for the processors it
is for. The fake otool, install_name_tool and lipo read and change those lines, and the fake macdeployqt brings what the
real one does. The packages that are run hold shell scripts for programs.
"""

import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(os.environ.get("DSD_TEST_SOURCE_ROOT", Path(__file__).resolve().parents[2]))
MACOS = ROOT / "tools/macos"
# The bash ctest found; the scripts themselves keep to what macOS's bash 3.2 has.
BASH = os.environ.get("DSD_TEST_BASH", "bash")

FAKES = {
    "otool": """
        mode, name = sys.argv[1:]
        lines = [line.split(" ", 1) for line in open(name, encoding="utf-8").read().splitlines()]
        if ["unreadable", mode] in lines:
            sys.exit("malformed object")
        print(name + ":")
        if mode == "-l":
            print("Load command 0\\n      cmd LC_SEGMENT_64")
        for kind, value in lines:
            if mode == "-L" and kind in ("id", "dep"):
                print(f"\\t{value} (compatibility version 1.0.0, current version 1.0.0)")
            elif mode == "-l" and kind == "rpath":
                print(f"          cmd LC_RPATH\\n      cmdsize 40\\n         path {value} (offset 12)")
        """,
    "install_name_tool": """
        name, options = sys.argv[-1], sys.argv[1:-1]
        lines = open(name, encoding="utf-8").read().splitlines()
        if options[0] == "-id":
            lines = [f"id {options[1]}" if line.startswith("id ") else line for line in lines]
        elif options[0] == "-change":
            lines = [f"dep {options[2]}" if line == f"dep {options[1]}" else line for line in lines]
        elif options[0] == "-add_rpath":
            lines.append(f"rpath {options[1]}")
        elif options[0] == "-delete_rpath":
            lines.remove(f"rpath {options[1]}")
        else:
            sys.exit(2)
        open(name, "w", encoding="utf-8").write("\\n".join(lines) + "\\n")
        """,
    "lipo": """
        if sys.argv[1] == "-archs":
            text = open(sys.argv[2], encoding="utf-8").read()
            print(re.search("^archs (.*)$", text, re.M)[1] + " ")
        else:
            name, _, processor, _, out = sys.argv[1:]
            text = open(name, encoding="utf-8").read()
            if "archs " + processor + "\\n" in text:
                sys.exit("must be a fat file")
            open(out, "w", encoding="utf-8").write(re.sub("(?m)^archs .*$", "archs " + processor, text))
        """,
    "sips": "shutil.copy(sys.argv[4], sys.argv[6])",
    "iconutil": """
        names = sorted(os.listdir(sys.argv[-1]))
        open(sys.argv[4], "w", encoding="utf-8").write("\\n".join(names))
        """,
    "codesign": """
        with open(os.environ["FAKE_LOG"], "a", encoding="utf-8") as log:
            log.write(" ".join(sys.argv[1:]) + "\\n")
        """,
}

# macdeployqt's work for an app that links QtCore: the framework, a QML module, and the module's library in PlugIns.
FAKE_MACDEPLOYQT = """
    app, contents = sys.argv[1], os.path.join(sys.argv[1], "Contents")
    kit = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    open(os.environ["FAKE_LOG"], "a", encoding="utf-8").write("macdeployqt " + " ".join(sys.argv[2:]) + "\\n")
    core = contents + "/Frameworks/QtCore.framework"
    os.makedirs(core + "/Versions/A")
    shutil.copy(kit + "/lib/QtCore.framework/Versions/A/QtCore", core + "/Versions/A/")
    os.symlink("A", core + "/Versions/Current")
    os.symlink("Versions/Current/QtCore", core + "/QtCore")
    os.makedirs(contents + "/PlugIns/quick")
    os.makedirs(contents + "/Resources/qml/QtQuick")
    shutil.copy(kit + "/qml/QtQuick/libqtquick2plugin.dylib", contents + "/PlugIns/quick/")
    os.symlink("../../../PlugIns/quick/libqtquick2plugin.dylib", contents + "/Resources/qml/QtQuick/libqtquick2plugin.dylib")
    if os.environ.get("FAKE_DEPLOY_ERROR"):
        print('ERROR: "Could not find a framework"', file=sys.stderr)
    """


def write(path, *lines, executable=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(("\n".join(lines) + "\n").encode("utf-8"))
    if executable:
        path.chmod(0o755)
    return path


def fake(path, body):
    write(path, f"#!{sys.executable}", "import os, re, shutil, sys", textwrap.dedent(body), executable=True)


def values(path, kind):
    """The values of a file's lines of one kind."""
    return [line.split(" ", 1)[1] for line in path.read_text(encoding="utf-8").splitlines() if line.startswith(kind + " ")]


class Workplace(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.work = Path(self.tmp.name).resolve() / "a place"  # a path can have spaces
        for name, body in FAKES.items():
            fake(self.work / "fakes" / name, body)
        self.log = self.work / "log"
        self.log.write_bytes(b"")
        self.vcpkg, self.deps, self.kit = self.work / "vcpkg", self.work / "deps", self.work / "the kit"
        self.env = dict(os.environ, PATH=f"{self.work / 'fakes'}{os.pathsep}{os.environ['PATH']}", FAKE_LOG=str(self.log),
                        VCPKG_TRIPLET_DIR=str(self.vcpkg), DEPS_PREFIX=str(self.deps), DSD_MACOS_DEPLOYMENT_TARGET="26.0",
                        PYTHONDONTWRITEBYTECODE="1")

    def tearDown(self):
        self.tmp.cleanup()

    def run_script(self, script, *arguments, **more):
        return subprocess.run([BASH, str(script), *map(str, arguments)], env={**self.env, **more}, capture_output=True,
                              text=True, check=False, timeout=240)

    def passed(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def library(self, folder, name, *lines):
        return write(folder / "lib" / name, f"id {folder / 'lib' / name}", "archs arm64", *lines)

    def build_trees(self):
        """What vcpkg and the job built: libusb and libcurl, which loads zlib, and librtlsdr, which loads libusb."""
        self.library(self.vcpkg, "libusb-1.0.0.dylib", "dep /usr/lib/libobjc.A.dylib")
        self.library(self.vcpkg, "libz.1.dylib")
        self.library(self.vcpkg, "libcurl.4.dylib", "dep @rpath/libz.1.dylib", "rpath @loader_path")
        self.library(self.deps, "librtlsdr.0.dylib", f"dep {self.vcpkg}/lib/libusb-1.0.0.dylib", f"rpath {self.vcpkg}/lib")
        return ["archs arm64", "dep /System/Library/Frameworks/AppKit.framework/Versions/C/AppKit",
                f"dep {self.deps}/lib/librtlsdr.0.dylib", "dep @rpath/libcurl.4.dylib", f"rpath {self.vcpkg}/lib",
                f"rpath {self.deps}/lib"]


class BundleLibraries(Workplace):
    ALL = ["libcurl.4.dylib", "librtlsdr.0.dylib", "libusb-1.0.0.dylib", "libz.1.dylib"]

    def bundle(self, *lines, options=()):
        program = write(self.work / "package/bin/dsd-neo", *lines)
        result = self.run_script(MACOS / "bundle_libraries.sh", *options, program, self.work / "package/lib",
                                 "@executable_path/../lib", self.vcpkg / "lib", self.deps / "lib")
        return program, result

    def test_the_libraries_come_with_what_they_load_and_find_each_other(self):
        program, result = self.bundle(*self.build_trees())
        self.passed(result)
        libraries = sorted((self.work / "package/lib").iterdir())
        self.assertEqual([path.name for path in libraries], self.ALL)
        for path in [program, *libraries]:
            with self.subTest(file=path.name):
                loads = [dep for dep in values(path, "dep") if not dep.startswith(("/usr/lib/", "/System/"))]
                self.assertEqual([dep for dep in loads if not dep.startswith("@rpath/lib")], [])
                self.assertEqual(values(path, "rpath"),
                                 ["@executable_path/../lib"] if path == program else ["@loader_path"])
                if path != program:
                    self.assertEqual(values(path, "id"), [f"@rpath/{path.name}"])
        self.assertIn("dep /usr/lib/libobjc.A.dylib", (self.work / "package/lib/libusb-1.0.0.dylib").read_text())

    def test_a_file_otool_cannot_read_is_refused(self):
        lines = self.build_trees()
        for mode in ("-L", "-l"):
            with self.subTest(mode=mode):
                shutil.rmtree(self.work / "package", ignore_errors=True)
                self.library(self.vcpkg, "libz.1.dylib", f"unreadable {mode}")
                self.assertNotEqual(self.bundle(*lines)[1].returncode, 0)

    def test_a_library_counts_by_its_real_place(self):
        # A link in vcpkg's folder to the build machine's own library, and one program's library under another's name.
        lines = self.build_trees()
        other = write(self.work / "homebrew/lib/libz.1.dylib", "id x", "archs arm64")
        (self.vcpkg / "lib/libz.1.dylib").unlink()
        (self.vcpkg / "lib/libz.1.dylib").symlink_to(other)
        self.assertIn(f"loads {other}, outside", self.bundle(*lines)[1].stderr)
        shutil.rmtree(self.work / "package")
        (self.vcpkg / "lib/libz.1.dylib").unlink()
        self.library(self.vcpkg, "libz.1.3.dylib")
        (self.vcpkg / "lib/libz.1.dylib").symlink_to("libz.1.3.dylib")
        self.passed(self.bundle(*lines)[1])
        shutil.rmtree(self.work / "package")
        second = self.library(self.deps, "libz.1.dylib")
        _, result = self.bundle(*lines, f"dep {second}")
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"but the libz.1.dylib here is {second}", result.stderr)

    def test_a_library_of_the_build_machine_is_refused(self):
        lines = self.build_trees()
        other = write(self.work / "homebrew/lib/libintl.8.dylib", "id x", "archs arm64")
        _, result = self.bundle(*lines, f"dep {other}")
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"loads {other}, outside {self.vcpkg}/lib {self.deps}/lib", result.stderr)
        _, result = self.bundle(*lines, "dep @rpath/libgone.dylib")
        self.assertEqual(result.returncode, 1)
        self.assertIn("cannot resolve @rpath/libgone.dylib", result.stderr)

    def test_qt_is_left_out_only_when_asked_for(self):
        qt = "dep @rpath/QtCore.framework/Versions/A/QtCore"
        _, result = self.bundle(*self.build_trees(), qt)
        self.assertEqual(result.returncode, 1)
        self.assertIn("QtCore", result.stderr)
        program, result = self.bundle(*self.build_trees(), qt, options=("--leave-qt",))
        self.passed(result)
        self.assertIn(qt, program.read_text(encoding="utf-8"))
        self.assertEqual(sorted(path.name for path in (self.work / "package/lib").iterdir()), self.ALL)


class StageApp(Workplace):
    def setUp(self):
        super().setUp()
        self.build, self.stage = self.work / "build", self.work / "dist/dsd-neo-macos"
        self.contents = self.stage / "DSD-neo.app/Contents"
        write(self.build / "CMakeCache.txt", "CMAKE_PROJECT_VERSION:STATIC=2.14.1")
        write(self.build / "apps/dsd-gui/dsd-neo-gui", *self.build_trees(),
              "dep @rpath/QtCore.framework/Versions/A/QtCore", f"rpath {self.kit}/lib")
        write(self.stage / "bin/dsd-neo", "archs arm64")
        write(self.stage / "lib/libusb-1.0.0.dylib", "archs arm64")
        write(self.stage / "share/doc/dsd-neo/licenses/LGPL-3.0-only.txt", "text")
        write(self.stage / "share/doc/dsd-neo/notice-index.txt", "licenses/LGPL-3.0-only.txt")
        write(self.kit / "lib/QtCore.framework/Versions/A/QtCore", "id @rpath/QtCore.framework/Versions/A/QtCore",
              "archs x86_64 arm64", "rpath @loader_path/../../../")
        write(self.kit / "qml/QtQuick/libqtquick2plugin.dylib", "id x", "archs x86_64 arm64",
              "rpath @loader_path/../../../lib")
        write(self.kit / "plugins/platforms/libqcocoa.dylib", "id x", "archs x86_64 arm64", "rpath @loader_path/../../lib")
        fake(self.kit / "bin/macdeployqt", FAKE_MACDEPLOYQT)

    def stage_app(self, **more):
        return self.run_script(MACOS / "stage_app.sh", self.build, self.stage, self.kit, **more)

    def test_the_app_is_complete_in_itself(self):
        self.passed(self.stage_app())
        with (self.contents / "Info.plist").open("rb") as stream:
            info = plistlib.load(stream)
        self.assertEqual((info["CFBundleExecutable"], info["CFBundleIdentifier"], info["CFBundleShortVersionString"],
                          info["CFBundleVersion"], info["LSMinimumSystemVersion"], info["NSHighResolutionCapable"]),
                         ("dsd-neo-gui", "io.github.arancormonk.dsdneo", "2.14.1", "2.14.1", "26.0", True))
        # The window can be told to listen to the sound input (-i pulse), which macOS ends an app for without this text.
        self.assertTrue(info["NSMicrophoneUsageDescription"])
        icons = (self.contents / "Resources" / info["CFBundleIconFile"]).read_text(encoding="utf-8").split()
        self.assertEqual(icons, ["icon_128x128.png", "icon_128x128@2x.png", "icon_16x16.png", "icon_16x16@2x.png",
                                 "icon_256x256.png", "icon_32x32.png", "icon_32x32@2x.png"])
        # Its own notices, where notice_folder.cpp looks for them in an app.
        self.assertTrue((self.contents / "Resources/doc/dsd-neo/notice-index.txt").is_file())
        self.assertTrue((self.contents / "Resources/doc/dsd-neo/licenses/LGPL-3.0-only.txt").is_file())
        self.assertIn("Resources/doc/dsd-neo", (ROOT / "apps/dsd-gui/notice_folder.cpp").read_text(encoding="utf-8"))
        self.assertEqual((self.contents / "Resources/qt.conf").read_text(encoding="utf-8").splitlines(),
                         ["[Paths]", "Plugins = PlugIns", "QmlImports = Resources/qml"])
        self.assertEqual(sorted(path.name for path in (self.contents / "Frameworks").iterdir()),
                         ["QtCore.framework", *BundleLibraries.ALL])
        # One processor, and no path that leads out of the app.
        code = [path for path in self.contents.rglob("*") if path.is_file() and not path.is_symlink()
                and b"archs " in path.read_bytes()]
        self.assertEqual(len(code), 8)
        for path in code:
            with self.subTest(file=path.name):
                self.assertEqual(values(path, "archs"), ["arm64"])
        for path in (self.contents / "PlugIns").rglob("*.dylib"):
            self.assertEqual(values(path, "rpath"), ["@loader_path/../../Frameworks"])
        self.assertEqual(values(self.contents / "MacOS/dsd-neo-gui", "rpath"), ["@executable_path/../Frameworks"])
        self.assertTrue(os.access(self.stage / "bin/dsd-neo-gui", os.X_OK))

    def test_macdeployqt_gets_the_screens_and_brings_no_plugins(self):
        self.passed(self.stage_app())
        options = self.log.read_text(encoding="utf-8").splitlines()[0].split(" ", 1)[1]
        self.assertEqual(options, f"-no-plugins -no-codesign -qmldir={ROOT / 'src/ui/qt/qml'}")
        self.assertTrue((ROOT / "src/ui/qt/qml/Main.qml").is_file())

    def test_an_error_of_macdeployqt_counts_though_it_ends_with_success(self):
        result = self.stage_app(FAKE_DEPLOY_ERROR="1")
        self.assertEqual(result.returncode, 1)
        self.assertIn("macdeployqt did not finish", result.stderr)

    def test_a_file_for_another_processor_is_refused(self):
        write(self.kit / "lib/QtCore.framework/Versions/A/QtCore", "id x", "archs x86_64")
        result = self.stage_app()
        self.assertEqual(result.returncode, 1)
        self.assertIn("QtCore is for x86_64, not for arm64", result.stderr)

    def test_what_holds_other_code_is_signed_after_it(self):
        self.passed(self.stage_app())
        self.log.write_bytes(b"")
        self.passed(self.run_script(MACOS / "sign_package.sh", self.stage))
        lines = self.log.read_text(encoding="utf-8").splitlines()
        app = self.stage / "DSD-neo.app"
        self.assertEqual(lines[-2:], [f"--force --sign - {app}", f"--verify --deep --strict --verbose=2 {app}"])
        signed = [line.removeprefix("--force --sign - ") for line in lines[:-2]]
        self.assertEqual(signed[-1], str(self.contents / "Frameworks/QtCore.framework"))
        self.assertEqual(sorted(signed[:-1]), sorted(map(str, [
            self.stage / "bin/dsd-neo", *self.stage.glob("lib/*.dylib"), *self.contents.glob("Frameworks/*.dylib"),
            *self.contents.glob("PlugIns/*/*.dylib")])))


class StartScript(Workplace):
    """bin/dsd-neo-gui; CLI_LAUNCH_WINDOW starts it by the real dsd-neo."""

    def test_it_becomes_the_apps_program(self):
        folder = self.work / "a folder/dsd-neo-macos"
        write(folder / "bin/x")
        script = folder / "bin/dsd-neo-gui"
        shutil.copy(ROOT / "packaging/macos/dsd-neo-gui.sh", script)
        script.chmod(0o755)
        program = write(folder / "DSD-neo.app/Contents/MacOS/dsd-neo-gui", "#!/bin/sh", 'echo "$0|$#|$1|$$"', "exit 7",
                        executable=True)
        with subprocess.Popen([str(script), "an option"], stdout=subprocess.PIPE, text=True) as process:
            out = process.communicate(timeout=60)[0]
        self.assertEqual((process.returncode, out), (7, f"{program}|1|an option|{process.pid}\n"))
        shutil.move(folder / "DSD-neo.app", self.work / "DSD-neo.app")
        result = subprocess.run([str(script)], capture_output=True, text=True, check=False)
        self.assertEqual((result.returncode, result.stderr),
                         (1, f"DSD-neo.app is not in {folder}. Open it where it is now.\n"))


class TestDmg(Workplace):
    """test_dmg.sh on an image that is a folder, whose programs are shell scripts."""

    def setUp(self):
        super().setUp()
        tools = self.work / "tools"
        shutil.copytree(MACOS, tools)
        write(tools / "check_package.sh", 'echo "check_package $*" >> "$FAKE_LOG"', executable=True)
        self.script = tools / "test_dmg.sh"
        self.kit.mkdir()
        fake(self.work / "fakes/hdiutil", """
            open(os.environ["FAKE_LOG"], "a", encoding="utf-8").write("hdiutil " + sys.argv[1] + "\\n")
            if sys.argv[1] == "attach":
                shutil.copytree(sys.argv[2], sys.argv[-1], symlinks=True, dirs_exist_ok=True)
            """)
        fake(self.work / "fakes/sleep", "import time; time.sleep(0.2)")
        # A window is there once its stand-in is ready to be asked to end.
        fake(self.work / "fakes/osascript", f"""
            ready = os.path.exists({str(self.work)!r} + "/ready-" + sys.argv[-1])
            print(os.environ.get("FAKE_WINDOWS", "1") if ready else "0")
            """)
        # macOS would list the libraries of the stand-in's Python as well.
        fake(self.work / "fakes/env", """
            names = {"DYLD_PRINT_LIBRARIES": "FAKE_PRINT_LIBRARIES"}
            environment, rest = {}, sys.argv[2:]
            while "=" in rest[0]:
                name, value = rest.pop(0).split("=", 1)
                environment[names.get(name, name)] = value
            if sys.argv[1] != "-i":
                sys.exit(2)
            os.execve(rest[0], rest, environment)
            """)
        write(self.work / "fakes/open", "#!/bin/sh", '[ "$1 $2 $4 $7 $8" = "-n --stdout --stderr --args --self-test" ] || exit 2',
              'exec env -i PATH=/usr/bin:/bin "$6/Contents/MacOS/dsd-neo-gui" --self-test > "$3"', executable=True)
        self.image = self.work / "image"
        folder = self.image / "dsd-neo-macos"
        write(folder / "dsd-neo.sh", "#!/bin/sh", 'exec "${0%/*}/bin/dsd-neo" "$@"', executable=True)
        shutil.copy(ROOT / "packaging/macos/dsd-neo-gui.sh", write(folder / "bin/dsd-neo-gui"))
        (folder / "bin/dsd-neo-gui").chmod(0o755)
        write(folder / "bin/dsd-neo", "#!/bin/sh", '[ "$1" = -h ] && exit 0',
              '[ $# -eq 0 ] || { [ $# -eq 2 ] && [ "$1" = --frontend ] && [ "$2" = gui ]; } || exit 2',
              '"${0%/*}/dsd-neo-gui" --launched=3 &',
              "child=$!", "trap 'kill -TERM $child' TERM", "wait $child", "code=$?",
              "kill -0 $child 2> /dev/null && { wait $child; code=$?; }", '[ $# -eq 2 ] && exit 1', "exit $code",
              executable=True)
        self.window(folder)

    def window(self, folder, loaded="{app}/Frameworks/QtGui.framework/Versions/A/QtGui", asked=0):
        fake(folder / "DSD-neo.app/Contents/MacOS/dsd-neo-gui", f"""
            import signal, time
            app = os.path.dirname(os.path.dirname(sys.argv[0]))
            if sys.argv[1:] == ["--self-test"]:
                if "FAKE_PRINT_LIBRARIES" in os.environ:
                    for path in (app + "/Frameworks/QtCore.framework/Versions/A/QtCore", "/usr/lib/libSystem.B.dylib",
                                 {loaded!r}.replace("{{app}}", app)):
                        print("dyld[12]: <4C4C4400-5555-3144> " + path, file=sys.stderr)
                if "VCPKG_TRIPLET_DIR" in os.environ or "DEPS_PREFIX" in os.environ:
                    sys.exit(9)  # of the build, which must not reach it
                print("self-test: drawn on platform 'cocoa', graphics API 5, 1000x700")
                sys.exit(0)
            signal.signal(signal.SIGTERM, lambda *_: sys.exit({asked}))
            open({str(self.work)!r} + "/ready-" + str(os.getpid()), "w", encoding="utf-8").close()
            while True:
                time.sleep(0.1)
            """)

    def use_dmg(self, **more):
        """On a runner of GitHub, unless more says otherwise."""
        return self.run_script(self.script, self.image, self.work / "build", self.kit,
                               **{"GITHUB_ACTIONS": "true", "DSD_NEO_DMG_USES_MY_LISTS": "", **more})

    def refused(self, words, **more):
        result = self.use_dmg(**more)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(words, result.stderr)
        self.assertTrue(self.kit.is_dir(), "the kit is back in its place")

    def test_a_good_package_passes(self):
        result = self.use_dmg()
        self.passed(result)
        self.assertEqual(result.stdout.count("self-test: drawn"), 4)  # there and elsewhere, by its program and by macOS
        self.assertIn("opened the window and ended it", result.stdout)
        self.assertTrue(self.kit.is_dir())
        log = self.log.read_text(encoding="utf-8").splitlines()
        self.assertEqual([log[0], log[2]], ["hdiutil attach", "hdiutil detach"])
        self.assertRegex(log[1], r"^check_package .+/image/dsd-neo-macos ")

    def test_elsewhere_the_window_opens_only_when_asked_for(self):
        for more, opens in (({"GITHUB_ACTIONS": ""}, False),
                            ({"GITHUB_ACTIONS": "false", "DSD_NEO_DMG_USES_MY_LISTS": "0"}, False),
                            ({"GITHUB_ACTIONS": "", "DSD_NEO_DMG_USES_MY_LISTS": "1"}, True)):
            with self.subTest(more=more):
                for ready in self.work.glob("ready-*"):
                    ready.unlink()
                result = self.use_dmg(**more)
                self.passed(result)
                self.assertEqual(result.stdout.count("self-test: drawn"), 4)
                self.assertEqual("SKIPPED: dsd-neo without arguments" in result.stdout, not opens)
                self.assertEqual(any(self.work.glob("ready-*")), opens)

    def test_a_library_from_the_build_machine_is_found_out(self):
        for path in ("/opt/homebrew/lib/QtGui.framework/Versions/A/QtGui",
                     "/Library/Frameworks/QtGui.framework/Versions/A/QtGui"):
            with self.subTest(path=path):
                self.window(self.image / "dsd-neo-macos", loaded=path)
                self.refused("the window loaded these from outside")
        self.window(self.image / "dsd-neo-macos", loaded="/Library/Apple/System/Library/x.dylib")
        self.passed(self.use_dmg())

    def test_a_start_that_shows_no_window_fails(self):
        self.refused("dsd-neo without arguments opened no window", FAKE_WINDOWS="0")

    def test_a_window_that_ends_badly_fails(self):
        self.window(self.image / "dsd-neo-macos", asked=3)
        self.refused("the start of the window ended with 3")


class Jobs(unittest.TestCase):
    """The release job and the pull requests' job make the DMG by the same scripts."""

    @staticmethod
    def job(workflow, name):
        text = (ROOT / ".github/workflows" / workflow).read_text(encoding="utf-8")
        return re.search(rf"(?ms)^  {name}:\n(.*?)(?=^  [\w-]+:\n|\Z)", text)[1]

    def test_both_jobs_run_the_same_steps(self):
        release, pull = self.job("macos-ci.yaml", "package-portable-dmg"), self.job("macos-pr.yaml", "build-portable-dmg")
        scripts = [re.findall(r"tools/(?:macos/\w+|ci_fetch_qt)\.sh[^\n]*", job) for job in (release, pull)]
        self.assertEqual(scripts[0], scripts[1])
        self.assertEqual([re.search(r"(\w+)\.sh", line)[1] for line in scripts[0]],
                         ["ci_fetch_qt", "configure", "stage_package", "sign_package", "create_dmg", "test_dmg"])
        for script in MACOS.glob("*.sh"):
            self.assertTrue(os.access(script, os.X_OK), script)
        links = "tools/qt_source_directions.py links"
        self.assertIn(links, release)
        self.assertNotIn(links, pull)  # a server that is down must not stop a pull request

    def test_the_pull_request_job_always_runs_and_may_only_read(self):
        text = (ROOT / ".github/workflows/macos-pr.yaml").read_text(encoding="utf-8")
        self.assertRegex(text, r"(?m)^on:\n  pull_request:\n    branches: \[main, master\]\n\n")
        job = self.job("macos-pr.yaml", "build-portable-dmg")
        self.assertNotRegex(job, r"(?m)^    (if|needs):")
        self.assertRegex(job, r"(?m)^    permissions:\n      contents: read\n    \w")
        self.assertNotIn("secrets.", job)


if __name__ == "__main__":
    unittest.main()
