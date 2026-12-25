#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check and repair the SARIF of CodeQL's run over the Android app's Kotlin.

CodeQL traces the Kotlin compiler in the Gradle project the build generates. When it cannot (the compiler runs in a
daemon, or its version is unknown to CodeQL) the build still succeeds, no Kotlin is analyzed and the run reports no
findings. So every tracked Kotlin source must be among the files the SARIF says were extracted.

The generated project holds a copy of android/package, so its paths are renamed to the sources' own: code scanning then
shows a finding in the file it is in.
"""

import argparse
import json
import pathlib
import subprocess
import sys
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parents[1]
PACKAGE = "android/package/"
EXTRACTED = "java/diagnostics/successfully-extracted-files"


def artifact_locations(node):
    """Every artifactLocation object below @p node."""
    if isinstance(node, dict):
        for key, value in node.items():
            if key == "artifactLocation":
                yield value
            else:
                yield from artifact_locations(value)
    elif isinstance(node, list):
        for value in node:
            yield from artifact_locations(value)


def extracted_files(run):
    notices = [n for i in run.get("invocations", []) for n in i.get("toolExecutionNotifications", [])]
    # A URI encodes a space and the like; the names it is compared with are Git's.
    return {urllib.parse.unquote(location["uri"]) for notice in notices if notice.get("descriptor", {}).get("id") == EXTRACTED
            for location in artifact_locations(notice.get("locations", []))}


def repair(sarif, expected):
    """Rename the paths of @p sarif in place; the @p expected sources it did not extract."""
    extracted = set()
    for run in sarif["runs"]:
        extracted |= {PACKAGE + uri for uri in extracted_files(run)}
        for location in artifact_locations(run):
            if "uri" in location:
                location["uri"] = PACKAGE + location["uri"]
        for artifact in run.get("artifacts", []):
            artifact["location"]["uri"] = PACKAGE + artifact["location"]["uri"]
    return sorted(set(expected) - extracted)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("directory", type=pathlib.Path, help="where the CodeQL action wrote its SARIF")
    args = parser.parse_args()
    files = sorted(args.directory.glob("*.sarif"))
    if len(files) != 1:
        print(f"codeql-kotlin: expected one SARIF file in {args.directory}, found {len(files)}", file=sys.stderr)
        return 1
    # Anywhere in the package: build.gradle registers a kotlin/ folder beside src/.
    listed = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z", "--", PACKAGE + "*.kt"], check=True,
                            stdout=subprocess.PIPE).stdout.decode("utf-8", "surrogateescape")
    expected = [name for name in listed.split("\0") if name]
    sarif = json.loads(files[0].read_text(encoding="utf-8"))
    missing = repair(sarif, expected)
    if missing or not expected:
        print(f"codeql-kotlin: {len(missing)} of {len(expected)} Kotlin sources were not analyzed:", file=sys.stderr)
        for name in missing[:10]:
            print(f"  {name}", file=sys.stderr)
        return 1
    files[0].write_text(json.dumps(sarif), encoding="utf-8")
    print(f"codeql-kotlin: all {len(expected)} Kotlin sources were analyzed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
