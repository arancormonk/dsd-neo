#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write the directions to the source code of the Qt a package carries, and of what comes with it.

Every package with the Qt frontend carries The Qt Company's prebuilt Qt, used under the LGPL 3. Its
source is offered by directions to Qt's official source archives for the exact Qt version the build
used (GPL 3 section 6(d), as LGPL 3 section 4(d)(0) asks), not by a copy on dsd-neo's servers.

  directions  read the Qt version from the kit the build used (mkspecs/qconfig.pri), check it is
              the version given, and write the directions: the qtbase, qtdeclarative and qtsvg
              archives of that version on download.qt.io, the source form of the Public Suffix
              List that Qt Network compiles in, as the kit's qtbase SBOM records it, the ICU a
              Linux kit brings, and the sources a file lists for the package's other libraries.
  notes       put the directions into a release's notes, replacing an earlier copy.
  links       ask each address the directions name whether it is there. Where a file has a second
              address, that one may answer for a server that does not.
"""

import argparse
import json
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

# The Qt repositories whose libraries, plugins and QML modules the packages ship.
QT_MODULES = ("qtbase", "qtdeclarative", "qtsvg")
VERSION = re.compile(r"(\d+)\.(\d+)\.(\d+)")
PSL_PACKAGE = "Network_Attribution_psl-data"
PSL_PURL = re.compile(r"pkg:generic/psl-data@([0-9a-f]{40})(?:\?|$)")
# How the kit's qtbase SBOM names the system Qt was built for, in its documentNamespace.
TARGETS = {"android": "android", "linux": "linux", "macos": "macos", "windows": "windows-msvc"}
ICU_LIBRARY = re.compile(r"libicuuc\.so\.(\d+)\.(\d+)")
# What each kind of package holds of Qt, and where in it the licence texts are.
PACKAGES = {
    "android": ("This APK contains Qt {version} for Android (android_arm64_v8a): The Qt Company's prebuilt\n"
                "libraries, plugins and QML modules, unmodified, and Qt's Java code, which the build compiles\n"
                "into the app's classes.dex.", "APK", "assets/doc/dsd-neo/licenses"),
    "linux": ("This AppImage contains Qt {version} for Linux: The Qt Company's prebuilt libraries, plugins and QML\n"
              "modules.", "AppImage", "usr/share/doc/dsd-neo/licenses"),
    "macos": ("This disk image contains Qt {version} for macOS: The Qt Company's prebuilt frameworks, plugins and\n"
              "QML modules.", "disk image", "share/doc/dsd-neo/licenses"),
    "windows": ("This archive contains Qt {version} for Windows (MSVC 2022, x64): The Qt Company's prebuilt\n"
                "libraries, plugins and QML modules.", "archive", "share/doc/dsd-neo/licenses"),
}
BEGIN = "<!-- qt-source-directions:begin -->"
END = "<!-- qt-source-directions:end -->"
# Between the addresses of one file that more than one server has.
OR = " or\n  "
# curl's exit codes for a server that does not answer: no connection, a timeout, a broken TLS start, an empty reply and a
# connection that breaks. A name that does not resolve is not among them: it can be a wrong address.
CURL_NO_ANSWER = (7, 28, 35, 52, 56)
CURL_HTTP_ERROR = 22
BUSY = re.compile(r"408|429|5\d\d")


class DirectionsError(Exception):
    pass


def kit_version(kit):
    """The Qt version the kit reports in mkspecs/qconfig.pri."""
    path = kit / "mkspecs/qconfig.pri"
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        raise DirectionsError(f"cannot read {path}: {error}") from error
    found = re.findall(r"(?m)^QT_VERSION\s*=\s*(\S+)\s*$", text)
    if len(found) != 1:
        raise DirectionsError(f"{path} does not name one QT_VERSION")
    return found[0]


def qtbase_sbom(kit, version):
    path = kit / "sbom" / f"qtbase-{version}.spdx.json"
    try:
        return path, json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise DirectionsError(f"cannot read {path}: {error}") from error


def check_target(kit, version, system):
    """Refuse a kit of another system than the package's."""
    path, document = qtbase_sbom(kit, version)
    if f"-target-{TARGETS[system]}-" not in str(document.get("documentNamespace", "")):
        raise DirectionsError(f"{path} is not of a Qt for {system}: {document.get('documentNamespace')}")


def public_suffix_list(kit, version):
    """The Public Suffix List version and upstream commit the kit's qtbase SBOM records."""
    path, document = qtbase_sbom(kit, version)
    packages = [p for p in document.get("packages", []) if p.get("name") == PSL_PACKAGE]
    if len(packages) != 1:
        raise DirectionsError(f"{path} does not record the Public Suffix List ({PSL_PACKAGE}) once")
    package = packages[0]
    commits = {match[1] for ref in package.get("externalRefs", [])
               if (match := PSL_PURL.match(str(ref.get("referenceLocator", ""))))}
    psl_version = package.get("versionInfo", "")
    if len(commits) != 1 or not re.fullmatch(r"[\w.:-]+", psl_version):
        raise DirectionsError(f"{path} gives no single version and commit for the Public Suffix List")
    return psl_version, commits.pop()


