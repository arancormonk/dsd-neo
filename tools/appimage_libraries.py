#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Record the libraries the AppImage takes from Ubuntu: where each comes from, its terms and its source code.

  prune    remove the libraries from a folder that no file of the package asks for. linuxdeploy also copies what the
           libraries that it leaves to the system need; the system's own go with those.
  collect  run in the container that deployed them: find the Ubuntu package of each library in a folder, see that it is
           that package's file (stripping it and setting its library path leave its code alone), and take the package's
           source, version and copyright text and the addresses of its source files on Launchpad, which keeps every
           version that Ubuntu published. libpsl has the Public Suffix List compiled in: that list's package is described
           too, once the library names the SHA-1 of the installed list.
  notices  put what the containers collected into the package's documentation folder: licenses/Ubuntu-libraries.txt
           names each library with its package and licence, licenses/ubuntu/ has each package's copyright text and the
           common licence texts those point to. Also write the list of sources that tools/qt_source_directions.py takes.
  runtime  take the runtime off the start of a finished AppImage, where no unpacking shows it, and see that it is the
           pinned one, so that a record can be asked for it.

A library is only taken as reviewed in packaging/appimage/ubuntu-packages.json: its source package has to be there, with
the licence of the libraries taken from it (by Ubuntu release where it differs), their names for that program, and the SHA-256 of the copyright text that was
read for it. So a new library, or changed terms, stop the build until somebody has looked.

collect runs with the Python 3.8 of Ubuntu 20.04.
"""

import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
from pathlib import Path
from urllib.parse import quote

from check_release_notices import native_files
from check_window_package import same_code

ROOT = Path(__file__).resolve().parents[1]
REVIEWED = ROOT / "packaging/appimage/ubuntu-packages.json"
PROGRAMS = {"terminal": "usr/lib", "window": "usr/gui/lib"}
DOC = Path("/usr/share/doc")
COMMON = Path("/usr/share/common-licenses")
COMMON_NAME = re.compile(r"/usr/share/common-licenses/([A-Za-z][A-Za-z0-9]*(?:-[0-9]+(?:\.[0-9]+)*)?)")
SUFFIX = re.compile(r"\.so(\.[0-9]+)*$")
# Data that a library has compiled in from another package: the package and its file.
COMPILED_IN = {"libpsl": ("publicsuffix", Path("/usr/share/publicsuffix/public_suffix_list.dat"))}
LAUNCHPAD = "https://launchpad.net/ubuntu/+archive/primary/+sourcefiles"


class LibraryError(Exception):
    pass


def output_of(*command):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, check=False)
    if result.returncode:
        raise LibraryError(f"{' '.join(command)}: {result.stderr.strip()}")
    return result.stdout


def needed(path):
    """The libraries a program or library names for the loader."""
    return set(re.findall(r"\(NEEDED\)[^\n]*\[([^\]]+)\]", output_of("readelf", "--dynamic", str(path))))


def prune(root, libraries):
    """Delete each library that nothing left in @p root needs, and those only it needed. Return their names."""
    wanted = {path: needed(path) for path in native_files(root)}
    removed = []
    while unused := [path for path in wanted if path.parent == libraries
                     and not any(path.name in names for other, names in wanted.items() if other != path)]:
        for path in unused:
            path.unlink()
            removed.append(path.name)
            del wanted[path]
    return sorted(removed)


def ubuntu_release(os_release=Path("/etc/os-release")):
    text = os_release.read_text(encoding="utf-8")
    found = re.search(r'(?m)^VERSION_ID="?([0-9.]+)"?$', text)
    if not re.search(r"(?m)^ID=ubuntu$", text) or not found:
        raise LibraryError("this is not Ubuntu")
    return found[1]


def owner(library):
    """The installed package a deployed library is from."""
    listed = [line.partition(": ")[::2] for line in output_of("dpkg", "--search", f"*/{library.name}").splitlines()]
    for package, path in listed:
        if Path(path).is_file() and same_code(library, Path(path)):
            return package
    raise LibraryError(f"{library.name} is not the file of that name in {[package for package, _ in listed]}")


def source_files(source, version):
    """The files of a source package, by the names its archive gives them."""
    listed = output_of("apt-get", "source", "--print-uris", "--only-source", f"{source}={version}")
    names = re.findall(r"(?m)^'[^']+' (\S+) \d+", listed)
    if not any(name.endswith(".dsc") for name in names):
        raise LibraryError(f"apt names no source for {source} {version}")
    return [f"{LAUNCHPAD}/{source}/{quote(version, safe=':+~')}/{quote(name, safe='+~')}" for name in names]


def add_package(packages, package, library, compiled_in=False):
    """Describe an installed package, unless it is there already, and add a library that is or holds something of it."""
    source, version = output_of("dpkg-query", "--show", "--showformat=${source:Package} ${source:Version}",
                                package).split()
    text = (DOC / package.partition(":")[0] / "copyright").read_text(encoding="utf-8")
    entry = packages.setdefault(source, {"version": version, "libraries": [], "copyright": [], "compiled_in": compiled_in,
                                         "sources": source_files(source, version)})
    if entry["version"] != version:
        raise LibraryError(f"libraries of {source} are from {entry['version']} and from {version}")
    entry["libraries"].append(library)
    if text not in entry["copyright"]:
        entry["copyright"].append(text)


def add_compiled_in(packages, library):
    """Describe the package whose data a library has compiled in, which names the data by its SHA-1."""
    package, data = COMPILED_IN[SUFFIX.sub("", library.name)]
    digest = output_of("sha1sum", str(data)).split()[0]
    if digest.encode("ascii") not in library.read_bytes():
        raise LibraryError(f"{library.name} was not built with the {data.name} of the installed {package}")
    add_package(packages, package, library.name, compiled_in=True)


def collect(program, libraries, own, output):
    """Describe the Ubuntu libraries in a folder. One that a folder of @p own has the same build of is not Ubuntu's."""
    ours = {}
    for folder in own:
        for path in folder.rglob("*.so*"):
            if path.is_file():
                ours.setdefault(path.name, []).append(path)
    packages = {}
    for library in sorted(libraries.iterdir()):
        if library.is_symlink() or not library.is_file():
            raise LibraryError(f"{library} is not a file")
        if library.name in ours:
            if not any(same_code(library, path) for path in ours[library.name]):
                raise LibraryError(f"{library.name} is not the one built from pinned source")
            continue
        add_package(packages, owner(library), library.name)
        if SUFFIX.sub("", library.name) in COMPILED_IN:
            add_compiled_in(packages, library)
    if not packages:
        raise LibraryError(f"no Ubuntu library in {libraries}")
    named = sorted({name for entry in packages.values() for text in entry["copyright"]
                    for name in COMMON_NAME.findall(text)})
    # A versionless name is a link to the newest version, so its text is there under that name too.
    record = {"program": program, "release": ubuntu_release(), "packages": packages,
              "common_licenses": {name: (COMMON / name).read_text(encoding="utf-8") for name in named}}
    output.write_text(json.dumps(record, indent=1, sort_keys=True) + "\n", encoding="utf-8")
    taken = [entry["libraries"] for entry in packages.values() if not entry["compiled_in"]]
    print(f"The {program} program takes {sum(map(len, taken))} libraries from {len(taken)} packages of Ubuntu "
          f"{record['release']}.")


