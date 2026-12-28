#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that a package's copy of Qt is the one the desktop window needs.

A window that starts on the build machine does not show what is missing: Qt falls back to another
platform plugin, or draws a file dialog of its own. This checks the packaged files instead:

  - each plugin the window uses on that system is there, and none of Qt's debugging plugins;
  - each QML module the screens import is there with its library, and so is each module those import;
  - no file is of a debug build of Qt, on Windows, where the kit holds both side by side;
  - Qt Core is the version the package's source directions name.

--plugins and --qml are the folders the deployed Qt loads them from, --core the Qt Core library.
"""

import argparse
import re
import sys
from pathlib import Path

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
        "platformthemes": ("qxdgdesktopportal",),  # the desktop's own file dialogs
    },
    "macos": {"platforms": ("qcocoa",)},
    "windows": {"platforms": ("qwindows",)},
}
# Qt's remote debugging and design-time plugins.
REFUSED = ("qmltooling", "qmllint", "qmlls", "designer")
# What the screens import (cmake/qt_ui_probe names the same), each with what it imports in its turn.
MODULES = ("QtQml", "QtQuick", "QtQuick/Window", "QtQuick/Templates", "QtQuick/Controls", "QtQuick/Controls/impl",
           "QtQuick/Controls/Basic", "QtQuick/Controls/Basic/impl", "QtQuick/Dialogs", "QtQuick/Dialogs/quickimpl",
           "QtQuick/Layouts", "Qt/labs/folderlistmodel")
LIBRARY = {"linux": "lib{}.so", "macos": "lib{}.dylib", "windows": "{}.dll"}
CORE_VERSION = re.compile(rb"Qt (\d+\.\d+\.\d+) \(")


def check_plugins(system, folder):
    problems = []
    for kind, names in PLUGINS[system].items():
        for name in names:
            path = folder / kind / LIBRARY[system].format(name)
            if not path.is_file():
                problems.append(f"no plugin {kind}/{path.name}")
    problems += [f"{kind} plugins, which a release does not carry" for kind in REFUSED if (folder / kind).exists()]
    return problems


def imports(qmldir):
    """The modules a qmldir names on its import and depends lines, as folders. An optional one may be missing."""
    found = re.findall(r"(?m)^\s*(?:default\s+)?(?:import|depends)\s+([\w.]+)", qmldir)
    return [name.replace(".", "/") for name in found]


def check_modules(system, folder):
    problems = []
    waiting, seen = [(module, "the window") for module in MODULES], set()
    while waiting:
        module, wanted_by = waiting.pop(0)
        if module in seen:
            continue
        seen.add(module)
        path = folder / module / "qmldir"
        if not path.is_file():
            problems.append(f"no QML module {module.replace('/', '.')}, which {wanted_by} needs")
            continue
        text = path.read_text(encoding="utf-8")
        for plugin in re.findall(r"(?m)^\s*(?:optional\s+)?plugin\s+(\S+)", text):
            library = path.parent / LIBRARY[system].format(plugin)
            if not library.is_file():
                problems.append(f"the QML module {module.replace('/', '.')} lacks its library {library.name}")
        waiting += [(name, module.replace("/", ".")) for name in imports(text)]
    return problems, len(seen)


def check_release_build(folders):
    """Every library of a debug build of Qt imports the debug Qt Core, or is it."""
    problems = []
    for path in sorted({path for folder in folders for path in folder.rglob("*.dll")}):
        if b"Qt6Cored.dll" in path.read_bytes():
            problems.append(f"{path} is of a debug build of Qt")
    return problems


def check_core(core, version):
    found = {match.decode("ascii") for match in CORE_VERSION.findall(core.read_bytes())}
    if found != {version}:
        return [f"{core} is Qt {', '.join(sorted(found)) or 'of no known version'}, not {version}"]
    return []


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--system", choices=sorted(PLUGINS), required=True)
    parser.add_argument("--plugins", type=Path, required=True)
    parser.add_argument("--qml", type=Path, required=True)
    parser.add_argument("--core", type=Path, required=True)
    parser.add_argument("--qt-version", required=True)
    args = parser.parse_args()
    missing = [str(path) for path, there in ((args.plugins, args.plugins.is_dir()), (args.qml, args.qml.is_dir()),
                                             (args.core, args.core.is_file())) if not there]
    if missing:
        print(f"ERROR: not there: {', '.join(missing)}", file=sys.stderr)
        return 1
    problems = check_plugins(args.system, args.plugins)
    module_problems, count = check_modules(args.system, args.qml)
    problems += module_problems
    if args.system == "windows":
        problems += check_release_build((args.plugins, args.qml, args.core.parent))
    problems += check_core(args.core, args.qt_version)
    for problem in problems:
        print(f"ERROR: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"The package's Qt {args.qt_version} has what the window needs on {args.system} ({count} QML modules).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
