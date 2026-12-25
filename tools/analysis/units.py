#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which build configuration analyzes each translation unit, and the check that none is left out.

The analyzers read a compilation database, and no single configuration compiles every file. A file the database does not
hold used to be skipped with a pass, which is how the Qt frontend and most of android/ went unanalyzed. Here each tracked
translation unit belongs to one configuration by rule (`host` unless a rule says otherwise) or is an exception with a
reason. Each configuration is verified against its own database, so a job needs no other job's build.

  units.py select --tool clang-tidy --config host [files...]   the files the tool takes there (all when none is given)
  units.py configs --tool clang-tidy [files...]                the configurations those files need
  units.py verify --config host --build-dir DIR                fail when the database lacks a file it should hold
  units.py inventory                                           fail on a rule or an exception that matches nothing
"""

import argparse
import fnmatch
import pathlib
import re
import subprocess
import sys

import compile_db

ROOT = pathlib.Path(__file__).resolve().parents[2]

# What tools/analysis_db.sh configures for each.
BUILD_DIRS = {
    "host": "build/analysis",  # dev-debug with the Qt frontend
    "headless": "build/analysis-headless",  # no audio backend, no expat, no terminal UI
    "fuzz": "build/fuzz-asan-debug",  # libFuzzer targets; Clang only
    "ndk": "build/android-app",  # the Android app, arm64
}

# The first rule that matches a file names its configuration.
RULES = (
    ("tests/fuzz/*", "fuzz"),
    ("android/decoder_host_android.cpp", "ndk"),
    ("android/dsdneo_jni.cpp", "ndk"),
    ("android/main.cpp", "ndk"),
    ("src/dsp/simd_*_neon.cpp", "ndk"),
    ("src/platform/audio_aaudio.c", "ndk"),
    ("src/platform/audio_null.c", "headless"),
    ("tests/platform/test_platform_audio_null.c", "headless"),
    ("tests/runtime/test_runtime_rr_no_expat.c", "headless"),
)

WINDOWS = "needs the Windows SDK: cppcheck reads it and the MSVC build compiles it with /WX"
EXCEPTIONS = {
    "cmake/native_arch_probe.c": "a configure-time probe that no target compiles",
    "semgrep/dsd-neo.c": "a Semgrep rule fixture; it holds violations on purpose",
    "semgrep/dsd-neo.cpp": "a Semgrep rule fixture; it holds violations on purpose",
    "src/platform/audio_portaudio.c": "the Windows and macOS default backend: cppcheck reads it and those builds compile it",
    "src/platform/file_compat_win32.c": WINDOWS,
    "src/platform/posix_compat_win32.c": WINDOWS,
    "src/platform/sockets_win32.c": WINDOWS,
    "src/platform/threading_win32.c": WINDOWS,
    "src/platform/timing_win32.c": WINDOWS,
    "tests/core/test_bit_packing_decay.c": "its test expects the compiler to refuse it",
    "tests/test_support/win_crt_report.c": "needs the Windows CRT; the MSVC build compiles it with /WX",
    "tools/squelch_model_taps.cpp": "tools/squelch_model.py compiles it by itself",
}

# Tests the host configuration compiles only when an optional library is installed. A machine without it is told what it
# left out; with --require-optional, which CI passes, that fails like any other gap.
OPTIONAL_LIBRARIES = {
    "tests/engine/test_engine_airspy_forced_rate.cpp": "libairspy",
    "tests/io/test_io_airspy_signal_tap.cpp": "libairspy",
    "tests/platform/test_platform_audio_portaudio_recovery.c": "PortAudio",
    "tests/ui/test_ui_airspy_menu_shadow.cpp": "libairspy",
    "tests/ui/test_ui_airspy_symbol_clash.c": "libairspy",
}

# A shared source with Android-only code is analyzed in the NDK configuration too: the host's drops those lines.
ANDROID_CODE = re.compile(r"^[ \t]*#.*\b(?:__ANDROID__|__ANDROID_API__|__BIONIC__)\b", re.MULTILINE)
ALSO_NDK_TREES = ("src/", "android/")

# IWYU has no mapping for the NDK's libc++; GCC's analyzer is for C and cannot take Clang's or the NDK's options.
TOOL_CONFIGS = {
    "clang-tidy": ("host", "headless", "fuzz", "ndk"),
    "iwyu": ("host", "headless", "fuzz"),
    "gcc-fanalyzer": ("host", "headless"),
}


def tracked_units(root):
    names = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
                           check=True, stdout=subprocess.PIPE).stdout.decode("utf-8", "surrogateescape").split("\0")
    return sorted({n for n in names if n and compile_db.is_translation_unit(n) and not compile_db.is_vendored(n)
                   and not n.startswith("build/") and (root / n).is_file()})


def configs_of(root, rel):
    """The configurations that analyze @p rel; none for an exception."""
    if rel in EXCEPTIONS:
        return ()
    primary = next((config for pattern, config in RULES if fnmatch.fnmatchcase(rel, pattern)), "host")
    if primary == "ndk" or not rel.startswith(ALSO_NDK_TREES):
        return (primary,)
    text = (root / rel).read_text(encoding="utf-8", errors="replace")
    return (primary, "ndk") if ANDROID_CODE.search(text) else (primary,)


def eligible(tool, config, rel):
    if config not in TOOL_CONFIGS[tool]:
        return False
    return tool != "gcc-fanalyzer" or compile_db.is_c_translation_unit(rel)


def requested_units(root, files):
    """The tracked units of @p files, or every one. A deleted file, a header or a vendored one is none of them."""
    units = tracked_units(root)
    if not files:
        return units
    wanted = {pathlib.PurePosixPath(f).as_posix() for f in files}
    return [rel for rel in units if rel in wanted]


def note_left_out(tool, files, why):
    """One line that carries the runner's note marker, names included: it drops continuation lines."""
    if files:
        shown = ", ".join(files[:5]) + (f", and {len(files) - 5} more" if len(files) > 5 else "")
        print(f"{tool}: NOTE: {len(files)} file(s) were not analyzed, {why}: {shown}", file=sys.stderr)