def digest(texts):
    return hashlib.sha256("\0".join(texts).encode("utf-8")).hexdigest()


def terms(entry, release):
    """The licence of the libraries from a package, which can differ between the releases of Ubuntu."""
    return entry["license"][release] if isinstance(entry["license"], dict) else entry["license"]


def unreviewed(records, reviewed):
    """What of the collected libraries nobody has looked at yet."""
    problems = []
    for record in records:
        for source, entry in sorted(record["packages"].items()):
            known = reviewed.get(source)
            if known is None:
                problems.append(f"{source} is not there; it brings {', '.join(entry['libraries'])}")
                continue
            names = {SUFFIX.sub("", name) for name in entry["libraries"]}
            for name in sorted(names - set(known.get(record["program"], []))):
                problems.append(f"{source} does not list {name} for the {record['program']} program")
            found = digest(entry["copyright"])
            if known["copyright_sha256"].get(record["release"]) != found:
                problems.append(f"the copyright text of {source} in Ubuntu {record['release']} is another: {found}")
    return problems


def overview(records, reviewed):
    text = ("Libraries this AppImage takes from Ubuntu\n\n"
            "Each is Ubuntu's build, with its symbols stripped and its library path set. The copyright text of its\n"
            "package is in the folder ubuntu beside this file, under the name of the source package, and the common\n"
            "licence texts it points to are in ubuntu/common-licenses. The terms given here are the main ones of the\n"
            "libraries listed; the copyright text has those of single files. Qt-SOURCE.txt says where the source code is.\n")
    for record in records:
        text += f"\n{PROGRAMS[record['program']]}, from Ubuntu {record['release']}, for the {record['program']} program:\n"
        for source, entry in sorted(record["packages"].items()):
            text += f"\n{source} {entry['version']}\n  {terms(reviewed[source], record['release'])}\n"
            text += f"  ({reviewed[source]['basis']})\n" if "basis" in reviewed[source] else ""
            inside = "compiled into " if entry["compiled_in"] else ""
            text += "".join(f"  {inside}{name}\n" for name in sorted(entry["libraries"]))
    return text


def package_text(source, records):
    """The copyright texts of a source package, each once, under the versions it is from."""
    versions = {}
    for record in records:
        if entry := record["packages"].get(source):
            for text in entry["copyright"]:
                versions.setdefault(text, []).append(f"{source} {entry['version']} (Ubuntu {record['release']})")
    return "".join(f"{', '.join(names)}\n{'=' * 78}\n\n{text.rstrip()}\n\n\n" for text, names in versions.items())


