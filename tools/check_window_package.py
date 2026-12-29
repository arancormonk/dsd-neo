#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that a package's copy of Qt is the one the desktop window needs.

A window that starts on the build machine does not show what is missing or wrong: Qt falls back to
another platform plugin, draws a file dialog of its own, or finds a file outside the package. This
checks the packaged files against the kit they come from (tools/ci_fetch_qt.sh):

  - each plugin the window uses on that system is there;
  - each QML module the screens import is there with its library, and so is each module those need,
    and each says of itself what the kit's says; no other folder holds QML modules;
  - each other file of the QML folder, its .qml files and pictures, is one the kit has at that place
    in its own, with the same content;
  - every file of Qt in the package is the kit's file of that name, code for code. Deployment tools
    strip, sign and re-link the files, which leaves their code alone. So a file of another version,
    processor or build, another file under that name and a damaged one are all refused;
  - none is of a debug build, or one of Qt's debugging and design-time plugins, in any folder;
  - every link leads to a file of the package by a relative path that never leaves the package.

--root is the whole package: the AppDir, the unpacked archive or the disk image's folder. --plugins
and --qml are the folders the deployed Qt loads them from, --core its Qt Core library.
"""

import argparse
import re
import struct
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
# Qt's remote debugging and design-time plugins, by their folder in the kit.
REFUSED = ("qmltooling", "qmllint", "qmlls", "designer")
# What the screens import (cmake/qt_ui_probe names the same), each with what it needs in its turn.
MODULES = ("QtQml", "QtQuick", "QtQuick/Window", "QtQuick/Templates", "QtQuick/Controls", "QtQuick/Controls/impl",
           "QtQuick/Controls/Basic", "QtQuick/Controls/Basic/impl", "QtQuick/Dialogs", "QtQuick/Dialogs/quickimpl",
           "QtQuick/Layouts", "Qt/labs/folderlistmodel")
LIBRARY = {"linux": "lib{}.so", "macos": "lib{}.dylib", "windows": "{}.dll"}
CORE_VERSION = re.compile(rb"Qt (\d+\.\d+\.\d+) \(")
DEBUGGING_FILE = re.compile(r"(lib)?qmldbg_.*", re.IGNORECASE)
# The mark of a Qt plugin, in every version of Qt since 5 (qplugin.h). dsd-neo has none of its own.
PLUGIN_MARK = re.compile(rb"QTMETADATA !?|qt-project!\0")
# A name only a library of Qt has: libQt6Gui.so.6, Qt6Gui.dll, QtGui, and Qt 5's.
QT_NAME = re.compile(r"(lib)?Qt(\d|[A-Z]).*")
# The parts of a file no deployment tool changes: its code, its constants, and what a plugin says of itself. windeployqt
# writes into the constants of Qt6Core.dll, so a Windows file is compared by its code and its version resource.
ELF_PARTS = (".text", ".rodata", ".note.qt.metadata", ".qtversion")
MACHO_PARTS = ("__text", "__const", "__cstring", "qtmetadata", ".qtversion")
PE_PARTS = (".text", ".rsrc")


def text_of(name):
    return name.split(b"\0")[0].decode("ascii", "replace")


def whole(data, ranges):
    """Refuse a file that ends before the parts it says it has, whichever of them are compared."""
    if any(start + length > len(data) for start, length in ranges):
        raise IndexError("the file is cut off")


def elf_code(data):
    """The unchanging parts of a 64-bit ELF file, by processor."""
    machine, = struct.unpack_from("<H", data, 0x12)
    table, = struct.unpack_from("<Q", data, 0x28)
    size, count, names_at = struct.unpack_from("<HHH", data, 0x3A)
    segments, = struct.unpack_from("<Q", data, 0x20)
    whole(data, [(table, size * count)] + [struct.unpack_from("<8xQ16xQ", data, segments + 56 * i)
                                          for i in range(struct.unpack_from("<H", data, 0x38)[0])])
    sections = [struct.unpack_from("<II8x8xQQ", data, table + i * size) for i in range(count)]
    whole(data, [(start, length) for _, kind, start, length in sections if kind != 8])  # 8: takes no room in the file
    names = data[sections[names_at][2]:][:sections[names_at][3]]
    return {machine: {text_of(names[name:]): data[start:start + length] for name, _, start, length in sections}}


def macho_code(data):
    """The unchanging parts of a 64-bit Mach-O file, by processor: each one of a universal file."""
    if data.startswith(b"\xca\xfe\xba\xbe"):
        found = {}
        for i in range(struct.unpack_from(">I", data, 4)[0]):
            start, length = struct.unpack_from(">8xII", data, 8 + 20 * i)
            whole(data, [(start, length)])
            found.update(macho_code(data[start:start + length]))
        return found
    processor, = struct.unpack_from("<I", data, 4)
    commands, = struct.unpack_from("<I", data, 16)
    sections, at = {}, 32
    for _ in range(commands):
        kind, length = struct.unpack_from("<II", data, at)
        if kind == 0x19:  # LC_SEGMENT_64
            whole(data, [struct.unpack_from("<QQ", data, at + 40)])
            for i in range(struct.unpack_from("<I", data, at + 64)[0]):
                name, segment, size, start = struct.unpack_from("<16s16s8xQI", data, at + 72 + 80 * i)
                if text_of(segment) == "__TEXT" or text_of(name).startswith("."):
                    sections[text_of(name)] = data[start:start + size]
        at += length
    return {processor: sections}


def pe_code(data):
    """The unchanging parts of a Windows file, by processor."""
    header, = struct.unpack_from("<I", data, 0x3C)
    machine, count = struct.unpack_from("<HH", data, header + 4)
    table = header + 24 + struct.unpack_from("<H", data, header + 20)[0]
    # Where a signed file says its signature is, after everything else (the fifth data directory of a 64-bit file).
    if table >= header + 24 + 112 + 5 * 8:
        whole(data, [struct.unpack_from("<II", data, header + 24 + 112 + 4 * 8)])
    sections = [struct.unpack_from("<8sI4xII", data, table + 40 * i) for i in range(count)]
    whole(data, [(start, size) for _, _, size, start in sections])
    return {machine: {text_of(name): data[start:start + min(used, size)] for name, used, size, start in sections}}


def code(path):
    """The unchanging parts of a program or library, by processor; empty for a file that is none or is damaged."""
    data = path.read_bytes()
    read, parts = ((elf_code, ELF_PARTS) if data.startswith(b"\x7fELF") else
                   (pe_code, PE_PARTS) if data.startswith(b"MZ") else (macho_code, MACHO_PARTS))
    try:
        return {processor: {name: sections[name] for name in parts if name in sections}
                for processor, sections in read(data).items()}
    except (struct.error, IndexError):
        return {}


def same_code(path, kit_file):
    """Whether a packaged file is the kit's, for each processor it is for. A universal one may have lost some."""
    ours, kits = code(path), code(kit_file)
    return bool(ours) and all(parts and kits.get(processor) == parts for processor, parts in ours.items())


