#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
"""The lint wrappers read every file name git lists.

Git quotes a name with non-ASCII bytes, quotes or tabs unless asked for raw (-z)
output. A quoted name is not a file, so the wrappers that find their own files
dropped it and passed without checking it. Each case runs a wrapper in a scratch
repository with a stand-in for the program it wraps, and reads which files that
program was given.
"""

import importlib.util
import os
import shutil
import stat
import subprocess
import sys
import tempfile

ODD = ("caf\u00e9", "quote\"name", "tab\tname", "two words", "\U0001fae0", "\U0001fae1")
STAND_IN = """#!{bash}
printf '%s\\0' "$@" >> "$CALLS"
"""


def write(root, path, text):
    full = os.path.join(root, path)
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return full


def main():
    # usage: test_lint_file_names.py <source root> <bash> <git>
    source, bash, git = os.path.abspath(sys.argv[1]), sys.argv[2], sys.argv[3]
    with tempfile.TemporaryDirectory(prefix="lint_file_names_") as scratch:
        repo, stand_ins = os.path.join(scratch, "repo"), os.path.join(scratch, "bin")
        os.mkdir(repo)
        calls = os.path.join(scratch, "calls")
        for tool in ("shellcheck", "shfmt", "actionlint", "gersemi", "semgrep"):
            os.chmod(write(stand_ins, tool, STAND_IN.format(bash=bash)), stat.S_IRWXU)
        path = os.pathsep.join([stand_ins, os.path.dirname(os.path.abspath(git)), os.environ.get("PATH", "")])
        # The wrappers run the interpreter by this name. A git hook that starts this test sets GIT_DIR and
        # GIT_INDEX_FILE, which would send the commands below to the caller's repository.
        os.chmod(write(stand_ins, "python3", f"#!{bash}\nexec '{sys.executable}' \"$@\"\n"), stat.S_IRWXU)
        env = {name: value for name, value in os.environ.items() if not name.startswith("GIT_")}
        env.update(PATH=path, CALLS=calls, GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1")

        def run(*command):
            result = subprocess.run(command, cwd=repo, env=env, capture_output=True, text=True, timeout=60)
            assert result.returncode == 0, (command, result.stdout, result.stderr)
            return result.stdout

        def expect_given(label, command, names):
            if os.path.exists(calls):
                os.remove(calls)
            run(*command)
            assert os.path.exists(calls), f"{label}: the program was not run"
            with open(calls, "rb") as handle:
                given = [name.decode("utf-8") for name in handle.read().split(b"\0")]
            missing = [name for name in names if name not in given]
            assert not missing, f"{label}: not given {missing}"
            print(f"PASS {label}")

        run(git, "init", "-q")
        run(git, "config", "maintenance.auto", "false")
        # The quoting needs git's default, whatever the global config says.
        run(git, "config", "core.quotePath", "true")
        run(git, "config", "core.excludesFile", os.devnull)

        # workflow_lint.sh checks the job locks first.
        write(repo, "tools/check_ci_concurrency.py", "")
        scripts = [f"tools/{name}.sh" for name in ODD]
        shebangs = [f"tools/{name}" for name in ODD]
        workflows = [f".github/workflows/{name}.yml" for name in ODD]
        cmake = [f"cmake/{name}.cmake" for name in ODD]
        sources = [f"src/{name}.c" for name in ODD]
        for name in (*scripts, *shebangs):
            write(repo, name, "#!/bin/sh\n")
        for name in workflows:
            write(repo, name, "on: push\n")
        for name in cmake:
            write(repo, name, "set(a b)\n")
        for name in sources:
            write(repo, name, "int counted_name;\n")

        # New files are found before they are tracked, and again once they are. A script
        # known only by its first line is found once it is tracked.
        wrapper = os.path.join(source, "tools")
        for state in ("untracked", "tracked"):
            if state == "tracked":
                run(git, "add", "-A")
            shell = scripts if state == "untracked" else [*scripts, *shebangs]
            expect_given(f"shell lint, {state}", (bash, f"{wrapper}/shell_lint.sh"), shell)
            expect_given(f"workflow lint, {state}", (bash, f"{wrapper}/workflow_lint.sh"), workflows)
            expect_given(f"CMake format, {state}", (bash, f"{wrapper}/cmake_format_check.sh"), cmake)
            expect_given(f"Semgrep, {state}", (bash, f"{wrapper}/semgrep.sh", "--", "src"), sources)

        # A field is left out of the float-comparison rule when any source declares an integer of its name.
        script = os.path.join(repo, "tools", "semgrep_float_fields.py")
        shutil.copy2(os.path.join(wrapper, "semgrep_float_fields.py"), script)
        spec = importlib.util.spec_from_file_location("semgrep_float_fields", script)
        fields = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fields)
        for header in fields.HEADERS:
            write(repo, header, "float counted_name;\nfloat plain_name;\n")
        run(git, "add", "-A")
        assert run(sys.executable, script) == "plain_name\n"
        print("PASS float fields")
    return 0


if __name__ == "__main__":
    sys.exit(main())