def icu(kit):
    """The version of the ICU the kit brings, as (major, minor), or None: only the Linux kits have one."""
    found = {match.groups() for path in kit.glob("lib/libicuuc.so.*") if (match := ICU_LIBRARY.fullmatch(path.name))}
    if len(found) > 1:
        raise DirectionsError(f"the Qt kit {kit} has more than one ICU")
    return found.pop() if found else None


def places(source):
    """Where one file of a library's source is: an address, or a list of them for a file more than one server has."""
    return source if isinstance(source, list) else [source]


def other_sources(path):
    """The entries of a file that lists a package's other libraries: a JSON list of {name, version, license, sources}."""
    try:
        entries = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise DirectionsError(f"cannot read {path}: {error}") from error
    if not isinstance(entries, list) or not entries:
        raise DirectionsError(f"{path} is not a list of libraries")
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) != {"name", "version", "license", "sources"}:
            raise DirectionsError(f"{path}: each library has a name, version, license and sources, not {entry!r}")
        texts = [entry["name"], entry["version"], entry["license"]]
        if not all(isinstance(text, str) and text.strip() and "\n" not in text for text in texts):
            raise DirectionsError(f"{path}: an empty or broken text in {entry!r}")
        sources = entry["sources"]
        if not isinstance(sources, list) or not sources or not all(
                places(source) and all(isinstance(url, str) and re.fullmatch(r"https://\S+", url) for url in places(source))
                for source in sources):
            raise DirectionsError(f"{path}: the sources of {entry['name']} are not https addresses")
    return entries


def directions(version, kit, system, package, dsd_source, others=()):
    match = VERSION.fullmatch(version)
    if not match:
        raise DirectionsError(f"not a Qt release version: {version!r}")
    reported = kit_version(kit)
    if reported != version:
        raise DirectionsError(f"the Qt kit {kit} is Qt {reported}, not Qt {version}")
    for module in QT_MODULES:
        if not (kit / "sbom" / f"{module}-{version}.spdx.json").is_file():
            raise DirectionsError(f"the Qt kit {kit} has no {module} {version} SBOM")
    check_target(kit, version, system)
    psl_version, psl_commit = public_suffix_list(kit, version)
    icu_version = icu(kit)
    if (icu_version is not None) != (system == "linux"):
        raise DirectionsError(f"the Qt kit {kit} {'has' if icu_version else 'lacks'} an ICU, so it is not for {system}")
    contents, kind, licenses = PACKAGES[system]
    base = f"https://download.qt.io/archive/qt/{match[1]}.{match[2]}/{version}/submodules"
    archives = "\n".join(f"- {module}: {base}/{module}-everywhere-src-{version}.tar.xz" for module in QT_MODULES)
    servers = "The Qt Company's and the Public Suffix List's servers"
    text = f"""## Qt source code for {package}

{contents.format(version=version)} dsd-neo applies no patches to Qt's source. dsd-neo uses Qt under the
GNU Lesser General Public License version 3; the {kind} carries its text and Qt's notices
({licenses}/LGPL-3.0-only.txt and Qt-NOTICES.txt).

The source code of the Qt {version} modules in this {kind} is in Qt's official source archives:

{archives}

Each archive's SHA-256 checksum is in the file of the same name with .sha256 added, in the same
folder.

Qt Network in this {kind} contains the Public Suffix List (Mozilla Public License 2.0), version
{psl_version}, in a compiled form. Its source form is public_suffix_list.dat at commit
{psl_commit} of https://github.com/publicsuffix/list:
https://github.com/publicsuffix/list/blob/{psl_commit}/public_suffix_list.dat
"""
    if icu_version is not None:
        major, minor = icu_version
        release = f"https://github.com/unicode-org/icu/releases/download/release-{major}-{minor}"
        servers = "their projects' servers"
        text += f"""
The ICU libraries in this {kind} are the ones The Qt Company builds its Qt with, ICU {major}.{minor} (Unicode
License). Their source code, and its SHA-512 checksum:

- {release}/icu4c-{major}_{minor}-src.tgz
- {release}/SHASUM512.txt
"""
    if others:
        servers = "their projects' servers"
        text += f"\nThe source code of other libraries in this {kind}:\n\n"
        for entry in others:
            text += f"- {entry['name']} {entry['version']} ({entry['license']}):\n"
            text += "".join(f"  {OR.join(places(source))}\n" for source in entry["sources"])
    return text + f"""
These files are on {servers}, not dsd-neo's.
dsd-neo's own source code and the build scripts that combine it with Qt are at
{dsd_source}
"""


