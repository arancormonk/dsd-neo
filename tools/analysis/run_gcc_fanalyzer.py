#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs GCC's -fanalyzer over a compilation database's C translation units, for tools/gcc_fanalyzer.sh."""

import concurrent.futures
import os
import pathlib
import re
import subprocess
import sys

import compile_db

db = compile_db.CompileDb(sys.argv[1], sys.argv[2])
root = db.root
strict = bool(int(sys.argv[3]))
all_commands = bool(int(sys.argv[4]))
jobs = max(1, int(sys.argv[5]))
requested = sys.argv[6:]

print(db.describe())
selection = db.select(requested)
compile_db.report_missing("gcc-fanalyzer", [p for p in selection.missing if compile_db.is_c_translation_unit(p)], strict)
selected_rel = selection.files

# GCC manual, -fanalyzer: "The analyzer is only suitable for use on C code in
# this release." On C++ it walks exception-unwind edges out of extern "C"
# callees that cannot throw, and reports leaks on paths no execution reaches.
skipped_cxx = [p for p in selected_rel if not compile_db.is_c_translation_unit(p)]
selected_rel = [p for p in selected_rel if compile_db.is_c_translation_unit(p)]
if skipped_cxx and requested:
    # Asked for these and did not analyze them, so it goes to the gate as a note.
    # The names stay on the marked line: the runner drops continuation lines.
    shown = ", ".join(skipped_cxx[:5])
    if len(skipped_cxx) > 5:
        shown += f", and {len(skipped_cxx) - 5} more"
    print(
        f"gcc-fanalyzer: NOTE: {len(skipped_cxx)} requested C++ translation unit(s) were not "
        f"analyzed (GCC supports -fanalyzer on C only): {shown}"
    )
elif skipped_cxx:
    print(f"Skipping {len(skipped_cxx)} C++ translation unit(s): GCC analyzes C only.")

if not selected_rel:
    print("No translation units selected for GCC analyzer.")
    raise SystemExit(0)

selected_entries = db.commands(selected_rel, all_commands)

print(
    f"Running GCC -fanalyzer on {len(selected_entries)} compile command(s) "
    f"(strict={'yes' if strict else 'no'}, jobs={jobs})..."
)

# --strict adds -Werror, so GCC spells these [-Werror=analyzer-...] instead.
analyzer_diag = re.compile(r"\[-W(?:error=)?analyzer-[^]]+\]")
# Anchored on the "file:line:col: error:" / "cc1: error:" prefix, so a source
# line quoted inside an analyzer trace cannot pass for a diagnostic of its own.
compiler_error = re.compile(r"^\S+: (?:fatal )?error:", re.MULTILINE)
compiler_warning = re.compile(r"^\S+: warning:", re.MULTILINE)


def transform_command(rel, entry):
    tokens = compile_db.tokens_for_entry(entry)
    if not tokens:
        return None, "No compile command tokens found for this entry."

    cmd = list(tokens)
    # Only C units reach this point, so the driver is always gcc.
    suffix = pathlib.Path(rel).suffix.lower()
    cmd[compile_db.compiler_index(cmd)] = "gcc"

    filtered = []
    skip_next = False
    for token in cmd:
        if skip_next:
            skip_next = False
            continue
        if token in {"-o", "-MF", "-MT", "-MQ", "--output"}:
            skip_next = True
            continue
        if token in {"-MMD", "-MD", "-c"}:
            continue
        filtered.append(token)

    # -fanalyzer is an IPA pass and never runs under -fsyntax-only, which is how
    # this script came to analyze nothing at all. Assembling to /dev/null keeps
    # the run cheap and gives the pass a function body to walk.
    filtered.extend(["-S", "-o", os.devnull, "-fanalyzer", "-fdiagnostics-color=never"])
    # dsd_safe_memset_impl() and its neighbours in core/safe_api.h compare their
    # destination against NULL, which teaches the analyzer that the caller's own
    # pointer parameter may be NULL; every DSD_MEMSET(p, 0, sizeof *p) followed by
    # p->field then reads as a null dereference. Zeroing a struct that way is the
    # project convention, so the class costs 91 reports here and has never
    # covered a reachable path.
    filtered.append("-Wno-analyzer-null-dereference")
    if strict:
        strict_warnings = [
            "-Wall",
            "-Wextra",
            "-Wpedantic",
            "-Wformat=2",
            "-Wvla",
            "-Wduplicated-cond",
            "-Wduplicated-branches",
            "-Wlogical-op",
            "-Wnull-dereference",
            "-Warray-bounds=2",
            "-Wstringop-overflow=4",
        ]
        if suffix == ".c":
            strict_warnings.extend(
                [
                    "-Wstrict-prototypes",
                    "-Wmissing-prototypes",
                    "-Wold-style-definition",
                ]
            )
        strict_warnings.append("-Werror")
        filtered.extend(strict_warnings)

    return filtered, ""


def run_gcc_analyzer(rel, entry):
    cmd, err = transform_command(rel, entry)
    if not cmd:
        return {
            "rel": rel,
            "output": err,
            "fatal": True,
            "analyzer_hits": 0,
        }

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
            "output": f"Failed to execute GCC analyzer command: {exc}",
            "fatal": True,
            "analyzer_hits": 0,
        }

    output = proc.stdout or ""
    analyzer_hits = len(analyzer_diag.findall(output))
    has_error = bool(compiler_error.search(output))
    has_warning = bool(compiler_warning.search(output))

    fatal = has_error or analyzer_hits > 0
    if strict and has_warning:
        fatal = True

    if proc.returncode != 0 and not fatal:
        # Conservative: non-zero without recognized diagnostics still fails.
        fatal = True

    return {
        "rel": rel,
        "output": output.strip(),
        "fatal": fatal,
        "analyzer_hits": analyzer_hits,
    }


results = []
with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as executor:
    futures = [executor.submit(run_gcc_analyzer, rel, entry) for rel, entry in selected_entries]
    for future in concurrent.futures.as_completed(futures):
        results.append(future.result())

results.sort(key=lambda r: r["rel"])

fatal_count = 0
hit_count = 0
for result in results:
    print(f"\n===== GCC analyzer: {result['rel']} =====")
    if result["output"]:
        print(result["output"])
    if result["fatal"]:
        fatal_count += 1
    hit_count += result["analyzer_hits"]

print(
    f"\nGCC analyzer summary: analyzed={len(results)} analyzer_diagnostics={hit_count} fatal={fatal_count}"
)

if fatal_count > 0:
    raise SystemExit(1)
raise SystemExit(0)
