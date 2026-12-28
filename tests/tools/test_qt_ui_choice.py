#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""When a build has the desktop window (cmake/QtUi.cmake), over small projects with made-up Qt packages.

Usage: test_qt_ui_choice.py <cmake> <source folder>
"""

import json
import pathlib
import subprocess
import sys
import tempfile

PARTS = ("Core", "Gui", "Network", "Qml", "Quick", "QuickControls2", "QuickDialogs2", "Test")
MODULES = ("QtQuick", "QtQuick/Window", "QtQuick/Templates", "QtQuick/Controls", "QtQuick/Controls/Basic",
           "QtQuick/Dialogs")

PACKAGE = """
set(QT6_INSTALL_PREFIX "{prefix}")
set(QT6_INSTALL_QML "qml")
set(Qt6_FOUND TRUE)
foreach(_part IN LISTS Qt6_FIND_COMPONENTS)
    if(_part IN_LIST _made_up_parts)
        set(Qt6${{_part}}_FOUND TRUE)
    else()
        set(Qt6${{_part}}_FOUND FALSE)
        set(Qt6_FOUND FALSE)
    endif()
endforeach()
"""

VERSION = """
set(PACKAGE_VERSION "{version}")
if(PACKAGE_VERSION VERSION_LESS PACKAGE_FIND_VERSION)
    set(PACKAGE_VERSION_COMPATIBLE FALSE)
else()
    set(PACKAGE_VERSION_COMPATIBLE TRUE)
endif()
"""

PROJECT = """
cmake_minimum_required(VERSION 3.20)
project(choice NONE)
include("{source}/cmake/QtUi.cmake")
if(DSD_ENABLE_QT_UI)
    message(STATUS "choice: built")
else()
    message(STATUS "choice: left out")
endif()
message(STATUS "value: ${{DSD_ENABLE_QT_UI}}")
"""


def make_qt(prefix, version, parts=PARTS, modules=MODULES):
    package = prefix / "lib/cmake/Qt6"
    package.mkdir(parents=True)
    named = "set(_made_up_parts {})\n".format(" ".join(parts))
    (package / "Qt6Config.cmake").write_text(named + PACKAGE.format(prefix=prefix.as_posix()))
    (package / "Qt6ConfigVersion.cmake").write_text(VERSION.format(version=version))
    for module in modules:
        (prefix / "qml" / module).mkdir(parents=True)
        (prefix / "qml" / module / "qmldir").write_text("module x\n")


def preset_value(presets, name):
    """What a configure preset sets DSD_ENABLE_QT_UI to, its own value before those it inherits."""
    preset = presets[name]
    value = preset.get("cacheVariables", {}).get("DSD_ENABLE_QT_UI")
    inherited = preset.get("inherits", [])
    for parent in [inherited] if isinstance(inherited, str) else inherited:
        value = value or preset_value(presets, parent)
    return value


def presets_without_a_value(source):
    """A preset that says nothing builds whatever the machine's Qt allows."""
    listed = json.loads((source / "CMakePresets.json").read_text(encoding="utf-8"))["configurePresets"]
    presets = {preset["name"]: preset for preset in listed}
    return [name for name in presets if preset_value(presets, name) is None]


def main():
    cmake, source = sys.argv[1], pathlib.Path(sys.argv[2])
    without = lambda all_of, one: tuple(name for name in all_of if name != one)  # noqa: E731
    qts = {
        "none": None,
        "whole": ("6.12.1",),
        "just enough": ("6.9.0",),
        "old": ("6.8.2",),
        "without Dialogs": ("6.12.1", without(PARTS, "QuickDialogs2")),
        "without Test": ("6.12.1", without(PARTS, "Test")),
        "without a QML module": ("6.12.1", PARTS, without(MODULES, "QtQuick/Dialogs")),
    }
    cases = (
        ("none", (), "left out", "no Qt 6 was found"),
        ("whole", (), "built", "Desktop window (dsd-neo-gui): ON"),
        ("whole", ("-DDSD_ENABLE_QT_UI=auto",), "built", "ON"),
        ("just enough", (), "built", "ON"),
        ("old", (), "left out", "Qt 6.8.2 is older than 6.9"),
        ("without Dialogs", (), "left out", "this Qt has no QuickDialogs2"),
        ("without Test", (), "built", "ON"),
        ("without Test", ("-DBUILD_TESTING=ON",), "left out", "this Qt has no Test"),
        ("without a QML module", (), "left out", "the QML module QtQuick.Dialogs is not installed"),
        ("whole", ("-DANDROID=ON",), "left out", "Android builds ask for it"),
        ("whole", ("-DDSD_ENABLE_QT_UI=OFF",), "left out", "value: OFF"),
        ("none", ("-DDSD_ENABLE_QT_UI=ON",), "built", "value: ON"),
        ("none", ("-DDSD_ENABLE_QT_UI:BOOL=1",), "built", "value: ON"),
        ("whole", ("-DDSD_ENABLE_QT_UI=maybe",), None, "is AUTO, ON or OFF, not maybe"),
    )
    failed = 0
    for name in presets_without_a_value(source):
        failed += 1
        print("FAIL: the preset {} does not set DSD_ENABLE_QT_UI".format(name), file=sys.stderr)
    with tempfile.TemporaryDirectory() as folder:
        root = pathlib.Path(folder)
        (root / "project").mkdir()
        (root / "project/CMakeLists.txt").write_text(PROJECT.format(source=source.as_posix()))
        for name, qt in qts.items():
            if qt is not None:
                make_qt(root / name.replace(" ", "-"), *qt)
        for number, (name, options, choice, says) in enumerate(cases):
            ran = subprocess.run(
                [cmake, "-S", str(root / "project"), "-B", str(root / "build{}".format(number)),
                 "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF", "-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY",
                 "-DCMAKE_FIND_ROOT_PATH={}".format((root / name.replace(" ", "-")).as_posix()),
                 "-DCMAKE_PREFIX_PATH=/", *options],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
            out = " ".join(ran.stdout.decode("utf-8", "replace").split())
            right = says in out and (ran.returncode != 0 if choice is None
                                     else ran.returncode == 0 and "choice: " + choice in out)
            if not right:
                failed += 1
                print("FAIL: Qt {}, {}: wanted {!r} and {!r} in\n{}".format(name, options, choice, says, out),
                      file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
