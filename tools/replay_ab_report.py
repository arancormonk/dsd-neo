#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Summarise a tools/replay_ab.sh run.

Repeats are matched blocks: every build replays the same realization of the
capture inside the same repeat. replay_ab.sh makes each repeat its own
realization by moving every event of the capture a different fraction of a
symbol later, and records how far in summary.tsv's last column, shift. Replay is
deterministic (issue #572), so identical repeats would be one draw of the
capture and pair to an interval far narrower than it supports; realizations
differ from each other by more than builds do, so the comparison is the
per-repeat difference, not the difference of the means. Before issue #572 the
repeats differed by run-to-run variation instead, and on the captures behind
issue #444 the within-build spread was large enough to reverse a blocked
comparison. The report names the distinct realizations, and says so when every
repeat replayed the same one (replay_ab.sh --no-realizations, a capture with no
events, or one whose events all sit at the end of the data): such an interval
shows only that replay is deterministic. A repeat whose shifted events landed
where an earlier repeat's did records that repeat's shift, so it is counted
once, and the report says when the repeats replayed fewer realizations than
there are repeats.

Digital runs report errors per decoded voice frame. A build that loses sync
decodes fewer frames and accrues fewer errors without being better, so the raw
total flatters exactly the regressions worth catching.

Analog runs (replay_ab.sh --metric analog) report each analog column the host
measured -- tone SNR, in-band ratio, clipped samples, audible and first-audible
time, RMS level, the first probe's level (dBFS, and dBc against a test tone),
and time to tone lock and the share of the audio the tone stayed locked for --
paired per repeat the same way, plus the received tone label each build settled
on. Probe levels are keyed by the probe's frequency, so builds that probed
different frequencies are never paired. A repeat whose host exited non-zero
(summary.tsv's rc column: a crash, a timeout, or a run the host rejected) or
warned that the front end left the monitor path (off_path: it delivered CQPSK
symbols, so the repeat measures the modulation auto-switch rather than the
build) is left out of every column and counted in a warning, even when the host
printed its metrics first. Columns no build measured are left out; a build that
has no value for a column another build measured gets an explicit NA row, and
the exit status is 1 when a build produced no usable analog measurement in any
repeat, since a report of the remaining builds would read like a clean result.

TETRA runs (replay_ab.sh --metric tetra --tetra-wanted MCC/MNC/CC) report what the decode itself produced, since a
TETRA receive chain is judged by the bursts it recovers rather than by voice-frame errors: BSCH identities of the
wanted network, of other well-formed networks and of lines that did not parse, accepted and rejected speech frames,
bursts whose AACH decoded, and the time to the first wanted BSCH (whole seconds from the capture's start), each paired
per repeat against the baseline. The wanted identity is the one the run was given, the same for every build; the
report never picks one by how often it occurs, and says so when another network outnumbers it. A run is complete only
when the replay printed its end-of-capture notice and exited zero: an incomplete run (an early stop, a failed reader, a
crash, a timeout) is left out of every column and named in a warning, while a complete run that decoded nothing keeps
its zero row. The exit status is 1 when a build completed no run.

A build from before replay printed that notice (origin/main before the TETRA receive chain, for one) completes no run
by that rule. Name it with --no-end-notice BUILD, once per such build, and its runs are judged by their exit status
alone: an early stop that still exits zero then counts as complete, so the report says so for that build. The flag is
refused for a build that printed the notice in any run, and every build not named still needs the notice.
"""

from __future__ import annotations

import argparse
import math
import statistics
import sys
from collections import Counter, defaultdict
from pathlib import Path

ANALOG_NUMERIC = ("tone_snr_db", "inband_db", "clip", "audible_ms", "first_audible_ms", "rms_dbfs", "probe_dbfs",
                  "probe_dbc", "tone_lock_ms", "tone_lock_pct")
ANALOG_LABELS = ("tone",)
TETRA_COUNTS = ("wanted_bsch", "other_bsch", "unknown_bsch", "tch_ok", "tch_bad", "aach_fec")
# A probe level means something only at the probe's frequency (probe_hz).
PROBE_COLUMNS = ("probe_dbfs", "probe_dbc")


def read_rows(path: Path) -> list[dict[str, str]]:
    """Read summary.tsv into one dict per run, keyed by the header's column names."""
    with path.open() as handle:
        header = handle.readline().rstrip("\n").split("\t")
        if header[:1] != ["variant"]:
            raise SystemExit(f"{path}: not a replay_ab summary (unexpected header)")
        rows = []
        for line in handle:
            parts = line.rstrip("\n").split("\t")
            if len(parts) >= 6:
                rows.append(dict(zip(header, parts, strict=False)))
    return rows


def load(path: Path) -> dict[int, dict[str, tuple[float, int, int]]]:
    """Read summary.tsv into {repeat: {build: (err_per_voice, errs, voice)}}."""
    by_rep: dict[int, dict[str, tuple[float, int, int]]] = defaultdict(dict)
    for row in read_rows(path):
        if row["errs"] == "NA" or int(row["voice"]) == 0:
            continue
        errs, voice = int(row["errs"]), int(row["voice"])
        by_rep[int(row["rep"])][row["variant"]] = (errs / voice, errs, voice)
    return by_rep


def parse_number(text: str | None) -> float | None:
    if text is None or text == "NA" or text == "":
        return None
    try:
        return float(text)
    except ValueError:
        return None


def run_flags(row: dict[str, str]) -> list[str]:
    """Why a repeat is not a usable measurement, if it is not: a non-zero exit status, or the host's warning that
    the front end left the monitor path. Summaries from before replay_ab.sh recorded either have neither column."""
    reasons = []
    if row.get("rc") not in (None, "", "NA", "0"):
        reasons.append("exit")
    if row.get("off_path") == "1":
        reasons.append("off_path")
    return reasons


def analog_key(name: str, row: dict[str, str]) -> str:
    """Column name, with the probe frequency appended to probe levels (probe_dbfs@12500.0)."""
    hz = row.get("probe_hz")
    if name in PROBE_COLUMNS and hz not in (None, "", "NA"):
        return f"{name}@{hz}"
    return name


def load_analog(rows: list[dict[str, str]]) -> dict[str, dict[int, dict[str, object]]]:
    """{column: {repeat: {build: value}}} for every analog column some run measured."""
    columns: dict[str, dict[int, dict[str, object]]] = {}
    for name in ANALOG_NUMERIC + ANALOG_LABELS:
        for row in rows:
            raw = row.get(name)
            value = parse_number(raw) if name in ANALOG_NUMERIC else (raw if raw not in (None, "", "NA") else None)
            if value is not None:
                by_rep = columns.setdefault(analog_key(name, row), defaultdict(dict))
                by_rep[int(row["rep"])][row["variant"]] = value
    return columns


def realizations_text(rows: list[dict[str, str]]) -> str:
    """The realizations the repeats replayed, from summary.tsv's shift column (input samples replay_ab.sh moved the
    capture's events by in each repeat), for the report's first line; empty for a summary written before it."""
    shifts = sorted({int(row["shift"]) for row in rows if row.get("shift", "").isdigit()})
    if not shifts:
        return ""
    if len(shifts) == 1:
        how = "the capture as recorded" if shifts[0] == 0 else f"events shifted {shifts[0]} input samples"
        return f"   realizations: 1 ({how})"
    return f"   realizations: {len(shifts)} (events shifted {shifts[0]} to {shifts[-1]} input samples)"


def realization_count(rows: list[dict[str, str]]) -> int:
    """How many distinct realizations of the capture the repeats replayed; 0 for a summary written before
    replay_ab.sh recorded the shift. A repeat whose shifted events landed where an earlier repeat's did records that
    repeat's shift, so it is not counted again."""
    return len({row["shift"] for row in rows if row.get("shift", "").isdigit()})


def print_realization_note(rows: list[dict[str, str]], reps: list[int]) -> None:
    """Warns when the repeats replayed fewer realizations than there are repeats: with one, a +/- 0.00 interval reads
    as a resolved difference, and with more, a realization several repeats replayed counts more than once."""
    count = realization_count(rows)
    if count == 1 and len(reps) > 1:
        print("\nnote: every repeat replayed the same realization of the capture (replay_ab.sh --no-realizations, a")
        print("capture with no events, or one whose events all sit at the end of the bytes replay reads), so the")
        print("repeats show only that replay is deterministic, and the interval says nothing about how the")
        print("difference holds across the capture's realizations. Compare across captures, or across")
        print("realizations of one whose events can move.")
    elif 1 < count < len(reps):
        print(f"\nnote: the {len(reps)} repeats replayed only {count} distinct realizations of the capture: some")
        print("repeats replayed the same event schedule as an earlier repeat (events at the end of the bytes")
        print("replay reads, or shifts that coincide), so a realization several repeats replayed counts more")
        print("than once in the interval.")


def interval_text(diffs: list[float]) -> str:
    """Mean of the per-repeat differences with its 95% interval. One pair gives a difference but says nothing about
    the repeat-to-repeat spread, so its interval is n/a rather than a zero width that would read as exact."""
    mean = statistics.fmean(diffs)
    if len(diffs) < 2:
        return f"{mean:+.2f} +/- n/a"
    half = 1.96 * statistics.stdev(diffs) / math.sqrt(len(diffs))
    return f"{mean:+.2f} +/- {half:.2f}"


def paired(by_rep: dict[int, dict[str, object]], build: str, baseline: str) -> tuple[str, str]:
    """Mean per-repeat difference from the baseline with a 95% interval, and how many repeats differ."""
    diffs = [by_rep[r][build] - by_rep[r][baseline] for r in sorted(by_rep)
             if build in by_rep[r] and baseline in by_rep[r]]
    if build == baseline or not diffs:
        return "-", "-"
    differ = sum(1 for d in diffs if abs(d) > 1e-9)
    return interval_text(diffs), f"{differ}/{len(diffs)}"


def analog_coverage(rows: list[dict[str, str]]) -> dict[str, set[int]]:
    """{build: usable repeats in which it measured any numeric analog column}. The host always prints audible_ms
    and clip, so an unflagged repeat without any is one whose ANALOG METRIC line never came (a build that is not an
    analog replay host); a flagged repeat is not usable whatever it printed."""
    covered: dict[str, set[int]] = {row["variant"]: set() for row in rows}
    for row in rows:
        if not run_flags(row) and any(parse_number(row.get(name)) is not None for name in ANALOG_NUMERIC):
            covered[row["variant"]].add(int(row["rep"]))
    return covered


def print_flagged(rows: list[dict[str, str]], builds: list[str], reps: list[int]) -> None:
    """Warns, per build, about the repeats run_flags() leaves out and why."""
    for build in builds:
        exits: Counter[str] = Counter()
        off_path = left_out = 0
        for row in rows:
            flags = run_flags(row) if row["variant"] == build else []
            left_out += 1 if flags else 0
            off_path += 1 if "off_path" in flags else 0
            if "exit" in flags:
                exits[row["rc"]] += 1
        if not left_out:
            continue
        why = []
        if exits:
            why.append(f"{sum(exits.values())} exited non-zero (status {', '.join(sorted(exits))})")
        if off_path:
            why.append(f"{off_path} ran off the monitor path (the host warned of CQPSK symbols)")
        print(f"\nwarning: {build}: {left_out} of {len(reps)} repeats left out of the report: {'; '.join(why)}. "
              "Read their logs.")


def probed_frequencies(rows: list[dict[str, str]]) -> dict[str, set[str]]:
    """{build: probe frequencies it reported}."""
    probed: dict[str, set[str]] = defaultdict(set)
    for row in rows:
        if row.get("probe_hz") not in (None, "", "NA"):
            probed[row["variant"]].add(row["probe_hz"])
    return probed


def print_analog_numeric(columns: dict[str, dict[int, dict[str, object]]], builds: list[str], reps: list[int],
                         baseline: str, probed: dict[str, set[str]]) -> None:
    print(f"{'metric':<22} {'build':<24} {'n':>5} {'mean':>9} {'median':>9} {'sd':>7}  {'paired vs baseline':>20}  "
          f"{'differ':>6}")
    for key, by_rep in columns.items():
        if key.split("@")[0] not in ANALOG_NUMERIC:
            continue
        for build in builds:
            vals = [by_rep[r][build] for r in reps if r in by_rep and build in by_rep[r]]
            count = f"{len(vals)}/{len(reps)}"
            if not vals:
                # A build that probed another frequency is reported under that one; anything else missing a
                # column some build measured is shown, not dropped.
                if "@" in key and probed.get(build) and key.split("@", 1)[1] not in probed[build]:
                    continue
                print(f"{key:<22} {build:<24} {count:>5} {'NA':>9} {'NA':>9} {'NA':>7}  {'-':>20}  {'-':>6}")
                continue
            sd = statistics.stdev(vals) if len(vals) > 1 else 0.0
            diff, differ = paired(by_rep, build, baseline)
            print(f"{key:<22} {build:<24} {count:>5} {statistics.fmean(vals):9.2f} {statistics.median(vals):9.2f} "
                  f"{sd:7.2f}  {diff:>20}  {differ:>6}")
    probe_freqs = sorted({key.split("@", 1)[1] for key in columns if "@" in key}, key=float)
    if len(probe_freqs) > 1:
        print(f"\nnote: builds probed different frequencies ({', '.join(probe_freqs)} Hz); probe levels are "
              "paired only at the same frequency.")


def print_analog_coverage(coverage: dict[str, set[int]], builds: list[str], reps: list[int]) -> int:
    """Warns about builds that measured nothing in some or all repeats; 1 when a build measured nothing at all."""
    status = 0
    for build in builds:
        have = len(coverage.get(build, ()))
        if have == 0:
            print(f"\nwarning: {build} produced no usable analog measurement in any of {len(reps)} repeats (it "
                  "crashed, timed out, left the monitor path, or is not an analog replay host); read its logs "
                  "before trusting this report.")
            status = 1
        elif have < len(reps):
            print(f"\nnote: {build} produced usable analog measurements in only {have} of {len(reps)} repeats; "
                  "paired columns use the repeats both builds measured.")
    return status


def print_analog_labels(columns: dict[str, dict[int, dict[str, object]]], builds: list[str], reps: list[int]) -> None:
    for name in ANALOG_LABELS:
        by_rep = columns.get(name)
        if not by_rep:
            continue
        # 11 columns hold the longest label, a DCS code's two spellings ("D023N/D047I").
        print(f"\n{'label':<22} {'build':<24} {'value':>11} {'agree':>7}")
        for build in builds:
            seen = [by_rep[r][build] for r in reps if r in by_rep and build in by_rep[r]]
            if not seen:
                print(f"{name:<22} {build:<24} {'NA':>11} {'0/' + str(len(reps)):>7}")
                continue
            # Most common label; a tie goes to the one seen in the earliest repeat.
            value = Counter(seen).most_common()[0][1]
            label = next(v for v in seen if seen.count(v) == value)
            print(f"{name:<22} {build:<24} {label:>11} {f'{value}/{len(reps)}':>7}")


def report_analog(rows: list[dict[str, str]], baseline_arg: str | None) -> int:
    if not load_analog(rows):
        raise SystemExit("no analog columns measured; was this run with replay_ab.sh --metric analog "
                         "and an analog replay host?")
    columns = load_analog([row for row in rows if not run_flags(row)])
    reps = sorted({int(row["rep"]) for row in rows})
    builds = list(dict.fromkeys(row["variant"] for row in rows))
    baseline = baseline_arg or builds[0]
    if baseline not in builds:
        raise SystemExit(f"baseline '{baseline}' not present; have: {', '.join(builds)}")

    print(f"repeats: {len(reps)}   baseline: {baseline}   metric: analog{realizations_text(rows)}\n")
    print_analog_numeric(columns, builds, reps, baseline, probed_frequencies(rows))
    print_analog_labels(columns, builds, reps)
    print_flagged(rows, builds, reps)
    status = print_analog_coverage(analog_coverage(rows), builds, reps)
    print_realization_note(rows, reps)

    print("\nPaired column is the mean per-repeat difference from the baseline with a 95%")
    print("interval; 'differ' counts the repeats where the two builds disagreed at all.")
    if realization_count(rows) > 1:
        print("Each repeat replayed a realization of the capture, the same one in every build,")
        print("so the interval spans the realizations.")
    print("Run the baseline against a copy of itself first: I/Q replay is deterministic")
    print("(issue #572), and both copies replay the same realization in a repeat, so that")
    print("control must read +0.00 +/- 0.00 with 0 differing repeats, and any spread is a")
    print("determinism regression to fix first.")
    print("The interval needs at least two paired repeats and reads n/a with one. Repeats that")
    print("exited non-zero or left the monitor path (the host warned of CQPSK symbols) are not")
    print("measurements of the build: they are left out of every column and counted in a")
    print("warning above.")
    print("Higher is better for tone_snr_db and inband_db, lower for clip, first_audible_ms")
    print("and tone_lock_ms, and lower for a probe that measures an interferer; whether")
    print("audible_ms, rms_dbfs or tone_lock_pct should move depends on the case (a capture")
    print("with no tone wants tone_lock_pct at 0). 'n' counts the repeats in which the")
    print("build measured that column.")
    return status


def tetra_complete(row: dict[str, str], no_notice: frozenset[str] = frozenset()) -> bool:
    """A TETRA run counts only when the replay printed its end-of-capture notice and exited zero; a run of a build in
    @no_notice (one from before the notice, --no-end-notice) only when it exited zero."""
    if run_flags(row):
        return False
    return row["variant"] in no_notice or row.get("completed") == "1"


def tetra_no_notice_builds(rows: list[dict[str, str]], builds: list[str], named: list[str]) -> frozenset[str]:
    """The builds --no-end-notice named, each checked to be in the summary and to have printed the notice in no run:
    the flag excuses a build that cannot print it, never one that can and did not."""
    for build in named:
        if build not in builds:
            raise SystemExit(f"--no-end-notice: build '{build}' not present; have: {', '.join(builds)}")
        noticed = sum(1 for row in rows if row["variant"] == build and row.get("completed") == "1")
        if noticed:
            raise SystemExit(f"--no-end-notice: {build} printed the end-of-capture notice in {noticed} run(s), so it "
                             "does not predate it; its runs without the notice are incomplete. Drop the flag for it.")
    return frozenset(named)


def load_tetra(rows: list[dict[str, str]],
               no_notice: frozenset[str] = frozenset()) -> dict[str, dict[int, dict[str, float]]]:
    """{column: {repeat: {build: value}}} over the complete runs, for every count and the acquisition time."""
    columns: dict[str, dict[int, dict[str, float]]] = {name: defaultdict(dict)
                                                      for name in TETRA_COUNTS + ("first_wanted_s",)}
    for row in rows:
        if not tetra_complete(row, no_notice):
            continue
        for name, by_rep in columns.items():
            value = parse_number(row.get(name))
            if value is not None:
                by_rep[int(row["rep"])][row["variant"]] = value
    return columns


def print_tetra_incomplete(rows: list[dict[str, str]], builds: list[str], no_notice: frozenset[str]) -> None:
    for build in builds:
        mine = [row for row in rows if row["variant"] == build]
        if build in no_notice:
            print(f"\nnote: {build}: judged by exit status alone (--no-end-notice): it predates the end-of-capture "
                  "notice, so a run that stopped early but exited zero counts as complete. Read its logs.")
        bad = [row for row in mine if not tetra_complete(row, no_notice)]
        if not bad:
            continue
        exited = sum(1 for row in bad if run_flags(row))
        without = 0 if build in no_notice else sum(1 for row in bad if row.get("completed") != "1")
        print(f"\nwarning: {build}: {len(bad)} of {len(mine)} runs incomplete and left out of the report "
              f"({without} without an end-of-capture notice, {exited} exited non-zero). Read their logs.")
        if build not in no_notice and not any(row.get("completed") == "1" for row in mine):
            print(f"If {build} is a build from before replay printed the notice, report it with --no-end-notice "
                  f"{build}.")


def print_tetra_dominance(rows: list[dict[str, str]], builds: list[str], no_notice: frozenset[str]) -> None:
    """Notes, never acts on, a build whose runs saw another network more often than the wanted one."""
    for build in builds:
        done = [row for row in rows if row["variant"] == build and tetra_complete(row, no_notice)]
        dominated = sum(1 for row in done if (parse_number(row.get("other_bsch")) or 0)
                        > (parse_number(row.get("wanted_bsch")) or 0))
        if dominated:
            print(f"\nnote: {build}: other identities outnumber the wanted one in {dominated} of {len(done)} runs. "
                  "The wanted identity is the one given to replay_ab.sh; nothing is re-labelled by frequency.")


def report_tetra(rows: list[dict[str, str]], baseline_arg: str | None, no_notice_arg: list[str] | None = None) -> int:
    if not rows or "wanted_bsch" not in rows[0]:
        raise SystemExit("no TETRA columns in the summary; was this run with replay_ab.sh --metric tetra "
                         "--tetra-wanted?")
    wanted = {row.get("wanted", "NA") for row in rows}
    if len(wanted) != 1:
        raise SystemExit("the summary mixes wanted identities (" + ", ".join(sorted(wanted)) + "); a comparison "
                         "takes one --tetra-wanted identity, fixed for every build")
    reps = sorted({int(row["rep"]) for row in rows})
    builds = list(dict.fromkeys(row["variant"] for row in rows))
    baseline = baseline_arg or builds[0]
    if baseline not in builds:
        raise SystemExit(f"baseline '{baseline}' not present; have: {', '.join(builds)}")
    no_notice = tetra_no_notice_builds(rows, builds, no_notice_arg or [])
    columns = load_tetra(rows, no_notice)

    print(f"repeats: {len(reps)}   baseline: {baseline}   metric: tetra   wanted {wanted.pop()}"
          f"{realizations_text(rows)}\n")
    print(f"{'metric':<22} {'build':<24} {'n':>5} {'mean':>9} {'median':>9} {'sd':>7}  {'paired vs baseline':>20}  "
          f"{'differ':>6}")
    for name, by_rep in columns.items():
        for build in builds:
            vals = [by_rep[r][build] for r in reps if r in by_rep and build in by_rep[r]]
            count = f"{len(vals)}/{len(reps)}"
            if not vals:
                print(f"{name:<22} {build:<24} {count:>5} {'NA':>9} {'NA':>9} {'NA':>7}  {'-':>20}  {'-':>6}")
                continue
            sd = statistics.stdev(vals) if len(vals) > 1 else 0.0
            diff, differ = paired(by_rep, build, baseline)
            print(f"{name:<22} {build:<24} {count:>5} {statistics.fmean(vals):9.2f} {statistics.median(vals):9.2f} "
                  f"{sd:7.2f}  {diff:>20}  {differ:>6}")
    status = 0
    for build in builds:
        done = sum(1 for row in rows if row["variant"] == build and tetra_complete(row, no_notice))
        total = sum(1 for row in rows if row["variant"] == build)
        print(f"{'completed':<22} {build:<24} {f'{done}/{total}':>5}")
        if not done:
            status = 1
    print_tetra_incomplete(rows, builds, no_notice)
    for build in builds:
        if not any(tetra_complete(row, no_notice) for row in rows if row["variant"] == build):
            print(f"\nwarning: {build} completed no run of {len(reps)}; its row above is empty, not a zero-decode "
                  "result. Read its logs before trusting this report.")
    print_tetra_dominance(rows, builds, no_notice)
    print_realization_note(rows, reps)

    print("\nPaired column is the mean per-repeat difference from the baseline with a 95% interval; 'differ' counts")
    print("the repeats where the two builds disagreed at all, and the interval needs at least two paired repeats.")
    print("Higher is better for the BSCH counts of the wanted identity, tch_ok and aach_fec, and lower for")
    print("tch_bad and first_wanted_s (whole seconds from the capture's start: one-second resolution). other_bsch")
    print("and unknown_bsch are not quality scores: they say what else was on the channel. 'n' counts the complete")
    print("runs that measured the column; 'completed' counts runs that printed the end-of-capture notice and exited")
    print("zero (exited zero, for a build named with --no-end-notice). A complete run that decoded nothing keeps its")
    print("zero row; an incomplete one is left out.")
    print("Run the baseline against a copy of itself first: that control must read +0.00 +/- 0.00.")
    return status


def digital_row(by_rep: dict[int, dict[str, tuple[float, int, int]]], reps: list[int], build: str,
                baseline: str) -> str:
    """One build's line of the digital report."""
    vals = [by_rep[r][build][0] for r in reps if build in by_rep[r]]
    voices = [by_rep[r][build][2] for r in reps if build in by_rep[r]]
    diffs = [by_rep[r][build][0] - by_rep[r][baseline][0]
             for r in reps if build in by_rep[r] and baseline in by_rep[r]]
    sd = statistics.stdev(vals) if len(vals) > 1 else 0.0
    if build != baseline and diffs:
        paired_text = interval_text(diffs)
        better = f"{sum(1 for d in diffs if d < 0)}/{len(diffs)}"
    else:
        paired_text, better = "-", "-"
    return (f"{build:>24}  {statistics.fmean(vals):9.2f} {statistics.median(vals):7.2f} {sd:6.2f}  "
            f"{statistics.fmean(voices):6.1f}  {paired_text:>20}  {better:>7}")


def report_digital(path: Path, baseline_arg: str | None) -> int:
    by_rep = load(path)
    if not by_rep:
        raise SystemExit(f"{path}: no usable rows")

    reps = sorted(by_rep)
    builds = sorted({b for row in by_rep.values() for b in row})
    baseline = baseline_arg or by_rep[reps[0]].keys().__iter__().__next__()
    if baseline not in builds:
        raise SystemExit(f"baseline '{baseline}' not present; have: {', '.join(builds)}")

    rows = read_rows(path)
    print(f"repeats: {len(reps)}   baseline: {baseline}{realizations_text(rows)}\n")
    print(f"{'build':>24}  {'err/voice':>9} {'median':>7} {'sd':>6}  {'voice':>6}  "
          f"{'paired vs baseline':>20}  {'better':>7}")
    for build in builds:
        print(digital_row(by_rep, reps, build, baseline))
    print_realization_note(rows, reps)

    print("\nPaired column is the mean per-repeat difference in errors per voice frame,")
    print("with a 95% interval (n/a with one paired repeat: the interval needs at least two")
    print("paired repeats).")
    if realization_count(rows) > 1:
        print("Each repeat replayed a realization of the capture, the same one in every build,")
        print("so the interval spans the realizations.")
    print("Negative beats the baseline; an interval spanning 0 means the run did not resolve")
    print("a difference. Watch the voice column too: a build that decodes noticeably fewer")
    print("frames is losing sync, whatever its error rate says.")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("summary", type=Path, help="summary.tsv written by tools/replay_ab.sh")
    parser.add_argument("--baseline", help="build to compare against (default: the first one seen)")
    parser.add_argument("--metric", choices=("auto", "digital", "analog", "tetra"), default="auto",
                        help="which columns to report (default: tetra when the summary has the TETRA columns, else "
                             "analog when any analog column was measured)")
    parser.add_argument("--no-end-notice", action="append", default=[], metavar="BUILD",
                        help="TETRA: BUILD (its name in the summary) is from before replay printed its end-of-capture "
                             "notice, so judge its runs by exit status alone; repeat for each such build. Refused for "
                             "a build that printed the notice in any run")
    args = parser.parse_args()

    metric = args.metric
    if metric == "auto":
        rows = read_rows(args.summary)
        if rows and "wanted_bsch" in rows[0]:
            metric = "tetra"
        else:
            metric = "analog" if load_analog(rows) else "digital"
    if args.no_end_notice and metric != "tetra":
        raise SystemExit("--no-end-notice only applies to the TETRA metric")
    if metric == "tetra":
        return report_tetra(read_rows(args.summary), args.baseline, args.no_end_notice)
    if metric == "analog":
        return report_analog(read_rows(args.summary), args.baseline)
    return report_digital(args.summary, args.baseline)


if __name__ == "__main__":
    sys.exit(main())
