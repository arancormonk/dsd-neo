#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/codeql_kotlin_sarif.py: a run that extracted no Kotlin fails, and a finding names the source it is in."""

import copy
import json
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "tools"))
sys.dont_write_bytecode = True

import codeql_kotlin_sarif


def place(uri):
    return {"physicalLocation": {"artifactLocation": {"uri": uri, "uriBaseId": "%SRCROOT%", "index": 0}}}


SARIF = {"runs": [{
    "invocations": [{"toolExecutionNotifications": [
        {"descriptor": {"id": codeql_kotlin_sarif.EXTRACTED}, "locations": [place("src/app/A.kt")]},
        {"descriptor": {"id": "java/baseline/expected-extracted-files"}, "locations": [place("src/app/B.kt")]},
    ]}],
    "artifacts": [{"location": {"uri": "src/app/A.kt", "index": 0}}],
    "results": [{"ruleId": "java/x", "locations": [place("src/app/A.kt")], "codeFlows": [
        {"threadFlows": [{"locations": [{"location": place("src/app/A.kt")}]}]}]}],
}]}


class KotlinSarifTest(unittest.TestCase):
    def test_paths_become_the_sources_own(self):
        sarif = copy.deepcopy(SARIF)
        self.assertEqual(codeql_kotlin_sarif.repair(sarif, ["android/package/src/app/A.kt"]), [])
        run = sarif["runs"][0]
        uris = [location["uri"] for location in codeql_kotlin_sarif.artifact_locations(run["results"])]
        self.assertEqual(uris, ["android/package/src/app/A.kt"] * 2)
        self.assertEqual(run["artifacts"][0]["location"]["uri"], "android/package/src/app/A.kt")

    def test_a_source_that_was_only_expected_is_missing(self):
        wanted = ["android/package/src/app/A.kt", "android/package/src/app/B.kt"]
        self.assertEqual(codeql_kotlin_sarif.repair(copy.deepcopy(SARIF), wanted), [wanted[1]])

    def test_an_encoded_uri_is_the_file_it_names(self):
        sarif = json.loads(json.dumps(SARIF).replace("src/app/A.kt", "src/app/Radio%20Status.kt"))
        self.assertEqual(codeql_kotlin_sarif.repair(sarif, ["android/package/src/app/Radio Status.kt"]), [])
        self.assertEqual(sarif["runs"][0]["artifacts"][0]["location"]["uri"], "android/package/src/app/Radio%20Status.kt")

    def test_an_empty_run_misses_everything(self):
        self.assertEqual(codeql_kotlin_sarif.repair({"runs": [{"results": []}]}, ["android/package/src/app/A.kt"]),
                         ["android/package/src/app/A.kt"])


if __name__ == "__main__":
    unittest.main()
