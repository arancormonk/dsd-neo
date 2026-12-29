#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that a package's copy of Qt is the one the desktop window needs.

A window that starts on the build machine does not show what is missing or wrong: Qt falls back to
another platform plugin, draws a file dialog of its own, or finds a file outside the package. This
checks the packaged files against the kit they come from (tools/ci_fetch_qt.sh):

  - each plugin the window uses on that system is there, a Qt plugin of the kit's version;
  - each QML module the screens import is there with its library, and so is each module those need,
    and each says of itself what the kit's says;
  - every file of Qt in the package is of the kit's version, and none of a debug build;
  - none of Qt's debugging and design-time plugins is there, in any folder;
  - every link leads to a file of the package, by a relative path.

--root is the whole package: the AppDir, the unpacked archive or the disk image's folder. --plugins
and --qml are the folders the deployed Qt loads them from, --core its Qt Core library.
"""

import argparse
import re
import sys
from pathlib import Path

from check_release_notices import native_files, stray_links

# By folder under plugins/. The window draws no picture but PNG, which Qt Gui reads itself, and makes no TLS connection
# through Qt, so no imageformats/, iconengines/ or tls/ plugin is asked for.
PLUGINS = {
    "linux": {
        "platforms": ("qxcb", "qwayland", "qoffscreen"),  # offscreen: --self-test without a display
        "xcbglintegrations": ("qxcb-egl-integration", "qxcb-glx-integration"),
        "wayland-shell-integration": ("xdg-shell",),
        "wayland-graphics-integration-client": ("qt-plugin-wayland-egl",),
        "wayland-decoration-client": ("bradient",),  # GNOME draws no title bar for a window without one
        "platforminputcontexts": ("composeplatforminputcontextplugin", "ibusplatforminputcontextplugin"),
        # The desktop's own file dialogs. Qt picks this one by itself only in a Flatpak or Snap: the package's start
        # script has to ask for it (QT_QPA_PLATFORMTHEME). The gtk3 one would bring GTK along.
        "platformthemes": ("qxdgdesktopportal",),
    },
    "macos": {"platforms": ("qcocoa",)},
    "windows": {"platforms": ("qwindows",)},
}
# Qt's remote debugging and design-time plugins: their folders, and their files wherever they are.
REFUSED = ("qmltooling", "qmllint", "qmlls", "designer")
REFUSED_FILE = re.compile(r"(lib)?qmldbg_.*")
# What the screens import (cmake/qt_ui_probe names the same), each with what it needs in its turn.
MODULES = ("QtQml", "QtQuick", "QtQuick/Window", "QtQuick/Templates", "QtQuick/Controls", "QtQuick/Controls/impl",
           "QtQuick/Controls/Basic", "QtQuick/Controls/Basic/impl", "QtQuick/Dialogs", "QtQuick/Dialogs/quickimpl",
           "QtQuick/Layouts", "Qt/labs/folderlistmodel")
LIBRARY = {"linux": "lib{}.so", "macos": "lib{}.dylib", "windows": "{}.dll"}
CORE_VERSION = re.compile(rb"Qt (\d+\.\d+\.\d+) \(")
# How a plugin says which Qt it is of (qplugin.h, QPluginMetaData): a mark, the format's version, then Qt's.
PLUGIN_VERSION = re.compile(rb"(?:QTMETADATA !|qt-project!\0)\x01([\x05-\x0f])([\x00-\x63])", re.S)
# The Qt Core symbols and file version a library of Qt carries, and a program that links Qt.
ELF_VERSION = re.compile(rb"\0Qt_6\.(\d+)\0")
MACHO_VERSION = re.compile(rb"qt_version_tag_6_(\d+)\0")
PE_VERSION = re.compile("FileVersion".encode("utf-16-le") + rb"(?:\0\0){1,2}((?:[\d.]\0)+)")


def minor_versions(path):
    """The (major, minor) of each Qt a file says it is of or needs; empty for a file that is none of Qt's."""
    data = path.read_bytes()
    found = {(match[1][0], match[2][0]) for match in PLUGIN_VERSION.finditer(data)}
    if data.startswith(b"MZ"):
        if found or path.name.startswith("Qt6"):
            for match in PE_VERSION.finditer(data):
                parts = match[1].decode("utf-16-le").split(".")
                found.add((int(parts[0]), int(parts[1])))
    else:
        rule = ELF_VERSION if data.startswith(b"\x7fELF") else MACHO_VERSION
        found |= {(6, int(match[1])) for match in rule.finditer(data)}
    return found


def plugin_problem(path, version):
    """What is wrong with a file the window loads as a plugin of Qt @p version, or None."""
    if not path.is_file():
        return "is not there"
    found = {(match[1][0], match[2][0]) for match in PLUGIN_VERSION.finditer(path.read_bytes())}
    if not found:
        return "is no Qt plugin"
    return None if found == {minor(version)} else "is a plugin of another Qt"