def addresses(text):
    """Every file the directions name, as the addresses it is at, and the checksum file beside each of Qt's archives."""
    found = []
    for match in re.finditer(rf"https?://\S+(?:{re.escape(OR)}https?://\S+)*", text):
        urls = tuple(url.rstrip(":.,;)") for url in match[0].split(OR))
        found.append(urls)
        if urls[0].endswith(".tar.xz") and "/archive/qt/" in urls[0]:
            found.append((urls[0] + ".sha256",))
    return list(dict.fromkeys(found))


def dead_link(url, delay):
    """Why the file is not to be had at @p url, or None, and whether that is only because its server does not answer. One
    that is busy or out of reach is asked again."""
    # The first byte is enough, and some servers refuse HEAD.
    result = subprocess.run(
        ["curl", "--silent", "--show-error", "--fail", "--location", "--proto", "=http,https", "--range", "0-0",
         "--max-time", "60", "--retry", "4", "--retry-connrefused", "--retry-delay", str(delay), "--output", os.devnull,
         "--write-out", "%{http_code}", url], capture_output=True, text=True, check=False)
    status = result.stdout.strip()
    if not result.returncode:
        return (None if status in ("200", "206") else f"no file, but status {status or 'none'}"), False
    silent = BUSY.fullmatch(status) is not None if result.returncode == CURL_HTTP_ERROR else result.returncode in CURL_NO_ANSWER
    return (result.stderr.strip().splitlines() or ["no answer"])[-1], silent


def dead_file(urls, delay):
    """What is wrong with a file's addresses, one line each. One server that has the file stands in for one that does not
    answer, and for no other fault: the directions would send people to an address that is wrong."""
    answers = [(url, *dead_link(url, delay)) for url in urls]
    found = any(problem is None for _, problem, _ in answers)
    return [f"{url}: {problem}" for url, problem, silent in answers if problem and not (silent and found)]


def check_links(text, delay):
    files = addresses(text)
    if not files:
        raise DirectionsError("the directions name no address")
    # Side by side: an AppImage's text names hundreds.
    with ThreadPoolExecutor(max_workers=8) as pool:
        dead = [line for lines in pool.map(lambda urls: dead_file(urls, delay), files) for line in lines]
    if dead:
        raise DirectionsError("these sources are not where the directions say:\n" + "\n".join(dead))
    return len(files)


def merge_notes(body, section):
    """The release notes with one copy of the directions, replacing an earlier one."""
    body = body.replace("\r\n", "\n")
    start, end = body.find(BEGIN), body.find(END)
    if start >= 0 and end > start:
        body = body[:start] + body[end + len(END):]
    elif start >= 0 or end >= 0:
        raise DirectionsError("the release notes hold an unmatched Qt source directions marker")
    body = body.rstrip("\n")
    block = f"{BEGIN}\n{section.strip()}\n{END}\n"
    return f"{body}\n\n{block}" if body else block


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    write = commands.add_parser("directions", help="write the directions for one package")
    write.add_argument("--qt-version", required=True, help="the Qt version the build installed")
    write.add_argument("--qt-kit", type=Path, required=True, help="the Qt kit the build used")
    write.add_argument("--system", choices=sorted(PACKAGES), required=True, help="the system the package is for")
    write.add_argument("--package", required=True, help="the package's file name")
    write.add_argument("--dsd-source", required=True, help="where dsd-neo's source for this package is")
    write.add_argument("--other-sources", type=Path, help="a JSON list of the package's other libraries")
    write.add_argument("--output", type=Path, required=True)
    notes = commands.add_parser("notes", help="put the directions into release notes")
    notes.add_argument("--body", type=Path, required=True, help="the release notes as they are")
    notes.add_argument("--directions", type=Path, required=True, help="the file the directions command wrote")
    notes.add_argument("--output", type=Path, required=True)
    links = commands.add_parser("links", help="check that each file the directions name is there")
    links.add_argument("--directions", type=Path, required=True, help="the file the directions command wrote")
    links.add_argument("--retry-delay", type=int, default=10, help="seconds before a server is asked again")
    args = parser.parse_args()
    try:
        if args.command == "links":
            count = check_links(args.directions.read_text(encoding="utf-8"), args.retry_delay)
            print(f"All {count} files {args.directions} names are there.")
            return 0
        if args.command == "directions":
            others = other_sources(args.other_sources) if args.other_sources else ()
            text = directions(args.qt_version, args.qt_kit, args.system, args.package, args.dsd_source, others)
        else:
            text = merge_notes(args.body.read_text(encoding="utf-8"), args.directions.read_text(encoding="utf-8"))
    except DirectionsError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    args.output.write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
