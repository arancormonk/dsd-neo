#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Update both PFFFT pins atomically after downloading an immutable archive."""

import argparse
import hashlib
import io
import os
from pathlib import Path
import posixpath
import re
import tarfile
import tempfile
import urllib.request
import ssl

PINS = Path(__file__).resolve().with_name("ci-dependency-pins.env")
PFFFT_CMAKE = Path(__file__).resolve().parents[1] / "cmake" / "Pffft.cmake"
ROOT = Path(__file__).resolve().parents[1]
LICENSEREF_MEMBER = "third_party/pffft/LicenseRef-PFFFT.txt"
# Every include directive of a source file; a commented-out one counts too, which only errs on the strict side.
DIRECTIVE = re.compile(r'^[ \t]*#[ \t]*include\b(.*)$', re.MULTILINE)
# The forms the closure check resolves: a quoted or angle-bracket name, then at most a comment. Any other form (a
# macro, a comment before the name, a continued line) is refused rather than skipped.
INCLUDE_FORM = re.compile(r'[ \t]*(?:"([^"\n]+)"|<([^>\n]+)>)[ \t]*(?:(?://|/\*).*)?')
LINE_DIRECTIVE = re.compile(r'[ \t]*#[ \t]*include\b')


def names_include(line):
    """Whether a '#' on @p line is followed, through spaces, tabs or /* */ comments, by the word "include". Such a line
    that is not a directive at the line's start (a comment before the '#', "#/**/include") is refused, as the other
    unresolved forms are. A plain scan, not a regular expression, so its time stays linear in the comments it skips.
    Limit: a directive split by a line splice inside "include" itself is not seen."""
    start = line.find("#")
    while start >= 0:
        at = start + 1
        while at < len(line):
            if line[at] in " \t":
                at += 1
            elif line.startswith("/*", at):
                end = line.find("*/", at + 2)
                if end < 0:
                    break
                at = end + 2
            else:
                break
        if line.startswith("include", at) and not line[at + 7:at + 8].isalnum() and line[at + 7:at + 8] != "_":
            return True
        start = line.find("#", start + 1)
    return False
# The include directories cmake/Pffft.cmake gives the target inside the PFFFT tree, searched for both forms.
INCLUDE_DIRS = ("include/pffft",)


def required_files(cmake=PFFFT_CMAKE):
    """The sources and notices cmake/Pffft.cmake requires of a PFFFT source tree."""
    text = cmake.read_text(encoding="utf-8")
    names = []
    for group in ("sources", "notices"):
        block = re.search(rf"^set\(_pffft_{group}\n(.*?)^\)", text, re.MULTILINE | re.DOTALL)
        if block is None:
            raise ValueError(f"{cmake} has no _pffft_{group} list")
        names += block.group(1).split()
    return names


def include_closure(read, roots):
    """Every file the given source files reach through their includes, resolved as the compiler does: a quoted include
    in the including file's directory first, then in INCLUDE_DIRS; an angle-bracket include in INCLUDE_DIRS only.
    read(path) returns a file's text, or None if the tree lacks it. A quoted include that resolves nowhere in the tree
    is an error: it would be a file the list cannot name. An angle-bracket include found nowhere in the tree is a
    system header. An include of another form, an absolute name, or a name that leaves the tree is an error."""
    seen = set()
    pending = list(roots)
    while pending:
        path = pending.pop()
        if path in seen:
            continue
        seen.add(path)
        text = read(path)
        if text is None:
            raise ValueError(f"PFFFT source is missing {path}")
        parent = posixpath.dirname(path)
        for line in text.splitlines():
            if names_include(line) and not LINE_DIRECTIVE.match(line):
                raise ValueError(f"PFFFT source {path} has an include the check cannot resolve: {line.strip()}")
        for rest in DIRECTIVE.findall(text):
            form = INCLUDE_FORM.fullmatch(rest)
            if form is None:
                raise ValueError(f"PFFFT source {path} has an include the check cannot resolve: #include{rest}")
            quoted, angled = form.groups()
            name = quoted or angled
            directories = ((parent,) if quoted else ()) + INCLUDE_DIRS
            candidates = [posixpath.normpath(posixpath.join(directory, name)) for directory in directories]
            if posixpath.isabs(name) or any(candidate == ".." or candidate.startswith("../") for candidate in candidates):
                raise ValueError(f"PFFFT source {path} includes {name}, which leaves the source tree")
            found = next((candidate for candidate in candidates if read(candidate) is not None), None)
            if found is not None:
                pending.append(found)
            elif quoted:
                raise ValueError(f"PFFFT source {path} includes {name}, which is not in the source tree")
    return seen


