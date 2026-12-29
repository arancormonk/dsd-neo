#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Copy the plugins and QML modules of Qt that the desktop window needs from the kit into the AppImage's folder for it.

They are the ones tools/check_window_package.py asks for of the finished package, and the modules those name in their
turn. Of a module only its qmldir and its library are copied: Qt's own modules have their QML files inside the library
too, and take them from there. What the plugins and libraries link is for linuxdeploy to find.
"""

import argparse
import re
import shutil
import sys
from pathlib import Path

from check_window_package import LIBRARY, MODULES, PLUGINS, needs

SYSTEM = "linux"


def modules(kit):
    """Every module the window needs, as a folder under qml/, with the text of its qmldir."""
    waiting, found = list(MODULES), {}
    while waiting:
        name = waiting.pop()
        if name not in found:
            found[name] = (kit / "qml" / name / "qmldir").read_text(encoding="utf-8")
            waiting += needs(found[name])
    return found


def parts(kit):
    """The files to copy, by their path in the kit."""
    for kind, names in PLUGINS[SYSTEM].items():
        for name in names:
            yield Path("plugins", kind, LIBRARY[SYSTEM].format(name))
    for module, qmldir in sorted(modules(kit).items()):
        inside = Path("qml", module)
        # Without this line Qt would look for the module's QML files beside its qmldir.
        if re.search(r"(?m)^\w+\s+[\d.]+\s+\S+\.qml$", qmldir) and not re.search(r"(?m)^prefer :/", qmldir):
            raise ValueError(f"the QML module {module} does not have its QML files in its library")
        yield inside / "qmldir"
        for plugin in re.findall(r"(?m)^\s*(?:optional\s+)?plugin\s+(\S+)", qmldir):
            yield inside / LIBRARY[SYSTEM].format(plugin)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--kit", type=Path, required=True, help="the Qt kit (tools/ci_fetch_qt.sh)")
    parser.add_argument("--to", type=Path, required=True, help="the folder that gets plugins/ and qml/")
    args = parser.parse_args()
    try:
        for part in parts(args.kit):
            target = args.to / part
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(args.kit / part, target)
    except (OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
