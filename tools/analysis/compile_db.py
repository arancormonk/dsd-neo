# SPDX-License-Identifier: GPL-3.0-or-later
"""Compilation databases as the per-translation-unit analyzers read them.

tools/clang_tidy.sh, tools/iwyu.sh, tools/gcc_fanalyzer.sh and tools/analysis/units.py share these rules: which entries
are the project's own, which command stands for a file that has several, and what happens to a requested file that the
database does not hold.
"""

import json
import pathlib
import shlex
import sys

C_SUFFIXES = frozenset({".c"})
CXX_SUFFIXES = frozenset({".cc", ".cpp", ".cxx"})

# Compiler options GCC accepts and clang rejects outright. The clang tools parse the recorded command line, so one of
# these anywhere in it aborts the whole translation unit and the file goes unanalyzed. Qt6 puts
# -mno-direct-extern-access on everything linking Qt when Qt was built with GCC, which is every Qt frontend and Qt test
# target in this tree. Dropping it changes nothing these tools examine: it is a codegen option.
GCC_ONLY_ARGS = frozenset({"-mno-direct-extern-access"})

DEPENDENCY_CACHE_KEYS = ("DSD_PFFFT_SOURCE_DIR:INTERNAL=", "DSD_TETRA_CRYPTO_SOURCE_DIR:INTERNAL=")


def is_translation_unit(path):
    return pathlib.PurePath(path).suffix.lower() in (C_SUFFIXES | CXX_SUFFIXES)


def is_c_translation_unit(path):
    return pathlib.PurePath(path).suffix.lower() in C_SUFFIXES


def is_vendored(rel):
    """Whether the repository-relative path @p rel belongs to a vendored upstream snapshot."""
    parts = pathlib.PurePosixPath(rel).parts
    return len(parts) >= 2 and parts[0] in ("src", "android") and parts[1] == "third_party"


def tokens_for_entry(entry, drop=frozenset()):
    """The words of a database entry's command, without those in @p drop."""
    args = entry.get("arguments")
    if args:
        tokens = list(args)
    else:
        command = entry.get("command") or ""
        try:
            tokens = shlex.split(command)
        except ValueError:
            tokens = command.split()
    return [token for token in tokens if token not in drop]


def compiler_index(tokens):
    """Where the compiler sits in @p tokens: after a ccache or sccache launcher, if there is one."""
    launcher = pathlib.PurePath(tokens[0]).name in {"ccache", "sccache"}
    return 1 if launcher and len(tokens) > 1 else 0


def score_entry(entry):
    """How well a command stands for its file: production flags over a test's, then the most explicit."""
    tokens = tokens_for_entry(entry)
    score = 0
    if any("/tests/" in t or t.startswith("tests/") for t in tokens):
        score -= 1000
    if any("tests/" in t for t in tokens if t.startswith("-I")):
        score -= 250
    # Prefer shared-library/object build flags.
    if "-fPIC" in tokens:
        score += 50
    if "-fPIE" in tokens:
        score -= 10
    # Prefer commands with more explicit defines and includes; they tend to match real builds.
    score += sum(1 for t in tokens if t.startswith(("-D", "-I")))
    return score + min(len(tokens), 500) // 10


class Selection:
    """The files a run analyzes, and the requested ones its database does not hold."""

    def __init__(self, files, missing):
        self.files = files
        self.missing = missing


class CompileDb:
    """The project's own entries of one compile_commands.json, by repository-relative path."""

    def __init__(self, path, root):
        self.path = pathlib.Path(path)
        self.root = pathlib.Path(root).resolve()
        try:
            data = json.loads(self.path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise SystemExit(f"Failed to read {self.path}: {exc}") from exc
        self._dependencies = self._dependency_sources()
        self.entries = {}
        for entry in data:
            rel = self._entry_path(entry)
            if rel is not None:
                self.entries.setdefault(rel, []).append(entry)

    def _dependency_sources(self):
        """The fetched dependencies' source directories, including an override inside the checkout."""
        cache = self.path.parent / "CMakeCache.txt"
        if not cache.exists():
            return []
        lines = cache.read_text(encoding="utf-8").splitlines()
        return [pathlib.Path(line.split("=", 1)[1]).resolve() for line in lines if line.startswith(DEPENDENCY_CACHE_KEYS)]

    def relative(self, path):
        """@p path as a project-owned repository-relative path, or None for anything else."""
        if any(path == source or source in path.parents for source in self._dependencies):
            return None
        try:
            rel = path.relative_to(self.root)
        except ValueError:
            return None
        if (rel.parts and rel.parts[0] == "build") or is_vendored(rel.as_posix()):
            return None
        return rel.as_posix()

    def _entry_path(self, entry):
        name = entry.get("file")
        if not name:
            return None
        path = pathlib.Path(name)
        if not path.is_absolute():
            path = pathlib.Path(entry.get("directory") or self.path.parent) / path
        return self.relative(path.resolve())

    def best(self, rel):
        return max(self.entries[rel], key=score_entry)

    def commands(self, files, all_commands):
        """(file, entry) for each command to analyze: every one, or the best of each file."""
        if all_commands:
            return [(rel, entry) for rel in files for entry in self.entries[rel]]
        return [(rel, self.best(rel)) for rel in files]

    def select(self, requested):
        """The translation units to analyze: those of @p requested, or all of them when it is empty."""
        if not requested:
            return Selection(sorted(self.entries), [])
        wanted = set()
        for name in requested:
            path = pathlib.Path(name)
            rel = self.relative(path if path.is_absolute() else (self.root / path).resolve())
            if rel is not None and is_translation_unit(rel):
                wanted.add(rel)
        return Selection(sorted(wanted & self.entries.keys()), sorted(wanted - self.entries.keys()))

    def describe(self):
        total = sum(len(entries) for entries in self.entries.values())
        multiple = sum(1 for entries in self.entries.values() if len(entries) > 1)
        return (f"Compilation database entries: {total} (unique files: {len(self.entries)}, files with multiple "
                f"commands: {multiple}, extra commands: {total - len(self.entries)})")


def report_missing(tool, missing, strict):
    """Say which requested files were not analyzed. Strict runs stop: they would pass over less than was asked.

    The names stay on the marked line, capped: tools/lib/check_runner.sh collects the line that carries ": NOTE: " and
    drops continuation lines.
    """
    if not missing:
        return
    shown = ", ".join(missing[:5]) + (f", and {len(missing) - 5} more" if len(missing) > 5 else "")
    what = (f"{len(missing)} requested file(s) are not in the compilation database and were not analyzed (it may be "
            f"stale, or the file belongs to another configuration: see tools/analysis/units.py): {shown}")
    if strict:
        raise SystemExit(f"{tool}: ERROR: {what}")
    print(f"{tool}: NOTE: {what}", file=sys.stderr)