def check_closure(read, cmake=PFFFT_CMAKE):
    """Refuse a PFFFT source whose compiled files reach a file cmake/Pffft.cmake does not list, so an incomplete
    offline source cannot pass configure and then fail mid-build."""
    listed = required_files(cmake)
    sources = [name for name in listed if name.endswith(".c")]
    missing = sorted(include_closure(read, sources) - set(listed))
    if missing:
        raise ValueError(f"{cmake} must list {', '.join(missing)} in _pffft_sources")


def tree_reader(root):
    """read() for check_closure over a directory."""
    def read(path):
        file = Path(root) / path
        return file.read_text(encoding="utf-8", errors="replace") if file.is_file() else None
    return read


def archive_reader(source, prefix):
    """read() for check_closure over an open tar archive whose members sit under prefix."""
    def read(path):
        try:
            member = source.getmember(f"{prefix}/{path}")
        except KeyError:
            return None
        return source.extractfile(member).read().decode("utf-8", errors="replace") if member.isfile() else None
    return read


def download_archive(sha):
    # Only HTTPS is supported: no file:// handler or redirect handler is installed.
    opener = urllib.request.OpenerDirector()
    opener.add_handler(urllib.request.HTTPSHandler(context=ssl.create_default_context()))
    url = f"https://codeload.github.com/arancormonk/pffft-neo/tar.gz/{sha}"
    with opener.open(url, timeout=120) as response:
        if response.status != 200:
            raise OSError(f"PFFFT download returned HTTP {response.status}")
        return response.read()


def replace_files(contents):
    """Replace each path with its bytes, all or none: every file is written beside its destination first, and a
    failed move puts back the files already replaced."""
    staged = []
    replaced = []
    try:
        for path, data in contents:
            with tempfile.NamedTemporaryFile(mode="wb", dir=path.parent, delete=False) as output:
                staged.append((path, Path(output.name), path.read_bytes()))
                output.write(data)
            staged[-1][1].chmod(path.stat().st_mode)
        for path, temporary, original in staged:
            os.replace(temporary, path)
            replaced.append((path, original))
    except BaseException:
        for path, original in reversed(replaced):
            path.write_bytes(original)
        raise
    finally:
        for _, temporary, _ in staged:
            temporary.unlink(missing_ok=True)


def update_pins(sha, root=ROOT):
    """Move the pins in root's tools/ci-dependency-pins.env, with the tracked LICENSES/LicenseRef-PFFFT.txt
    (pffft-neo's retained-notice record, the inventory's LicenseRef-PFFFT) and its hash in legal/components.json."""
    pins = root / "tools" / "ci-dependency-pins.env"
    licenseref = root / "LICENSES" / "LicenseRef-PFFFT.txt"
    inventory = root / "legal" / "components.json"
    if not re.fullmatch(r"[0-9a-fA-F]{40}", sha):
        raise ValueError("PFFFT revision must be a full 40-character commit SHA")
    sha = sha.lower()
    archive = download_archive(sha)
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as source:
        for name in required_files():
            if not source.getmember(f"pffft-neo-{sha}/{name}").isfile():
                raise ValueError(f"PFFFT archive is missing {name}")
        check_closure(archive_reader(source, f"pffft-neo-{sha}"))
        notice = source.extractfile(f"pffft-neo-{sha}/{LICENSEREF_MEMBER}").read()
    digest = hashlib.sha256(archive).hexdigest()
    # The tracked LicenseRef text and its inventory hash (over LF line endings) follow the pin.
    records = inventory.read_text(encoding="utf-8")
    key = r'("LICENSES/LicenseRef-PFFFT\.txt": ")[0-9a-f]{64}(")'
    if len(re.findall(key, records)) != 1:
        raise ValueError(f"Expected exactly one LicenseRef-PFFFT notice hash in {inventory}")
    notice_digest = hashlib.sha256(notice.replace(b"\r\n", b"\n")).hexdigest()
    records = re.sub(key, rf"\g<1>{notice_digest}\g<2>", records)
    text = pins.read_text(encoding="utf-8")
    for key, value in (("PFFFT_SHA", sha), ("PFFFT_ARCHIVE_SHA256", digest)):
        pattern = rf"^{key}=.*$"
        if len(re.findall(pattern, text, flags=re.MULTILINE)) != 1:
            raise ValueError(f"Expected exactly one {key} in {pins}")
        text = re.sub(pattern, f"{key}={value}", text, flags=re.MULTILINE)
    replace_files(((licenseref, notice), (inventory, records.encode("utf-8")), (pins, text.encode("utf-8"))))
    print(f"PFFFT_SHA={sha}\nPFFFT_ARCHIVE_SHA256={digest}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sha", help="full commit SHA from arancormonk/pffft-neo")
    args = parser.parse_args()
    try:
        update_pins(args.sha)
    except (OSError, ValueError, KeyError, tarfile.TarError) as error:
        parser.exit(1, f"PFFFT pin update failed: {error}\n")


if __name__ == "__main__":
    main()
