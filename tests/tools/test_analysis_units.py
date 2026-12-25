#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/analysis/units.py: every translation unit has a configuration, and a database that lacks one fails.

The analyzers skipped a file their database did not hold and passed, so the Qt frontend and most of android/ were never
read. These cases run the script over a throwaway checkout with its own rules' file names, and its rules over this one.
"""

import contextlib
import io
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "analysis"))
sys.dont_write_bytecode = True

import units


class UnitsTest(unittest.TestCase):
    def setUp(self):
        self._dir = tempfile.TemporaryDirectory()
        self.addCleanup(self._dir.cleanup)
        self.root = pathlib.Path(self._dir.name).resolve()
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        for name in ("src/core/a.c", "src/ui/qt/b.cpp", "android/main.cpp", "android/session.cpp", "tests/fuzz/fuzz_x.c",
                     "src/platform/audio_null.c", "src/platform/timing_win32.c", "android/third_party/lib/v.c",
                     "src/core/a.h"):
            self.write(name, "int x;\n")
        self.write("src/runtime/shared.c", "#ifdef __ANDROID__\nint droid;\n#endif\n")
        self.write("tests/runtime/test_shared.c", "#if defined(__ANDROID__)\nint droid;\n#endif\n")

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def database(self, build_dir, names):
        entries = [{"directory": str(self.root), "command": f"cc -c {n}", "file": n} for n in names]
        self.write(f"{build_dir}/compile_commands.json", json.dumps(entries))

    def run_units(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = units.main(["--root", str(self.root), *args])
        return status, out.getvalue().split("\n")[:-1], err.getvalue()

    def select(self, tool, config, *files):
        return self.run_units("select", "--tool", tool, "--config", config, "--", *files)[1]

    def test_files_go_to_their_configuration(self):
        self.assertEqual(self.select("clang-tidy", "host"),
                         ["android/session.cpp", "src/core/a.c", "src/runtime/shared.c", "src/ui/qt/b.cpp",
                          "tests/runtime/test_shared.c"])
        self.assertEqual(self.select("clang-tidy", "ndk"), ["android/main.cpp", "src/runtime/shared.c"])
        self.assertEqual(self.select("clang-tidy", "fuzz"), ["tests/fuzz/fuzz_x.c"])
        self.assertEqual(self.select("clang-tidy", "headless"), ["src/platform/audio_null.c"])

    def test_a_tool_takes_only_what_it_can_read(self):
        self.assertEqual(self.select("iwyu", "ndk"), [])
        self.assertEqual(self.select("gcc-fanalyzer", "fuzz"), [])
        self.assertEqual(self.select("gcc-fanalyzer", "host"),
                         ["src/core/a.c", "src/runtime/shared.c", "tests/runtime/test_shared.c"])

    def test_changed_files_select_their_configurations(self):
        changed = ["android/main.cpp", "src/core/a.h", "src/core/gone.c", "android/third_party/lib/v.c",
                   "src/platform/timing_win32.c"]
        self.assertEqual(self.run_units("configs", "--tool", "clang-tidy", "--", *changed)[1], ["ndk"])
        self.assertEqual(self.run_units("configs", "--tool", "iwyu", "--", *changed)[1], [])
        self.assertEqual(self.run_units("configs", "--tool", "clang-tidy")[1], ["host", "headless", "fuzz", "ndk"])

    def test_a_database_that_lacks_a_file_fails(self):
        held = ["android/session.cpp", "src/core/a.c", "src/runtime/shared.c", "tests/runtime/test_shared.c"]
        self.database("build/analysis", held)
        status, _out, err = self.run_units("verify", "--config", "host")
        self.assertEqual(status, 1)
        self.assertIn("  src/ui/qt/b.cpp\n", err)
        self.database("build/analysis", [*held, "src/ui/qt/b.cpp"])
        self.assertEqual(self.run_units("verify", "--config", "host")[0], 0)

    def test_an_untracked_new_file_counts(self):
        self.database("build/analysis", self.select("clang-tidy", "host"))
        self.write("src/core/new.c", "int y;\n")
        self.assertIn("  src/core/new.c\n", self.run_units("verify", "--config", "host")[2])

    def test_a_missing_or_empty_database_fails(self):
        with self.assertRaises(SystemExit) as raised:
            self.run_units("verify", "--config", "host")
        self.assertNotIn(raised.exception.code, (0, None))
        self.database("build/analysis", [])
        self.assertEqual(self.run_units("verify", "--config", "host")[0], 1)

    def test_without_qt_the_rest_is_selected_and_the_gap_named(self):
        self.database("build/analysis-noqt", ["src/core/a.c"])
        _status, out, err = self.run_units("select", "--tool", "clang-tidy", "--config", "host", "--compiled-by",
                                           "build/analysis-noqt", "--", "src/core/a.c", "src/ui/qt/b.cpp")
        self.assertEqual(out, ["src/core/a.c"])
        self.assertIn("clang-tidy: NOTE: 1 file(s) were not analyzed, this machine has no Qt 6: src/ui/qt/b.cpp", err)

    def test_what_this_machine_leaves_out_is_named_and_fails_in_ci(self):
        # A CMake file names the source, so a target has it where the library is installed; an orphan is in none.
        name, orphan = "tests/io/test_io_radio.cpp", "src/core/orphan.c"
        held = self.select("clang-tidy", "host")
        self.write(name, "int z;\n")
        self.write("tests/CMakeLists.txt", "if(HAVE_RADIO)\n  add_executable(t io/test_io_radio.cpp)\nendif()\n")
        self.database("build/analysis", held)
        status, _out, err = self.run_units("verify", "--config", "host")
        self.assertEqual(status, 0)
        self.assertRegex(err, rf"analysis-units: NOTE: 1 file\(s\) were not analyzed, .*: {name}")
        self.assertEqual(self.run_units("verify", "--config", "host", "--require-all")[0], 1)
        chosen = self.run_units("select", "--tool", "clang-tidy", "--config", "host", "--build-dir", "build/analysis",
                                "--", name, "src/core/a.c")[1]
        self.assertEqual(chosen, ["src/core/a.c"])
        self.write(orphan, "int o;\n")
        self.write("src/CMakeLists.txt", "add_library(core core/not_orphan.c)\n")
        status, _out, err = self.run_units("verify", "--config", "host")
        self.assertEqual(status, 1)
        self.assertIn(f"  {orphan}\n", err)
        # Selected all the same, so the wrapper's --strict refuses it too.
        self.assertIn(orphan, self.run_units("select", "--tool", "clang-tidy", "--config", "host", "--build-dir",
                                             "build/analysis", "--", orphan)[1])

    def test_a_requested_path_may_be_absolute_or_have_parents(self):
        for path in (str(self.root / "android/main.cpp"), "src/../android/main.cpp", "./android/main.cpp"):
            with self.subTest(path=path):
                self.assertEqual(self.run_units("configs", "--tool", "clang-tidy", "--", path)[1], ["ndk"])
        self.assertEqual(self.run_units("configs", "--tool", "clang-tidy", "--", "/etc/hosts")[1], [])

    def test_stale_rules_fail_and_this_checkout_has_none(self):
        self.assertEqual(self.run_units("inventory")[0], 1)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(units.main(["--root", str(ROOT), "inventory"]), 0)


if __name__ == "__main__":
    unittest.main()