def minor(version):
    return tuple(int(part) for part in version.split(".")[:2])


def check_plugins(system, folder, version):
    problems = []
    for kind, names in PLUGINS[system].items():
        for name in names:
            path = folder / kind / LIBRARY[system].format(name)
            if problem := plugin_problem(path, version):
                problems.append(f"the plugin {kind}/{path.name} {problem}")
    return problems


def needs(qmldir):
    """The modules a qmldir names on its import and depends lines, as folders. An optional one may be missing."""
    found = re.findall(r"(?m)^\s*(?:default\s+)?(?:import|depends)\s+([\w.]+)", qmldir)
    return [name.replace(".", "/") for name in found]


def check_modules(system, folder, kit, version):
    """Follow the kit's qmldir files, so a package's own cannot leave out what the window needs."""
    problems = []
    waiting, seen = [(module, "the window") for module in MODULES], set()
    while waiting:
        module, wanted_by = waiting.pop(0)
        if module in seen:
            continue
        seen.add(module)
        name = module.replace("/", ".")
        text = (kit / "qml" / module / "qmldir").read_text(encoding="utf-8")
        waiting += [(needed, name) for needed in needs(text)]
        path = folder / module / "qmldir"
        if not path.is_file():
            problems.append(f"no QML module {name}, which {wanted_by} needs")
            continue
        if path.read_text(encoding="utf-8", errors="replace") != text:
            problems.append(f"the QML module {name} is not the kit's: its qmldir differs")
        for plugin in re.findall(r"(?m)^\s*(?:optional\s+)?plugin\s+(\S+)", text):
            library = path.parent / LIBRARY[system].format(plugin)
            if problem := plugin_problem(library, version):
                problems.append(f"the library {library.name} of the QML module {name} {problem}")
    return problems, len(seen)


def check_files(root, core, version):
    """Every file of Qt in the package: its version, and that it is of a release build and no debugging plugin."""
    problems = []
    for path in root.rglob("*"):
        if (path.is_dir() and path.name in REFUSED) or REFUSED_FILE.fullmatch(path.name):
            problems.append(f"{path.relative_to(root).as_posix()}, which a release does not carry")
    for path in native_files(root):
        name = path.relative_to(root).as_posix()
        # A debug build of Qt for Windows has names of its own, and every library of it imports the debug Qt Core.
        if path.suffix.lower() == ".dll" and b"Qt6Cored.dll" in path.read_bytes():
            problems.append(f"{name} is of a debug build of Qt")
        # Qt Core names every version it is compatible with; check_core() reads its own.
        elif not path.samefile(core) and (found := minor_versions(path)) and found != {minor(version)}:
            versions = ", ".join(f"{a}.{b}" for a, b in sorted(found))
            problems.append(f"{name} is of Qt {versions}, not {version}")
    return problems


def check_links(root):
    return [f"the link {path.relative_to(root).as_posix()} leads to {target}, not to a file of the package by a "
            "relative path" for path, target in stray_links(root)]


def check_core(core, version):
    found = {match.decode("ascii") for match in CORE_VERSION.findall(core.read_bytes())}
    if found != {version}:
        return [f"{core} is Qt {', '.join(sorted(found)) or 'of no known version'}, not {version}"]
    return []


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--system", choices=sorted(PLUGINS), required=True)
    parser.add_argument("--root", type=Path, required=True, help="the whole package")
    parser.add_argument("--plugins", type=Path, required=True)
    parser.add_argument("--qml", type=Path, required=True)
    parser.add_argument("--core", type=Path, required=True)
    parser.add_argument("--kit", type=Path, required=True, help="the Qt kit the package's files come from")
    parser.add_argument("--qt-version", required=True)
    args = parser.parse_args()
    wanted = {args.root: args.root.is_dir(), args.plugins: args.plugins.is_dir(), args.qml: args.qml.is_dir(),
              args.core: args.core.is_file(), args.kit / "qml": (args.kit / "qml").is_dir()}
    problems = [f"{path} is not there" for path, there in wanted.items() if not there]
    whole = args.root.resolve()
    problems += [f"{path} is outside the package {args.root}" for path in (args.plugins, args.qml, args.core)
                 if not path.resolve().is_relative_to(whole)]
    count = 0
    if not problems:
        module_problems, count = check_modules(args.system, args.qml, args.kit, args.qt_version)
        problems = (check_plugins(args.system, args.plugins, args.qt_version) + module_problems
                    + check_files(args.root, args.core, args.qt_version) + check_links(args.root)
                    + check_core(args.core, args.qt_version))
    for problem in problems:
        print(f"ERROR: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"The package's Qt {args.qt_version} has what the window needs on {args.system} ({count} QML modules).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