def file_problem(path, kit_file):
    if not path.is_file():
        return "is not there"
    return None if same_code(path, kit_file) else "is not the kit's file"


def check_plugins(system, folder, kit):
    problems = []
    for kind, names in PLUGINS[system].items():
        for name in names:
            file = Path(kind) / LIBRARY[system].format(name)
            if problem := file_problem(folder / file, kit / "plugins" / file):
                problems.append(f"the plugin {file.as_posix()} {problem}")
    return problems


def needs(qmldir):
    """The modules a qmldir names on its import and depends lines, as folders. An optional one may be missing."""
    found = re.findall(r"(?m)^\s*(?:default\s+)?(?:import|depends)\s+([\w.]+)", qmldir)
    return [name.replace(".", "/") for name in found]


def check_modules(system, root, folder, kit):
    """Follow the kit's qmldir files, so a package's own cannot leave out what the window needs."""
    problems = []
    waiting, seen = [(module, "the window") for module in MODULES], set()
    while waiting:
        module, wanted_by = waiting.pop(0)
        if module in seen:
            continue
        seen.add(module)
        name = module.replace("/", ".")
        source = kit / "qml" / module
        text = (source / "qmldir").read_text(encoding="utf-8")
        waiting += [(needed, name) for needed in needs(text)]
        path = folder / module / "qmldir"
        if not path.is_file():
            problems.append(f"no QML module {name}, which {wanted_by} needs")
            continue
        if path.read_text(encoding="utf-8", errors="replace") != text:
            problems.append(f"the QML module {name} is not the kit's: its qmldir differs")
        for plugin in re.findall(r"(?m)^\s*(?:optional\s+)?plugin\s+(\S+)", text):
            library = LIBRARY[system].format(plugin)
            if problem := file_problem(path.parent / library, source / library):
                problems.append(f"the library {library} of the QML module {name} {problem}")
    # Qt looks beside the program before it looks in the folder it is told of.
    whole = folder.resolve()
    problems += [f"{path.relative_to(root).as_posix()} is a QML module outside {folder}"
                 for path in root.rglob("qmldir") if not path.resolve().is_relative_to(whole)]
    return problems, len(seen)


