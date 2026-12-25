#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes the compilation database clang-tidy reads and lists the units it analyzes, for tools/clang_tidy.sh.

clang-tidy may process a file once per compile command. By default each file keeps its best command (--all-commands keeps
them all), and the options clang cannot parse come out either way, or every Qt unit would abort unanalyzed.
"""

import json
import pathlib
import shlex
import sys

import compile_db


def without_gcc_only_args(entry):
    """A copy of @p entry without the options clang cannot parse."""
    out = dict(entry)
    tokens = compile_db.tokens_for_entry(entry, compile_db.GCC_ONLY_ARGS)
    if out.get("arguments"):
        out["arguments"] = tokens
    elif len(tokens) != len(compile_db.tokens_for_entry(entry)):
        out["command"] = shlex.join(tokens)
    return out


def main(argv):
    db = compile_db.CompileDb(argv[0], argv[1])
    out_path = pathlib.Path(argv[2]) / "compile_commands.json"
    all_commands = bool(int(argv[3]))
    strict = bool(int(argv[4]))
    print(db.describe(), file=sys.stderr)
    selection = db.select(argv[5:])
    compile_db.report_missing("clang-tidy", selection.missing, strict)
    entries = [without_gcc_only_args(entry) for _rel, entry in db.commands(selection.files, all_commands)]
    out_path.write_text(json.dumps(entries, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    kind = "stripped" if all_commands else "deduped"
    print(f"Wrote {kind} compile database: {out_path} ({len(entries)} entries)", file=sys.stderr)
    for rel in selection.files:
        print(rel)


if __name__ == "__main__":
    main(sys.argv[1:])
