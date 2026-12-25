#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
"""Write the Android app's Maven packages as OSV-Scanner input.

The Gradle project has no lockfile a scanner reads, and what build.gradle asks for
is not what Gradle resolves: one AndroidX library brings some twenty more. The
resolved release runtime classpath is recorded in legal/android-runtime-lock.json,
and android-ci fails a build that resolves anything else
(tools/check_android_runtime_lock.py), so that list is the input here.

From android/package/build.gradle come the build script's own plugins (the Android
Gradle Plugin), which are in no APK and so not in the lock; what they bring in is
not scanned. A library build.gradle asks for must be in the lock at that version,
so a bump cannot be scanned under the old list.
"""

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "legal" / "android-runtime-lock.json"
GRADLE = ROOT / "android" / "package" / "build.gradle"

COMMENT = re.compile(r"/\*.*?\*/|(?<!:)//[^\n]*", re.DOTALL)
# A quoted Maven coordinate, with the configuration it is declared in when it is a plain declaration.
COORDINATE = re.compile(
    r"""(?:(?P<configuration>\b\w+)[ \t]*\(?[ \t]*)?(?P<quote>['"])"""
    r"""(?P<name>[A-Za-z][\w-]*(?:\.[\w-]+)+:[\w.-]+)(?::(?P<version>[^'"]*))?(?P=quote)"""
)
VERSION = re.compile(r"\d[\w.-]*")


def split_coordinate(text, source):
    """The (group:name, version) of an exact Maven coordinate."""
    name, _, version = text.rpartition(":")
    if name.count(":") != 1 or not VERSION.fullmatch(version):
        raise ValueError(f"{source}: '{text}' is no group:name:version with an exact version")
    return name, version


def locked_packages(lock):
    """group:name to version of the release runtime classpath the lock records."""
    packages = {}
    for record in lock["records"].values():
        for coordinate in record.get("release_runtime_classpath", []):
            name, version = split_coordinate(coordinate, "the lock")
            packages[name] = version
    if not packages:
        raise ValueError("The lock records no release runtime classpath")
    return packages


def declared_packages(text):
    """The plugins and the libraries build.gradle names, each group:name to version."""
    plugins, libraries = {}, {}
    for match in COORDINATE.finditer(COMMENT.sub("", text)):
        configuration = match["configuration"]
        name, version = split_coordinate(f"{match['name']}:{match['version'] or ''}", "build.gradle")
        if configuration is None:
            raise ValueError(f"build.gradle: '{name}' is declared in a way this check does not read")
        (plugins if configuration == "classpath" else libraries)[name] = version
    if not plugins:
        raise ValueError("build.gradle names no Gradle plugin")
    return plugins, libraries


def packages(lock, gradle):
    """Every package to scan, group:name to version."""
    resolved = locked_packages(lock)
    plugins, libraries = declared_packages(gradle)
    for name, version in libraries.items():
        if resolved.get(name) != version:
            raise ValueError(
                f"build.gradle asks for {name}:{version}, and the lock has "
                f"{resolved.get(name, 'no version of it')}: review the resolved libraries and update {LOCK.name}"
            )
    return sorted({*resolved.items(), *plugins.items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--osv", type=Path, required=True, help="write the OSV-Scanner custom lockfile here")
    parser.add_argument("--lock", type=Path, default=LOCK)
    parser.add_argument("--gradle", type=Path, default=GRADLE)
    args = parser.parse_args()
    try:
        found = packages(
            json.loads(args.lock.read_text(encoding="utf-8")),
            args.gradle.read_text(encoding="utf-8"),
        )
    except ValueError as error:
        print(f"android-osv-packages: {error}", file=sys.stderr)
        return 1
    records = [{"package": {"name": name, "version": version, "ecosystem": "Maven"}} for name, version in found]
    args.osv.write_text(json.dumps({"results": [{"packages": records}]}, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
