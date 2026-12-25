#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Whether a generated Gradle project holds the Android package as it is in the tree now.

A build copies android/package into the project androiddeployqt makes, and Gradle reads only that copy. A check that
runs Gradle on its own (tools/android_lint.sh) calls this first, so it never judges the sources of an earlier build.
"""
import argparse
from pathlib import Path
import re
import sys

PLACEHOLDER = re.compile(r"-- %%INSERT_\w+%% --")
# androiddeployqt drops the comment that marks where its feature list would go.
DROPPED = re.compile(r"\s*<!-- %%INSERT_\w+ -->\s*")
MANIFEST = "AndroidManifest.xml"
# build.gradle registers each of the source roots, whether or not the tree has one now.
COPIED_FOLDERS = ("src", "java", "kotlin", "aidl", "resources", "res", "sideload")
# What androiddeployqt and Qt's template add to the copied folders.
ADDED = {"res/values/libs.xml", "res/xml/qtprovider_paths.xml"}
# And what they and a build add beside the copied files. Anything else there is one the tree no longer has.
ADDED_BESIDE = {"gradle.properties", "gradlew", "gradlew.bat", "local.properties"}
BUILT = {".apk", ".aab", ".d"}


def files_below(root, folder):
    return {path.relative_to(root).as_posix() for path in (root / folder).rglob("*") if path.is_file()}


def manifest_matches(source, generated):
    """Whether @p generated is @p source with its placeholders filled in."""
    expected = [line for line in source.splitlines() if line.strip() and not DROPPED.fullmatch(line)]
    actual = [line for line in generated.splitlines() if line.strip()]
    if len(expected) != len(actual):
        return False
    for want, have in zip(expected, actual, strict=True):
        pattern = '[^"]*'.join(re.escape(part) for part in PLACEHOLDER.split(want))
        if not re.fullmatch(pattern, have):
            return False
    return True


def differences(package, project):
    """The files, by name, that make @p project another version of @p package."""
    names = {path.name for path in package.iterdir() if path.is_file()} - {MANIFEST}
    leftovers = {path.name for path in project.iterdir() if path.is_file() and path.suffix not in BUILT}
    leftovers -= names | ADDED_BESIDE | {MANIFEST}
    for folder in COPIED_FOLDERS:
        wanted = files_below(package, folder)
        names |= wanted
        leftovers |= files_below(project, folder) - wanted - ADDED
    changed = {name for name in names
               if not (project / name).is_file() or (project / name).read_bytes() != (package / name).read_bytes()}
    generated = project / MANIFEST
    if not generated.is_file() or not manifest_matches(
        (package / MANIFEST).read_text(encoding="utf-8"), generated.read_text(encoding="utf-8")
    ):
        changed.add(MANIFEST)
    return sorted(changed), sorted(leftovers)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path, help="android/package in the tree")
    parser.add_argument("project", type=Path, help="the generated Gradle project")
    args = parser.parse_args()
    changed, leftovers = differences(args.package, args.project)
    for name in changed:
        print(f"{name}: not the tree's version", file=sys.stderr)
    for name in leftovers:
        print(f"{name}: no longer in the tree", file=sys.stderr)
    return 1 if changed or leftovers else 0


if __name__ == "__main__":
    raise SystemExit(main())
