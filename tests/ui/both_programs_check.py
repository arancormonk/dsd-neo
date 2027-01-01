#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The window and the terminal program at once on one shared folder, each a test program with the real parts of its own.

They take turns: each does its next part when it finds the other one's mark in the folder. The terminal is started again
for its last part, as a user does. Neither can start the other one: a process made by fork() cannot run Qt everywhere.
Both are watched: one that ends early, or cannot be checked here, ends the test. The folder goes over in hexadecimal, in
letters that every code page of Windows has.

Usage: both_programs_check.py <window's test program> <terminal's test program>
"""

import os
import subprocess
import sys
import tempfile
import time

NOT_CHECKED = 77
LIMIT_S = 280


def wait(process, beside, deadline):
    """The exit code of a program, or that of the one beside it when that one fails first."""
    while process.poll() is None:
        if beside.poll():
            return beside.returncode
        if time.monotonic() > deadline:
            print("the programs do not come to an end", file=sys.stderr)
            return 1
        time.sleep(0.05)
    return process.returncode


def main():
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    window, terminal = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="dsd_neo_together_", ignore_cleanup_errors=os.name == "nt") as made:
        folder = os.path.realpath(made)
        for name in ("imports", "library"):
            os.makedirs(os.path.join(folder, "config", name), mode=0o700)
        library = {
            "saved_systems.json": "[]",
            "scan_lists.json": "[]",
            "decryption_profiles.json": "[]",
            "settings.json": "{}",
            "mark": "0a0b0c0d" * 4,
        }
        for name, text in library.items():
            with open(os.path.join(folder, "config", "library", name), "w", encoding="ascii") as store:
                store.write(text)
        spelled = folder.encode("utf-8" if os.name == "nt" else sys.getfilesystemencoding(), "surrogateescape").hex()
        deadline = time.monotonic() + LIMIT_S
        running = [subprocess.Popen([window, "--together", spelled])]
        try:
            for part in ("together", "together-again"):
                running.append(subprocess.Popen([terminal, "--second", part, ".", spelled]))
                code = wait(running[-1], running[0], deadline)
                if code != 0:
                    print(f"one of them ended with {code} in the terminal's part {part}", file=sys.stderr)
                    return code if code == NOT_CHECKED else 1
            return wait(running[0], running[-1], deadline)
        finally:
            for process in running:
                if process.poll() is None:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    sys.exit(main())
