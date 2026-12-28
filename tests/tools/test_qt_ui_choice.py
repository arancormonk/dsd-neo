#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""When a build has the desktop window (cmake/QtUi.cmake), over small projects with made-up Qt packages.

Usage: test_qt_ui_choice.py <cmake> <source folder> [configure option...]
"""

import concurrent.futures
import json
import pathlib
import subprocess
import sys
import tempfile

PARTS = ("Core", "Gui", "Network", "Qml", "Quick", "QuickControls2", "QuickDialogs2", "Test")
MODULES = ("QtQml", "QtQuick", "QtQuick/Window", "QtQuick/Templates", "QtQuick/Controls", "QtQuick/Controls/impl",
           "QtQuick/Controls/Basic", "QtQuick/Controls/Basic/impl", "QtQuick/Dialogs", "QtQuick/Dialogs/quickimpl",
           "QtQuick/Layouts", "Qt/labs/folderlistmodel")

# A folder on the search path that is no trouble to a build, and none to the lookup either.
ODD = '/no such/[==[folder]==]/$x/"y"'

PACKAGE = """
{first}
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
if(NOT TARGET Qt6::Core)
    add_library(Qt6::Core {kind} IMPORTED)
endif()
function(qt_add_resources)
endfunction()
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
if(DEFINED PARENT_SAYS)
    set(DSD_ENABLE_QT_UI ${{PARENT_SAYS}})
endif()
include("{source}/cmake/QtUi.cmake")
if(DSD_ENABLE_QT_UI)
    message(STATUS "choice: built")
else()
    message(STATUS "choice: left out")
