#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
"""The Android app's resolved Maven packages reach OSV-Scanner, and a scan of nothing fails.

The Gradle project has no lockfile a scanner reads, so tools/osv_scan.sh saw none of
its packages, and it took a scanner that found no package at all for a clean result.
"""

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LOCK = ROOT / "legal/android-runtime-lock.json"
GRADLE = ROOT / "android/package/build.gradle"

FAKE_SCANNER = """#!/usr/bin/env bash
while [[ $# -gt 0 ]]; do
  if [[ "$1" == --lockfile ]]; then
    cat "${2#osv-scanner:}" >> "$FAKE_OSV_INPUT"
  fi
  if [[ "$1" == --allow-no-lockfiles ]]; then
    exit 0
  fi
  shift
done
exit "$FAKE_OSV_STATUS"
"""


def load():
    spec = importlib.util.spec_from_file_location("android_osv_packages", ROOT / "tools/android_osv_packages.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class PackageTests(unittest.TestCase):
    def setUp(self):
        self.tool = load()
        self.lock = json.loads(LOCK.read_text(encoding="utf-8"))
        self.gradle = GRADLE.read_text(encoding="utf-8")

    def edited(self, old, new):
        self.assertIn(old, self.gradle)
        return self.gradle.replace(old, new)

    def test_every_locked_library_and_the_plugin(self):
        found = self.tool.packages(self.lock, self.gradle)
        locked = [
            tuple(coordinate.rsplit(":", 1))
            for record in self.lock["records"].values()
            for coordinate in record.get("release_runtime_classpath", [])
        ]
        self.assertGreater(len(locked), 20)
        self.assertLessEqual(set(locked), set(found))
        plugins, _ = self.tool.declared_packages(self.gradle)
        self.assertEqual(list(plugins), ["com.android.tools.build:gradle"])
        self.assertEqual(set(found) - set(locked), set(plugins.items()))

    def test_a_bump_without_the_lock_is_refused(self):
        with self.assertRaisesRegex(ValueError, "update android-runtime-lock.json"):
            self.tool.packages(self.lock, self.edited("androidx.core:core:", "androidx.core:core:9"))

    def test_a_new_library_without_the_lock_is_refused(self):
        added = self.edited(
            "dependencies {\n    implementation", "dependencies {\n    api('org.example:new:1.0')\n    implementation"
        )
        with self.assertRaisesRegex(ValueError, "no version of it"):
            self.tool.packages(self.lock, added)

    def test_a_group_of_one_word_is_read(self):
        plugin = next(iter(self.tool.declared_packages(self.gradle)[0].items()))
        line = f"classpath '{plugin[0]}:{plugin[1]}'"
        found = self.tool.packages(self.lock, self.edited(line, f"{line}\n        classpath 'commons-io:commons-io:2.18.0'"))
        self.assertIn(("commons-io:commons-io", "2.18.0"), found)

    def test_an_inexact_or_unread_declaration_is_refused(self):
        for declaration in (
            "implementation 'org.example:new:1.+'",
            'implementation "org.example:new:$version"',
            "implementation 'org.example:new'",
            "implementation platform('x'), 'org.example:new:1.0'",
        ):
            with self.subTest(declaration), self.assertRaises(ValueError):
                self.tool.packages(self.lock, self.gradle + f"\ndependencies {{\n    {declaration}\n}}\n")

    def test_comments_are_not_declarations(self):
        commented = self.gradle + "\n// implementation 'org.example:new:1.0'\n/* api 'org.example:other:1.0' */\n"
        self.assertEqual(self.tool.packages(self.lock, commented), self.tool.packages(self.lock, self.gradle))

    def test_an_empty_lock_is_refused(self):
        with self.assertRaisesRegex(ValueError, "no release runtime classpath"):
            self.tool.packages({"records": {}}, self.gradle)


@unittest.skipIf(sys.platform == "win32" or not shutil.which("git"), "a bash script run in a git repository")
class ScanTests(unittest.TestCase):
    def scan(self, status):
        """Runs tools/osv_scan.sh in a throwaway repository; its exit status and the package names it scanned."""
        with tempfile.TemporaryDirectory() as directory:
            repo = Path(directory) / "repo"
            for name in (
                "tools/osv_scan.sh",
                "tools/android_osv_packages.py",
                "tools/pffft_metadata.py",
                "tools/tetra_crypto_metadata.py",
                "tools/ci-dependency-pins.env",
                "legal/android-runtime-lock.json",
                "android/package/build.gradle",
            ):
                if (ROOT / name).is_file():
                    (repo / name).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy(ROOT / name, repo / name)
            subprocess.run(["git", "init", "-q", str(repo)], check=True)
            scanner = Path(directory) / "bin/osv-scanner"
            scanner.parent.mkdir()
            scanner.write_text(FAKE_SCANNER, encoding="utf-8")
            scanner.chmod(0o755)
            scanned = Path(directory) / "input"
            scanned.touch()
            environment = {
                **os.environ,
                "PATH": f"{scanner.parent}{os.pathsep}{os.environ['PATH']}",
                "FAKE_OSV_INPUT": str(scanned),
                "FAKE_OSV_STATUS": str(status),
            }
            result = subprocess.run(
                [os.environ.get("DSD_TEST_BASH", "bash"), "tools/osv_scan.sh"],
                cwd=repo,
                env=environment,
                capture_output=True,
                text=True,
                check=False,
            )
            return result, scanned.read_text(encoding="utf-8")

    def test_the_android_packages_reach_the_scanner(self):
        result, scanned = self.scan(0)
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in ("androidx.core:core", "org.jetbrains.kotlin:kotlin-stdlib", "com.android.tools.build:gradle"):
            self.assertIn(f'"{name}"', scanned)
        self.assertIn('"ecosystem": "Maven"', scanned)

    def test_a_vulnerable_package_fails(self):
        self.assertEqual(self.scan(1)[0].returncode, 1)

    def test_a_scan_of_no_packages_fails(self):
        result, _ = self.scan(128)
        self.assertEqual(result.returncode, 128)
        self.assertIn("nothing was scanned", result.stderr)


if __name__ == "__main__":
    unittest.main()