def without_library(files, db):
    """Those of @p files whose optional library the build of @p db did not have."""
    return [rel for rel in files if rel in OPTIONAL_LIBRARIES and rel not in db.entries]


def cmd_select(args):
    units = [rel for rel in requested_units(args.root, args.files)
             if args.config in configs_of(args.root, rel) and eligible(args.tool, args.config, rel)]
    if args.compiled_by:
        db = compile_db.CompileDb(args.root / args.compiled_by / "compile_commands.json", args.root)
        note_left_out(args.tool, [rel for rel in units if rel not in db.entries], "this machine has no Qt 6")
        units = [rel for rel in units if rel in db.entries]
    elif args.build_dir:
        db = compile_db.CompileDb(args.root / args.build_dir / "compile_commands.json", args.root)
        absent = set(without_library(units, db))
        units = [rel for rel in units if rel not in absent]
    for rel in units:
        print(rel)
    return 0


def cmd_configs(args):
    needed = {config for rel in requested_units(args.root, args.files) for config in configs_of(args.root, rel)
              if eligible(args.tool, config, rel)}
    for config in BUILD_DIRS:
        if config in needed:
            print(config)
    return 0


def cmd_verify(args):
    build_dir = pathlib.Path(args.build_dir or BUILD_DIRS[args.config])
    db = compile_db.CompileDb(args.root / build_dir / "compile_commands.json", args.root)
    expected = [rel for rel in tracked_units(args.root) if args.config in configs_of(args.root, rel)]
    missing = [rel for rel in expected if rel not in db.entries]
    if not args.require_optional:
        absent = without_library(missing, db)
        libraries = " and ".join(sorted({OPTIONAL_LIBRARIES[rel] for rel in absent}))
        note_left_out("analysis-units", absent, f"{libraries} not installed")
        missing = [rel for rel in missing if rel not in absent]
    if missing:
        print(f"analysis-units: ERROR: {len(missing)} translation unit(s) belong to the '{args.config}' configuration "
              f"and {build_dir} does not compile them, so no analyzer would read them:", file=sys.stderr)
        for rel in missing:
            print(f"  {rel}", file=sys.stderr)
        print("Add the file to a target, or give it a rule or an exception in tools/analysis/units.py.", file=sys.stderr)
        return 1
    held = sum(rel in db.entries for rel in expected)
    print(f"analysis-units: {args.config}: {held} of {len(expected)} translation unit(s) in {build_dir}")
    return 0


def cmd_inventory(args):
    units = tracked_units(args.root)
    problems = [f"the exception {name} is not a tracked translation unit" for name in EXCEPTIONS if name not in units]
    problems += [f"the optional file {name} is not a tracked translation unit" for name in OPTIONAL_LIBRARIES
                 if name not in units]
    problems += [f"the rule {pattern} ({config}) matches no tracked translation unit" for pattern, config in RULES
                 if not any(fnmatch.fnmatchcase(rel, pattern) for rel in units)]
    for problem in problems:
        print(f"analysis-units: ERROR: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"analysis-units: {len(units)} translation unit(s), {len(EXCEPTIONS)} exception(s)")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=pathlib.Path, default=ROOT, help="the checkout (default: this script's)")
    commands = parser.add_subparsers(dest="command", required=True)
    select = commands.add_parser("select")
    select.add_argument("--tool", choices=TOOL_CONFIGS, required=True)
    select.add_argument("--config", choices=BUILD_DIRS, required=True)
    select.add_argument("--compiled-by", metavar="DIR", help="leave out, with a note, what DIR's database lacks")
    select.add_argument("--build-dir", help="leave out what an optional library this build lacks would compile")
    select.add_argument("files", nargs="*")
    select.set_defaults(run=cmd_select)
    configs = commands.add_parser("configs")
    configs.add_argument("--tool", choices=TOOL_CONFIGS, required=True)
    configs.add_argument("files", nargs="*")
    configs.set_defaults(run=cmd_configs)
    verify = commands.add_parser("verify")
    verify.add_argument("--config", choices=BUILD_DIRS, required=True)
    verify.add_argument("--build-dir")
    verify.add_argument("--require-optional", action="store_true", help="fail on a missing optional library too")
    verify.set_defaults(run=cmd_verify)
    commands.add_parser("inventory").set_defaults(run=cmd_inventory)
    args = parser.parse_args(argv)
    args.root = args.root.resolve()
    return args.run(args)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