endif()
message(STATUS "value: ${{DSD_ENABLE_QT_UI}}, asked: $CACHE{{DSD_ENABLE_QT_UI}}, kept: [$CACHE{{Qt6_DIR}}]")
get_property(kind CACHE DSD_ENABLE_QT_UI PROPERTY TYPE)
message(STATUS "type: ${{kind}}")
"""


def without(names, one):
    return tuple(name for name in names if name != one)


# Each made-up Qt: its version, the parts and QML modules it has, and what its package does first.
QTS = {
    "none": None,
    "whole": ("6.12.1", PARTS, MODULES, ""),
    "just enough": ("6.10.0", PARTS, MODULES, ""),
    "old": ("6.9.3", PARTS, MODULES, ""),
    "without Dialogs": ("6.12.1", without(PARTS, "QuickDialogs2"), MODULES, ""),
    "without Test": ("6.12.1", without(PARTS, "Test"), MODULES, ""),
    "for a newer CMake": ("6.12.1", PARTS, MODULES, "cmake_minimum_required(VERSION 99.0)"),
    "with a broken test part": ("6.12.1", PARTS, MODULES,
                                'if("QuickTest" IN_LIST Qt6_FIND_COMPONENTS)\nmessage(FATAL_ERROR "broken")\nendif()'),
    "over OpenGL": ("6.12.1", PARTS, MODULES,
                    'if(CMAKE_DISABLE_FIND_PACKAGE_OpenGL)\nmessage(FATAL_ERROR "no OpenGL")\nendif()'),
    "static": ("6.12.1", PARTS, MODULES, "", "STATIC"),
    "with a file gone": ("6.12.1", PARTS, MODULES, 'message(FATAL_ERROR "moc is not there")'),
    **{"without " + module: ("6.12.1", PARTS, without(MODULES, module), "") for module in MODULES},
}

# The Qt, then a list of configures of one build directory: options, whether the window is built (None: configure
# stops), and what configure says.
CASES = (
    ("none", [((), False, "OFF, no Qt 6 was found")]),
    ("whole", [((), True, "Desktop window (dsd-neo-gui): ON")]),
    ("whole", [(("-DDSD_ENABLE_QT_UI=auto",), True, "value: ON")]),
    ("just enough", [((), True, "value: ON")]),
    ("old", [((), False, "Qt 6.9.3 is older than 6.10")]),
    ("without Dialogs", [((), False, "this Qt has no QuickDialogs2")]),
    ("without Test", [((), True, "value: ON")]),
    ("without Test", [(("-DBUILD_TESTING=ON",), False, "this Qt has no Test")]),
    ("for a newer CMake", [((), False, "the installed Qt cannot be used")]),
    ("with a file gone", [((), False, "the installed Qt cannot be used")]),
    ("with a broken test part", [((), True, "value: ON")]),
    ("with a broken test part", [(("-DBUILD_TESTING=ON",), False, "the installed Qt cannot be used")]),
    ("over OpenGL", [((), True, "value: ON")]),
    ("over OpenGL", [(("-DCMAKE_DISABLE_FIND_PACKAGE_OpenGL=ON",), False, "the installed Qt cannot be used")]),
    ("static", [((), False, "this Qt is a static one")]),
    ("whole", [(("-DCMAKE_DISABLE_FIND_PACKAGE_Qt6=ON",), False, "no Qt 6 was found")]),
    ("whole", [(("-DCMAKE_SYSTEM_NAME=Generic",), False, "a cross build has to ask for it")]),
    ("whole", [(("-DDSD_ENABLE_QT_UI=OFF",), False, "value: OFF")]),
    ("none", [(("-DDSD_ENABLE_QT_UI=ON",), True, "value: ON")]),
    ("none", [(("-DDSD_ENABLE_QT_UI:BOOL=1",), True, "value: ON")]),
    ("whole", [(("-DDSD_ENABLE_QT_UI=maybe",), None, "is AUTO, ON or OFF, not MAYBE")]),
    # What a preset starts a directory with gives way to what was asked, then and later.
    ("whole", [(("-DDSD_ENABLE_QT_UI_DEFAULT=OFF",), False, "asked: OFF"),
               (("-DDSD_ENABLE_QT_UI=ON",), True, "asked: ON"),
               (("-DDSD_ENABLE_QT_UI_DEFAULT=OFF",), True, "asked: ON")]),
    ("whole", [(("-DDSD_ENABLE_QT_UI:BOOL=OFF",), False, "type: STRING"),
               (("-DDSD_ENABLE_QT_UI_DEFAULT=AUTO",), False, "value: OFF")]),
    # A parent project's word holds from the first configure on.
    ("whole", [(("-DPARENT_SAYS=OFF",), False, "value: OFF"), ((), False, "value: OFF")]),
    # A Qt that was refused is not kept: the same directory finds the one installed next.
    ("without Dialogs", [((), False, "kept: []"), ("whole", True, "Desktop window (dsd-neo-gui): ON")]),
    # An older Qt ahead on the path is passed over, and what is said is about the one that was taken.
    ("without Dialogs", [(("old first",), False, "this Qt has no QuickDialogs2")]),
    *(("without " + module, [((), False, "the QML module {} is not installed".format(module.replace("/", ".")))])
      for module in MODULES),
)


def make_qt(prefix, version, parts, modules, first, kind="INTERFACE"):
    package = prefix / "lib/cmake/Qt6"
    package.mkdir(parents=True)
    named = "set(_made_up_parts {})\n".format(" ".join(parts))
    (package / "Qt6Config.cmake").write_text(named + PACKAGE.format(prefix=prefix.as_posix(), first=first, kind=kind))
    (package / "Qt6ConfigVersion.cmake").write_text(VERSION.format(version=version))
    for module in modules:
        (prefix / "qml" / module).mkdir(parents=True, exist_ok=True)
        (prefix / "qml" / module / "qmldir").write_text("module x\n")


def folder_of(root, name):
    return (root / name.replace(" ", "-").replace("/", ".")).as_posix()


def run_case(cmake, root, number, options, case):
    """The configures of one build directory in turn; returns what went wrong."""
    name, configures = case
    # Only the made-up Qt can be found, not one of this machine; its programs, which a compiler may need, still can.
    base = [cmake, "-S", str(root / "project"), "-B", str(root / "build{}".format(number)), *options,
            "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF", "-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY"]
    for asked, built, says in configures:
        if isinstance(asked, str):
            name, asked = asked, ()
        folders = folder_of(root, name)
        if asked == ("old first",):
            folders, asked = folder_of(root, "old") + ";" + folders, ()
        ran = subprocess.run([*base, "-DCMAKE_FIND_ROOT_PATH=" + folders,
                              "-DCMAKE_PREFIX_PATH={};{}".format(ODD, folders), *asked],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
        out = " ".join(ran.stdout.decode("utf-8", "replace").split())
        choice = "choice: built" if built else "choice: left out"
        right = ran.returncode != 0 if built is None else ran.returncode == 0 and choice in out
        if not right or says not in out:
            return "Qt {}, {}: wanted {} and {!r} in\n{}".format(name, asked, choice, says, out)
    return None


def preset_value(presets, name):
    """What a configure preset says about the window, its own word before those it inherits."""
    preset = presets[name]
    own = preset.get("cacheVariables", {})
    value = own.get("DSD_ENABLE_QT_UI", own.get("DSD_ENABLE_QT_UI_DEFAULT"))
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
    cmake, source, options = sys.argv[1], pathlib.Path(sys.argv[2]), sys.argv[3:]
    failures = ["the preset {} says nothing about the window".format(name) for name in presets_without_a_value(source)]
    with tempfile.TemporaryDirectory() as folder:
        root = pathlib.Path(folder)
        (root / "project").mkdir()
        (root / "project/CMakeLists.txt").write_text(PROJECT.format(source=source.as_posix()))
        for name, qt in QTS.items():
            if qt is not None:
                make_qt(pathlib.Path(folder_of(root, name)), *qt)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            runs = [pool.submit(run_case, cmake, root, number, options, case) for number, case in enumerate(CASES)]
            failures += [run.result() for run in runs if run.result()]
    for failure in failures:
        print("FAIL: " + failure, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
