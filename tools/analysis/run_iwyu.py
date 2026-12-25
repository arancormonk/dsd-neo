#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs include-what-you-use over a compilation database's translation units, for tools/iwyu.sh."""

import concurrent.futures
import re
import subprocess
import sys

import compile_db

db = compile_db.CompileDb(sys.argv[1], sys.argv[2])
root = db.root
strict = bool(int(sys.argv[3]))
all_commands = bool(int(sys.argv[4]))
jobs = max(1, int(sys.argv[5]))

print(db.describe())
selection = db.select(sys.argv[6:])
compile_db.report_missing("iwyu", selection.missing, strict)
if not selection.files:
    print("No translation units selected for IWYU analysis.")
    raise SystemExit(0)
selected_entries = db.commands(selection.files, all_commands)


def compiles_against_qt(entry):
    """Whether this translation unit's command line pulls in Qt headers."""
    return any("/QtCore" in t or "/qt6" in t or "/qt5" in t for t in compile_db.tokens_for_entry(entry, compile_db.GCC_ONLY_ARGS))


# IWYU reports the header a symbol is physically declared in, and Qt declares
# nearly everything in lowercase implementation headers. tools/iwyu-qt6.imp maps
# those back to the class headers Qt documents; without it every Qt unit is asked
# to include private headers instead of Qt's API.
qt_mapping = root / "tools" / "iwyu-qt6.imp"
qt_units = sum(1 for _rel, entry in selected_entries if compiles_against_qt(entry))
if qt_units and not qt_mapping.is_file():
    print(f"iwyu: NOTE: {qt_units} Qt translation unit(s) analyzed without "
          f"{qt_mapping.name}; expect private-header suggestions.")

# Shared C headers are compiled as C and as C++, and IWYU 0.27 in C++ mode asks
# for <cstdint> where C needs <stdint.h>. --use_c_headers plus this mapping give
# both one answer; tools/iwyu-c-headers.imp states the rule. The option exists
# only in IWYU 0.27 and later (released 0.24 to 0.26 reject it as an unknown
# argument, which would fail every unit), and those older releases already keep
# C headers on their C names. So the option and the mapping, which only
# compensates for the option, are passed together and only when the installed
# IWYU lists the option in its --help. Unlike the Qt mapping the file is not
# optional once the option is passed: the flag without it gives C++ sources
# different advice than the rule, so a missing file stops the run rather than
# changing it.
c_headers_mapping = root / "tools" / "iwyu-c-headers.imp"


def iwyu_supports_c_headers():
    try:
        proc = subprocess.run(
            ["include-what-you-use", "--help"],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            check=False,
        )
    except OSError:
        return False
    return "--use_c_headers" in proc.stdout


use_c_headers = iwyu_supports_c_headers()
if use_c_headers and not c_headers_mapping.is_file():
    raise SystemExit(f"iwyu: {c_headers_mapping} not found; it is required for every translation unit.")

if not selected_entries:
    print("No translation units left for IWYU analysis.")
    raise SystemExit(0)

print(
    f"Running IWYU on {len(selected_entries)} compile command(s) "
    f"(strict={'yes' if strict else 'no'}, jobs={jobs})..."
)

suggest_add_remove = re.compile(r"should (add|remove) these lines:", re.IGNORECASE)
# A clang error as the compiler inside IWYU prints one: "file:line:col: error:"
# or "fatal error:" after a location (which need not be a path, as in
# "<command line>:1:12:"), or the driver's bare "error:". Anchored to the start
# of a line, so the word in an IWYU symbol comment ("// for error::code"), an
# include path, or a source line quoted under a caret (indented) is not one.
compile_error = re.compile(r"^(?:\S.*?:\d+(?::\d+)?: )?(?:fatal )?error: ", re.MULTILINE)


android_headers = sorted((root / "android").glob("*.h"))


def run_iwyu(rel, entry):
    tokens = compile_db.tokens_for_entry(entry, compile_db.GCC_ONLY_ARGS)
    if not tokens:
        return {
            "rel": rel,
            "output": "No compile command tokens found for this entry.",
            "fatal": True,
            "suggested": False,
            "compile_failed": False,
        }

    cmd = list(tokens)
    cmd[compile_db.compiler_index(cmd)] = "include-what-you-use"
    cmd.append("-fno-color-diagnostics")
    if use_c_headers:
        # Every unit, C and C++ alike: see tools/iwyu-c-headers.imp for the rule.
        cmd.extend(["-Xiwyu", "--use_c_headers", "-Xiwyu", f"--mapping_file={c_headers_mapping}"])
    if qt_mapping.is_file() and compiles_against_qt(entry):
        cmd.extend(["-Xiwyu", f"--mapping_file={qt_mapping}"])
    if strict:
        cmd.extend(
            [
                "-Xiwyu",
                "--error=1",
                "-Xiwyu",
                "--quoted_includes_first",
                "-Xiwyu",
                "--max_line_length=120",
                "-Xiwyu",
                f"--check_also={root / 'include/dsd-neo/*/*.h'}",
                "-Xiwyu",
                f"--check_also={root / 'include/dsd-neo/*/*.hpp'}",
                "-Xiwyu",
                f"--check_also={root / 'src/*/*.h'}",
                "-Xiwyu",
                f"--check_also={root / 'src/*/*/*.h'}",
            ]
        )

        # One by one: a * in these patterns matches a / too, which would take in android/third_party.
        for header in android_headers:
            cmd.extend(["-Xiwyu", f"--check_also={header}"])

    try:
        proc = subprocess.run(
            cmd,
            cwd=entry.get("directory") or str(root),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            check=False,
        )
    except Exception as exc:
        return {
            "rel": rel,
            "output": f"Failed to execute IWYU command: {exc}",
            "fatal": True,
            "suggested": False,
            "compile_failed": False,
        }

    output = proc.stdout or ""
    suggested = bool(suggest_add_remove.search(output))
    # IWYU 0.27 exits 0 after a compile error such as a -Werror diagnostic and
    # goes on to analyse what it parsed, so the exit status cannot say whether
    # the unit compiled; only the diagnostics can.
    compile_failed = bool(compile_error.search(output))

    # IWYU may return non-zero when suggestions exist. Treat that as non-fatal in non-strict mode.
    fatal = compile_failed or (proc.returncode != 0 and not suggested)
    if strict and suggested:
        fatal = True

    return {
        "rel": rel,
        "output": output.strip(),
        "fatal": fatal,
        "suggested": suggested,
        "compile_failed": compile_failed,
    }


results = []
with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as executor:
    futures = [executor.submit(run_iwyu, rel, entry) for rel, entry in selected_entries]
    for future in concurrent.futures.as_completed(futures):
        results.append(future.result())

results.sort(key=lambda r: r["rel"])

fatal_count = 0
suggest_count = 0
compile_error_count = 0
for result in results:
    print(f"\n===== IWYU: {result['rel']} =====")
    if result["output"]:
        print(result["output"])
    if result["compile_failed"]:
        compile_error_count += 1
        print(f"iwyu: ERROR: {result['rel']} did not compile under IWYU's clang; see the errors above.")
    if result["fatal"]:
        fatal_count += 1
    if result["suggested"]:
        suggest_count += 1

print(
    f"\nIWYU summary: analyzed={len(results)} suggested={suggest_count} "
    f"compile_errors={compile_error_count} fatal={fatal_count}"
)

if fatal_count > 0:
    raise SystemExit(1)
raise SystemExit(0)
