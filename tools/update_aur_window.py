#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Give an AUR recipe the desktop window: Qt among its dependencies, and the build option on."""

import argparse
from pathlib import Path
import re

PACKAGES = ("qt6-base", "qt6-declarative")
MINIMUM = "6.10"  # DSD_QT_UI_MINIMUM in cmake/QtUi.cmake
OPTION = "-DDSD_ENABLE_QT_UI=ON"


def update(text):
    depends = re.search(r"^depends=\(\n(.*?)^\)\n", text, flags=re.DOTALL | re.MULTILINE)
    if depends is None or len(re.findall(r"^depends=\(", text, flags=re.MULTILINE)) != 1:
        raise ValueError("Unsupported PKGBUILD: expected one depends list, an entry a line")
    listed = depends.group(1)
    for package in PACKAGES:
        wanted = f"    '{package}>={MINIMUM}'\n"
        if wanted not in listed:
            listed = re.sub(rf"^\s*'{re.escape(package)}(?:[<>=][^']*)?'\n", "", listed, flags=re.MULTILINE) + wanted
    text = text[:depends.start(1)] + listed + text[depends.end(1):]
    if OPTION not in text:
        if "DSD_ENABLE_QT_UI" in text:
            raise ValueError("Unsupported PKGBUILD: it sets DSD_ENABLE_QT_UI to something else")
        anchor = "        -DCMAKE_INSTALL_PREFIX=/usr \\\n"
        if text.count(anchor) != 1:
            raise ValueError("Unsupported PKGBUILD: expected one CMake install prefix")
        text = text.replace(anchor, anchor + f"        {OPTION} \\\n")
    return text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pkgbuild", type=Path)
    parser.add_argument("--check", action="store_true", help="change nothing; exit with 1 when it would")
    args = parser.parse_args()
    before = args.pkgbuild.read_text(encoding="utf-8")
    after = update(before)
    if args.check:
        raise SystemExit(0 if before == after else 1)
    args.pkgbuild.write_text(after, encoding="utf-8")


if __name__ == "__main__":
    main()
