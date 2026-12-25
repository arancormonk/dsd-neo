#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs clang-tidy over translation units, one process each, for tools/clang_tidy.sh."""

import concurrent.futures
import os
import subprocess
import sys

pdb_dir, config_file, log_file, jobs = sys.argv[1:5]
files = sys.argv[5:]
jobs = max(1, int(jobs))


def run_one(rel):
    cmd = ["clang-tidy", "-p", pdb_dir, "--config-file", config_file, rel]
    try:
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=False)
    except Exception as exc:
        return rel, f"Failed to run clang-tidy on {rel}: {exc}", 1
    return rel, proc.stdout, proc.returncode


def size_of(rel):
    try:
        return os.path.getsize(rel)
    except OSError:
        return 0


# Largest files first, so the slowest units do not end up alone at the tail.
order = sorted(files, key=size_of, reverse=True)
analyzed = 0
unexplained = 0
# The log is opened before the first process starts and every section is
# flushed as it lands, so it can be tailed while the run is going and an
# interrupted run leaves a short log of this run rather than a complete-looking
# log of the last one. Sections are in completion order; the verdict below
# greps, so the order does not reach it.
with open(log_file, "w", encoding="utf-8") as log:
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [pool.submit(run_one, rel) for rel in order]
        # Ctrl-C otherwise runs the whole queue out: leaving the executor's
        # context waits for every already-submitted unit, which on a whole-tree
        # run is minutes of work after the interrupt. Cancelling the pending
        # futures leaves only the units already in flight, and re-raising skips
        # the summary line below so the verdict sees an unfinished run.
        try:
            for future in concurrent.futures.as_completed(futures):
                rel, output, rc = future.result()
                analyzed += 1
                log.write(f"===== clang-tidy: {rel} =====\n")
                log.write(output)
                if output and not output.endswith("\n"):
                    log.write("\n")
                # A worker killed without saying why - the OOM killer at a few
                # hundred MB per process, or a crash - would otherwise leave an
                # empty section, which reads exactly like a clean translation
                # unit.
                if rc != 0 and "error:" not in output:
                    unexplained += 1
                    log.write(
                        f"Error while processing {rel} (clang-tidy exited with status {rc} "
                        "and no diagnostics; the translation unit was not analyzed).\n"
                    )
                log.flush()
                print(f"[{analyzed}/{len(order)}] {rel}", file=sys.stderr)
        except KeyboardInterrupt:
            for future in futures:
                future.cancel()
            log.write("clang-tidy: interrupted; the remaining translation units were not analyzed.\n")
            log.flush()
            raise
    log.write(
        f"clang-tidy summary: analyzed={analyzed} of {len(order)} unexplained-failures={unexplained}\n"
    )