def notices(records, reviewed, doc, sources, further=()):
    if problems := unreviewed(records, reviewed):
        raise LibraryError(f"{REVIEWED.relative_to(ROOT)} does not cover these libraries:\n  " + "\n  ".join(problems))
    folder = doc / "licenses/ubuntu"
    (folder / "common-licenses").mkdir(parents=True)
    names = sorted({source for record in records for source in record["packages"]})
    for source in names:
        (folder / f"{source}.txt").write_text(package_text(source, records), encoding="utf-8")
    for record in records:
        for name, text in record["common_licenses"].items():
            (folder / "common-licenses" / f"{name}.txt").write_text(text, encoding="utf-8")
    listed = [{"name": source, "version": entry["version"], "license": terms(reviewed[source], record["release"]),
               "sources": entry["sources"]}
              for source in names for record in records if (entry := record["packages"].get(source))]
    # The same version from both containers would be one package's files twice.
    listed = [entry for at, entry in enumerate(listed) if entry not in listed[:at]]
    sources.write_text(json.dumps([*listed, *further], indent=1) + "\n", encoding="utf-8")
    return overview(records, reviewed)


def without_digest(runtime):
    """A runtime's bytes with its digest blank, the one field of it that appimagetool fills in."""
    try:
        table, = struct.unpack_from("<Q", runtime, 0x28)
        size, count, names_at = struct.unpack_from("<HHH", runtime, 0x3A)
        sections = [struct.unpack_from("<I20xQQ", runtime, table + size * i) for i in range(count)]
        names = sections[names_at][1]
        for name, start, length in sections:
            if runtime[names + name:].startswith(b".digest_md5\0"):
                return runtime[:start] + bytes(length) + runtime[start + length:]
    except (struct.error, IndexError) as error:
        raise LibraryError("the AppImage's runtime has no field for its digest: it is no whole program") from error
    raise LibraryError("the AppImage's runtime has no field for its digest")


def take_runtime(appimage, pinned, output):
    """Write the runtime of an AppImage to a file: what is before the file system. Refuse another than @p pinned."""
    size = int(output_of(str(appimage), "--appimage-offset"))
    with appimage.open("rb") as stream:
        output.write_bytes(stream.read(size))
    if without_digest(output.read_bytes()) != without_digest(pinned.read_bytes()):
        raise LibraryError(f"{appimage.name} does not start with the pinned runtime")
    print(f"{appimage.name} starts with the pinned runtime.")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    cut = commands.add_parser("prune", help="remove the libraries nothing asks for")
    cut.add_argument("--root", type=Path, required=True, help="the folder with everything that may need them")
    cut.add_argument("--libraries", type=Path, required=True, help="the folder they are in, below it")
    find = commands.add_parser("collect", help="describe the libraries of one program")
    find.add_argument("--program", choices=sorted(PROGRAMS), required=True)
    find.add_argument("--libraries", type=Path, required=True, help="the folder they were deployed to")
    find.add_argument("--own", type=Path, action="append", default=[], help="a folder of libraries not from Ubuntu")
    find.add_argument("--output", type=Path, required=True)
    write = commands.add_parser("notices", help="write the notices and the list of sources")
    write.add_argument("--collected", type=Path, action="append", required=True, help="a file that collect wrote")
    write.add_argument("--doc-dir", type=Path, required=True, help="the package's share/doc/dsd-neo")
    write.add_argument("--overview", type=Path, required=True, help="where the list of libraries goes")
    write.add_argument("--sources", type=Path, required=True, help="where the list of sources goes")
    write.add_argument("--further-sources", type=Path, help="a list of sources to add, which no container collected")
    write.add_argument("--reviewed", type=Path, default=REVIEWED)
    runtime = commands.add_parser("runtime", help="take the runtime off a finished AppImage")
    runtime.add_argument("--appimage", type=Path, required=True)
    runtime.add_argument("--pinned", type=Path, required=True, help="the runtime it was made with")
    runtime.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.command == "prune":
            print(f"Removed what nothing asks for: {', '.join(prune(args.root, args.libraries)) or 'nothing'}.")
        elif args.command == "collect":
            collect(args.program, args.libraries, args.own, args.output)
        elif args.command == "runtime":
            take_runtime(args.appimage, args.pinned, args.output)
        else:
            records = [json.loads(path.read_text(encoding="utf-8")) for path in args.collected]
            reviewed = json.loads(args.reviewed.read_text(encoding="utf-8"))["packages"]
            further = json.loads(args.further_sources.read_text(encoding="utf-8")) if args.further_sources else []
            args.overview.write_text(notices(records, reviewed, args.doc_dir, args.sources, further), encoding="utf-8")
    except LibraryError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