def content(path):
    """A file's bytes, those of a text with LF line ends: a checkout or an archive may have changed them."""
    data = path.read_bytes()
    return data if b"\0" in data else data.replace(b"\r\n", b"\n")


def check_module_files(folder, kit):
    """The QML folder's files that are no program or library, which check_files() leaves out, against the kit's."""
    problems = []
    native = set(native_files(folder))
    for path in sorted(folder.rglob("*")):
        if path in native or path.is_symlink() or not path.is_file():
            continue
        place = path.relative_to(folder)
        kit_file = kit / "qml" / place
        if not kit_file.is_file():
            problems.append(f"{place.as_posix()} in {folder} is no file of the kit's QML modules")
        elif content(path) != content(kit_file):
            problems.append(f"{place.as_posix()} in {folder} differs from the kit's")
    return problems


def plain_name(system, path):
    """A file's name without what a deployment may change in it: a Linux library's version, the case on Windows."""
    if system == "windows":
        return path.name.casefold()
    return re.sub(r"\.so(\.\d+)*$", ".so", path.name) if system == "linux" else path.name


def check_files(system, root, kit, core):
    """Every file of Qt in the package, wherever it is and whatever else is asked for."""
    kits, refused = {}, set()
    for part in ("bin", "lib", "plugins", "qml"):
        for path in native_files(kit / part):
            kits.setdefault(plain_name(system, path), []).append(path)
            if part == "plugins" and path.relative_to(kit / part).parts[0] in REFUSED:
                refused.add(plain_name(system, path))
    problems = []
    processors = set(code(core))
    native = set(native_files(root))
    # A file with a name of the kit's counts even when it is empty, and a link counts as the file it leads to. A macOS
    # framework has a header with the name of its library.
    named = {path for path in root.rglob("*")
             if plain_name(system, path) in kits and path.is_file() and path.parent.name != "Headers"}
    for path in sorted(native | named):
        name = path.relative_to(root).as_posix()
        known = kits.get(plain_name(system, path))
        # A debug build of Qt for Windows has names of its own, and what is built with it imports the debug Qt Core.
        if system == "windows" and b"qt6cored.dll" in path.read_bytes().lower():
            problems.append(f"{name} is of a debug build of Qt, or uses one")
        elif plain_name(system, path) in refused or DEBUGGING_FILE.fullmatch(path.name) or (
                path in native and path.parent != root and path.parent.name.lower() in REFUSED):
            problems.append(f"{name} is a debugging or design-time plugin, which a release does not carry")
        elif known is None:
            if QT_NAME.fullmatch(path.name):
                problems.append(f"{name} is a library of Qt that the kit does not have")
            elif PLUGIN_MARK.search(path.read_bytes()):
                problems.append(f"{name} is a Qt plugin that the kit does not have")
        elif not any(same_code(path, kit_file) for kit_file in known):
            problems.append(f"{name} is not the kit's file of that name")
        elif set(code(path)) != processors:
            problems.append(f"{name} is not for the processors Qt Core is for")
    return problems


def check_links(root):
    return [f"the link {path.relative_to(root).as_posix()} leads to {target}, not to a file of the package by a "
            "relative path within it" for path, target in stray_links(root)]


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
        module_problems, count = check_modules(args.system, args.root, args.qml, args.kit)
        problems = (check_plugins(args.system, args.plugins, args.kit) + module_problems
                    + check_module_files(args.qml, args.kit)
                    + check_files(args.system, args.root, args.kit, args.core) + check_links(args.root)
                    + check_core(args.core, args.qt_version))
    for problem in problems:
        print(f"ERROR: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"The package's Qt {args.qt_version} has what the window needs on {args.system} ({count} QML modules).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
