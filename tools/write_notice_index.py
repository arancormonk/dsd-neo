#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write notice-index.txt into a desktop package's documentation folder: each other file in it, one path per line.

The Licenses screen of the desktop window lists what this index names (DecoderHost::licenseFiles()), and takes a
folder without one for an installation that carries no Qt. Run it last, once every notice is staged;
tools/check_release_notices.py --index checks the result. The APK's staging writes its own.
"""

import argparse
import sys
from pathlib import Path

INDEX = "notice-index.txt"
FIRST = ("LICENSE", "COPYRIGHT", "THIRD_PARTY.md")  # as in the APK's index


def notice_index(folder):
    names = {path.relative_to(folder).as_posix() for path in folder.rglob("*") if path.is_file()} - {INDEX}
    if links := sorted(path.relative_to(folder).as_posix() for path in folder.rglob("*") if path.is_symlink()):
        raise ValueError(f"{links[0]} is a link: the package has to carry the file itself")
    if not names:
        raise ValueError(f"{folder} holds no notice")
    for name in sorted(names):
        # The screen reads a line for a name, and refuses these characters in one.
        if name != name.strip() or any(c in name for c in "\r\n\\:"):
            raise ValueError(f"the licenses screen cannot show a file named {name!r}")
    order = [name for name in FIRST if name in names] + sorted(names.difference(FIRST))
    return "".join(name + "\n" for name in order)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder", type=Path, help="the package's documentation folder (share/doc/dsd-neo)")
    folder = parser.parse_args().folder
    try:
        if not folder.is_dir():
            raise ValueError(f"no folder {folder}")
        text = notice_index(folder)
    except ValueError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    (folder / INDEX).write_bytes(text.encode("utf-8"))
    print(f"{folder / INDEX} names {len(text.splitlines())} files.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
