#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that only jobs that must not overlap wait for each other.

GitHub schedules the account's runners. A job-level concurrency group makes its
jobs run one at a time across every branch and pull request, so only the jobs in
LOCKS have one: those that write the same release, nightly tag or AUR package.
Every other group and every max-parallel limit is an error, and so is a job that
may write the repository's contents, which a release or tag needs, but is not in
the table. A step that publishes with a token of its own is not recognized.

actionlint validates YAML and expressions. The small reader here accepts only the
block style the workflows use: another layout must fail, not silently escape the
check. No third-party Python packages are needed in CI.
"""

import pathlib
import re
import sys

RELEASE_LOCK = "release-publish"
LOCKS = {
    "android-ci.yaml": {"publish-apk": RELEASE_LOCK},
    "linux-appimage.yaml": {"publish-appimage": RELEASE_LOCK},
    "linux-ci.yaml": {
        "update-nightly-tag": RELEASE_LOCK,
        "update-aur-git": "aur-dsd-neo-git",
        "update-aur-release": "aur-dsd-neo",
    },
    "macos-ci.yaml": {"publish-portable-dmg": RELEASE_LOCK},
    "windows-ci.yaml": {"publish-native-msvc": RELEASE_LOCK},
}
# The publishers wait for this job's release while they hold the lock.
UNLOCKED_WRITERS = {"release.yml": {"create-release-metadata"}}
NAMES_AUR = re.compile(r"\baur\.archlinux\.org\b")
CHANGES_WORKFLOW = "./.github/workflows/ci-changes.yml"


def lock_block(group):
    """The one accepted spelling. Without these settings a second publisher would
    cancel the one already waiting."""
    return (
        f"    concurrency:\n      group: {group}\n"
        "      cancel-in-progress: false\n      queue: max"
    )


def block(text, key, indent):
    """Read one consistently indented mapping, refusing duplicate/flow keys."""
    lines = text.splitlines()
    starts = [
        i
        for i, line in enumerate(lines)
        if re.match(rf"^{' ' * indent}{re.escape(key)}:", line)
    ]
    if len(starts) != 1 or lines[starts[0]].strip() != f"{key}:":
        raise ValueError(f"expected one block-style {key} mapping")
    result = []
    for line in lines[starts[0] + 1 :]:
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        if len(line) - len(line.lstrip()) <= indent:
            break
        result.append(line)
    return "\n".join(result)


def entries(text, indent, what):
    """Split a block-style mapping into {key: its lines}, refusing other layouts."""
    found = {}
    key = None
    for line in text.splitlines():
        depth = len(line) - len(line.lstrip())
        if depth > indent and key is not None:
            found[key] += "\n" + line
            continue
        plain = re.match(rf"^{' ' * indent}([A-Za-z][\w-]*):(?: |$)", line)
        if not plain:
            raise ValueError(f"{what}: unsupported layout: {line.strip()}")
        key = plain[1]
        if key in found:
            raise ValueError(f"{what}: duplicate {key}")
        found[key] = line
    return found


def writes_contents(lines, what):
    """Whether a permissions mapping grants contents: write; refuse other layouts."""
    header, *grants = lines.splitlines()
    if header.strip() == "permissions: {}" and not grants:
        return False
    if header.strip() != "permissions:" or not grants:
        raise ValueError(f"{what}: unsupported permissions layout")
    granted = {}
    for line in grants:
        grant = re.fullmatch(r" +([a-z-]+): (read|write|none)(?: +#.*)?", line)
        if not grant:
            raise ValueError(f"{what}: unsupported permission: {line.strip()}")
        if grant[1] in granted:
            raise ValueError(f"{what}: duplicate permission: {grant[1]}")
        granted[grant[1]] = grant[2]
    return granted.get("contents") == "write"


def check_matrix(name, job):
    settings = entries(block(job["strategy"], "strategy", 4), 6, name)
    if "max-parallel" in settings:
        raise ValueError(f"{name}: max-parallel holds back jobs GitHub could run")
    matrix = entries(block(job["strategy"], "matrix", 6), 8, name)
    header, *legs = matrix.get("include", "").splitlines() or [""]
    if (
        set(matrix) != {"include"}
        or header.strip() != "include:"
        or not legs
        or (not legs[0].lstrip().startswith("- "))
    ):
        raise ValueError(f"{name}: matrices must use a block-style include only")
    # An expression could leave out legs whose check names are required.
    for line in legs:
        if not re.fullmatch(r" {10}(?:- |  )[\w-]+: +[^\s&*|>].*", line) or re.search(
            r"\$\{\{|\\", line
        ):
            raise ValueError(f"{name}: matrix legs must be literal: {line.strip()}")
    needs = job.get("needs", "    needs: []")
    if not re.fullmatch(r"    needs: (?:[\w-]+|\[[\w, -]*\])", needs):
        raise ValueError(f"{name}: unsupported needs layout")
    if re.search(r"\bchanges\b", needs) and job.get("if") != (
        "    if: ${{ !cancelled() }}"
    ):
        raise ValueError(
            f"{name}: classified matrices must expand to report all required checks"
        )


def check_workflow(text, locks=None, unlocked_writers=()):
    """Raise ValueError unless exactly the jobs in locks hold a lock, each its own."""
    locks = locks or {}
    head, separator, body = text.partition("\njobs:\n")
    if not separator or re.search(r"^[^\s#]", body, re.MULTILINE):
        raise ValueError("jobs must be the last, block-style mapping")
    settings = "\n".join(re.findall(r"^(?!\s*(?:#|$)).*", head, re.MULTILINE))
    header = entries(settings, 0, "workflow")
    if "permissions" in header and writes_contents(header["permissions"], "workflow"):
        raise ValueError("only a job may be given write access to the contents")
    if NAMES_AUR.search(head):
        raise ValueError("only a job with its package's lock may name the AUR")
    if re.search(r"^\s*(?:- )?(?:<<|[\w-]+): +[&*]\w|^\s*- [&*]\w", body, re.MULTILINE):
        raise ValueError("anchors and aliases are not supported")
    jobs = entries(block(text, "jobs", 0), 2, "jobs")
    if not jobs:
        raise ValueError("no jobs")
    for name, source in jobs.items():
        job = entries(block(source, name, 2), 4, name)
        if ("runs-on" in job) == ("uses" in job):
            raise ValueError(f"{name}: a job needs either runs-on or uses")
        lock = locks.get(name)
        if job.get("concurrency") != (lock_block(lock) if lock else None):
            raise ValueError(
                f"{name}: its lock must be the {lock} block"
                if lock
                else f"{name}: a job-level group makes every branch's jobs wait for each other"
            )
        if "uses" in job:
            called = job["uses"].split("#")[0].strip()
            if called != f"uses: {CHANGES_WORKFLOW}":
                raise ValueError(f"{name}: only the changes workflow may be called")
        writes = "permissions" in job and writes_contents(job["permissions"], name)
        if writes and lock != RELEASE_LOCK and name not in unlocked_writers:
            raise ValueError(
                f"{name}: may write a release or tag, so it needs the {RELEASE_LOCK} lock"
            )
        if NAMES_AUR.search(source) and not (lock or "").startswith("aur-"):
            raise ValueError(f"{name}: uses the AUR, so it needs its package's lock")
        if "strategy" in job:
            check_matrix(name, job)
    missing = (set(locks) | set(unlocked_writers)) - set(jobs)
    if missing:
        raise ValueError(f"no such jobs: {', '.join(sorted(missing))}")


def main():
    if len(sys.argv) > 1:
        print("This check takes no arguments: it reads every workflow", file=sys.stderr)
        return 2
    paths = sorted(pathlib.Path(".github/workflows").glob("*.y*ml"))
    missing = (set(LOCKS) | set(UNLOCKED_WRITERS)) - {path.name for path in paths}
    if missing:
        print(f"No such workflows: {', '.join(sorted(missing))}", file=sys.stderr)
        return 1
    for path in paths:
        try:
            check_workflow(
                path.read_text(encoding="utf-8"),
                LOCKS.get(path.name),
                UNLOCKED_WRITERS.get(path.name, ()),
            )
        except (OSError, ValueError) as error:
            print(f"{path}: {error}", file=sys.stderr)
            return 1
    held = sorted({lock for jobs in LOCKS.values() for lock in jobs.values()})
    print(f"CI job locks: {', '.join(held)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
