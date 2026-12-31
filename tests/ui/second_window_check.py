#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Two windows at once: runs a case of a test, and the second program that the case asks for.

A process made by fork() alone cannot run Qt on every system, so the second one is started from here. The case asks for
it with a line on its standard output: "second", the part, the word it waits for and the folder both know, with tabs in
between. When the second program has ended, its exit code is in the file <word>-result in that folder.

Usage: second_window_check.py <test program> <case>
"""

import os
import subprocess
import sys
import threading


def text_of(raw):
    return raw.decode("utf-8") if os.name == "nt" else os.fsdecode(raw)


def report(process, folder, word):
    """Wait for the second program; its result is there as a whole or not at all."""
    code = process.wait()
    result = os.path.join(folder, word + "-result")
    try:
        with open(result + ".part", "w", encoding="ascii") as out:
            out.write(str(code))
        os.replace(result + ".part", result)
    except FileNotFoundError:
        pass  # the case has ended without waiting for it, and its folder is gone


def main():
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    program, case = sys.argv[1:]
    started = []
    first = subprocess.Popen([program, case], stdout=subprocess.PIPE)
    try:
        for line in first.stdout:
            fields = line.rstrip(b"\r\n").split(b"\t")
            if len(fields) != 4 or fields[0] != b"second":
                sys.stdout.write(line.decode("utf-8", "replace"))
                continue
            part, word, folder = (text_of(field) for field in fields[1:])
            second = subprocess.Popen([program, "--second", part, folder, word])
            waiter = threading.Thread(target=report, args=(second, folder, word))
            waiter.start()
            started.append((second, waiter))
        return first.wait()
    finally:
        for process in [first] + [second for second, _ in started]:
            if process.poll() is None:
                process.kill()
        for _, waiter in started:
            waiter.join()


if __name__ == "__main__":
    sys.exit(main())
