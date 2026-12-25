#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Stdlib-only regressions for tools/replay_ab.sh --metric analog and tools/replay_ab_report.py.

The analog metrics come from the analog replay host's "ANALOG METRIC:" and "ANALOG PROBE:" lines. What has to hold
is the same as for the digital metrics: every build is compared with the baseline inside one repeat, never across
repeats, and a build compared with itself reports no difference.

Since replay is deterministic, replay_ab.sh replays each repeat as its own realization of the capture: a copy of the
sidecar with every event moved by a fraction of a symbol, the same copy for every build in that repeat.
ReplayAbRealizations holds the copies to that.

ReplayAbReport runs the report on canned summaries and needs only Python; ReplayAbAnalogMetric, ReplayAbDigitalMetric,
ReplayAbTetraMetric and ReplayAbRealizations also run replay_ab.sh. Name a class on the command line to run just that
one, as tests/CMakeLists.txt does.
"""

import json

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from typing import Optional
import unittest


ROOT = Path(os.environ.get("DSD_TEST_SOURCE_ROOT", Path(__file__).resolve().parents[2]))
REPORT = ROOT / "tools" / "replay_ab_report.py"
REPLAY_AB = ROOT / "tools" / "replay_ab.sh"
# The bash tests/CMakeLists.txt found when it registered the replay_ab.sh half.
BASH = os.environ.get("DSD_TEST_BASH", "bash")

COLUMNS = [
    "variant", "case", "rep", "errs", "voice", "sync",
    "tone_snr_db", "inband_db", "clip", "audible_ms", "first_audible_ms", "rms_dbfs",
    "probe_hz", "probe_dbfs", "probe_dbc", "tone", "tone_lock_ms", "tone_lock_pct", "rc", "off_path",
]
# What replay_ab.sh writes: COLUMNS and, last, the input samples it shifted the capture's events by in that repeat.
# The canned summaries below use COLUMNS, the layout of a summary written before the shift was recorded.
SUMMARY_COLUMNS = COLUMNS + ["shift"]
# replay_ab.sh --metric tetra appends these after shift.
TETRA_COLUMNS = ["wanted_bsch", "other_bsch", "unknown_bsch", "tch_ok", "tch_bad", "aach_fec", "first_wanted_s",
                 "completed", "samples", "wanted"]
TETRA_SUMMARY_COLUMNS = SUMMARY_COLUMNS + TETRA_COLUMNS


def summary_dicts(lines, columns=SUMMARY_COLUMNS):
    """The rows replay_ab.sh wrote to summary.tsv, each a dict by column: a row has every column."""
    return [dict(zip(columns, line.split("\t"), strict=True)) for line in lines]


def tetra_row(build, rep, wanted=0, other=0, unknown=0, ok=0, bad=0, aach=0, first="NA", completed="1",
              samples="468000", rc="0", ident="228/8889/0x01"):
    return [build, "cap.json-fast", str(rep), "NA", "0", "0"] + ["NA"] * 12 + [rc, "0", "0"] + [
        str(wanted), str(other), str(unknown), str(ok), str(bad), str(aach), first, completed, samples, ident]


def analog_row(build, rep, snr, inband="30.00", audible="1500.00", tone="NA", lock="NA", probe="NA",
               probe_hz="NA", probe_dbfs="NA", rc="0", off_path="0", lock_pct="NA"):
    return [build, "cap.json-fast", str(rep), "0", "0", "0", snr, inband, "0", audible, "0.00", "-36.00",
            probe_hz, probe_dbfs, probe, tone, lock, lock_pct, rc, off_path]


def missing_row(build, rep):
    """A repeat whose host printed no ANALOG METRIC line (here a timeout): every analog column is NA."""
    return [build, "cap.json-fast", str(rep), "NA", "0", "0"] + ["NA"] * (len(COLUMNS) - 8) + ["124", "0"]


def write_script(path, text):
    """An executable script with LF line endings whatever the platform's default."""
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    path.chmod(0o755)


def write_summary(path, rows, columns=COLUMNS):
    with open(path, "w", encoding="utf-8") as handle:
        handle.write("\t".join(columns) + "\n")
        for row in rows:
            handle.write("\t".join(row) + "\n")


def run(args, **kwargs):
    return subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kwargs)


def report(summary, *extra):
    return run([sys.executable, str(REPORT), str(summary), *extra])


def metric_line(output, metric, build):
    for line in output.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[0] == metric and fields[1] == build:
            return line
    raise AssertionError(f"no '{metric} {build}' line in:\n{output}")


class ReplayAbReport(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="replay-ab-report-")
        self.summary = Path(self.tmp) / "summary.tsv"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_analog_metrics_pair_within_each_repeat(self):
        # The repeats differ from each other by far more than the builds do, and the rows come in rotated order,
        # so only pairing by repeat recovers the +1.5 dB.
        rows = [
            analog_row("a", 1, "20.00"), analog_row("b", 1, "21.50"),
            analog_row("b", 2, "31.50"), analog_row("a", 2, "30.00"),
            analog_row("a", 3, "10.00"), analog_row("b", 3, "11.50"),
        ]
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("metric: analog", result.stdout)
        line = metric_line(result.stdout, "tone_snr_db", "b")
        self.assertIn("+1.50 +/- 0.00", line)
        self.assertTrue(line.rstrip().endswith("3/3"), line)
        self.assertIn(" - ", metric_line(result.stdout, "tone_snr_db", "a"))

    def test_a_vs_a_control_reports_no_difference(self):
        rows = []
        for rep, snr in enumerate(("25.10", "24.90", "25.40"), start=1):
            rows.append(analog_row("host.main", rep, snr, probe="-60.00", probe_hz="12500.0", probe_dbfs="-96.00"))
            rows.append(analog_row("host.copy", rep, snr, probe="-60.00", probe_hz="12500.0", probe_dbfs="-96.00"))
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "host.main")
        self.assertEqual(result.returncode, 0, result.stdout)
        for metric in ("tone_snr_db", "inband_db", "audible_ms", "rms_dbfs", "probe_dbfs@12500.0",
                       "probe_dbc@12500.0"):
            line = metric_line(result.stdout, metric, "host.copy")
            self.assertIn("+0.00 +/- 0.00", line)
            self.assertTrue(line.rstrip().endswith("0/3"), line)

    def test_tone_label_reports_modal_value_and_agreement(self):
        rows = [
            analog_row("a", 1, "20.00", tone="151.4", lock="310.00", lock_pct="90.00"),
            analog_row("b", 1, "20.00", tone="151.4", lock="290.00", lock_pct="92.50"),
            analog_row("a", 2, "20.00", tone="151.4", lock="320.00", lock_pct="88.00"),
            analog_row("b", 2, "20.00", tone="NA", lock="NA", lock_pct="0.00"),
            analog_row("a", 3, "20.00", tone="151.4", lock="300.00", lock_pct="91.00"),
            analog_row("b", 3, "20.00", tone="146.2", lock="280.00", lock_pct="93.50"),
        ]
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertRegex(metric_line(result.stdout, "tone", "a"), r"151\.4\s+3/3")
        self.assertRegex(metric_line(result.stdout, "tone", "b"), r"151\.4\s+1/3")
        # Only repeats both builds measured are paired: 290-310 and 280-300.
        self.assertIn("-20.00 +/- 0.00", metric_line(result.stdout, "tone_lock_ms", "b"))
        # The lock percentage is measured even in a repeat that never locked (0.00, not NA), so every repeat pairs:
        # +2.50, -88.00 and +2.50.
        lock_pct = metric_line(result.stdout, "tone_lock_pct", "b")
        self.assertRegex(lock_pct, r"\s3/3\s")
        self.assertIn("-27.67 +/- ", lock_pct)
        self.assertTrue(lock_pct.rstrip().endswith("3/3"), lock_pct)

    def test_unmeasured_analog_columns_are_left_out(self):
        rows = [analog_row("a", 1, "20.00"), analog_row("b", 1, "21.00")]
        write_summary(self.summary, rows)
        result = report(self.summary)
        self.assertEqual(result.returncode, 0, result.stdout)
        for metric in ("tone", "tone_lock_ms", "tone_lock_pct", "probe_dbc", "probe_dbfs"):
            self.assertNotRegex(result.stdout, rf"(?m)^{metric}[\s@]")
        self.assertRegex(result.stdout, r"(?m)^tone_snr_db\s")

    def test_probe_levels_pair_only_at_the_same_frequency(self):
        # A variant wrapper that probes 5 kHz first must not be scored against a baseline that probed 12.5 kHz,
        # and a probe on a real capture has a dBFS level even where dBc is NA.
        rows = []
        for rep in (1, 2):
            rows.append(analog_row("main", rep, "20.00", probe_hz="12500.0", probe_dbfs="-90.00"))
            rows.append(analog_row("same", rep, "20.00", probe_hz="12500.0", probe_dbfs="-88.00"))
            rows.append(analog_row("other", rep, "20.00", probe_hz="5000.0", probe_dbfs="-30.00"))
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "main")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("+2.00 +/- 0.00", metric_line(result.stdout, "probe_dbfs@12500.0", "same"))
        other = metric_line(result.stdout, "probe_dbfs@5000.0", "other")
        self.assertRegex(other, r"-30\.00\s+-30\.00\s+0\.00\s+-\s+-$")
        self.assertNotRegex(result.stdout, r"(?m)^probe_dbfs@12500\.0\s+other\s")
        self.assertNotRegex(result.stdout, r"(?m)^probe_dbc")
        self.assertIn("probed different frequencies (5000.0, 12500.0 Hz)", result.stdout)

    def test_build_without_any_analog_data_is_shown_and_fails_the_report(self):
        # A variant that crashed in every repeat must not vanish from the report and leave the baseline's rows
        # looking like a clean comparison.
        rows = []
        for rep, snr in enumerate(("25.10", "24.90", "25.40"), start=1):
            rows.append(analog_row("host.main", rep, snr))
            rows.append(missing_row("host.branch", rep))
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "host.main")
        self.assertEqual(result.returncode, 1, result.stdout)
        for metric in ("tone_snr_db", "inband_db", "audible_ms", "rms_dbfs"):
            self.assertRegex(metric_line(result.stdout, metric, "host.branch"), r"\s0/3\s+NA\s+NA\s+NA\s+-\s+-$")
        self.assertIn("warning: host.branch produced no usable analog measurement in any of 3 repeats",
                      result.stdout)
        self.assertIn("warning: host.branch: 3 of 3 repeats left out of the report: 3 exited non-zero (status 124)",
                      result.stdout)
        self.assertNotIn("warning: host.main", result.stdout)

    def test_partial_coverage_is_counted_and_paired_on_common_repeats(self):
        rows = [
            analog_row("a", 1, "20.00"), analog_row("b", 1, "21.00"),
            analog_row("a", 2, "30.00"), missing_row("b", 2),
            analog_row("a", 3, "10.00"), analog_row("b", 3, "11.00"),
        ]
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        line = metric_line(result.stdout, "tone_snr_db", "b")
        self.assertRegex(line, r"\s2/3\s")
        self.assertIn("+1.00 +/- 0.00", line)
        self.assertTrue(line.rstrip().endswith("2/2"), line)
        self.assertRegex(metric_line(result.stdout, "tone_snr_db", "a"), r"\s3/3\s")
        self.assertIn("note: b produced usable analog measurements in only 2 of 3 repeats", result.stdout)

    def test_repeats_that_exited_non_zero_or_left_the_monitor_path_are_not_paired(self):
        # The host prints its metrics from the stop hook, so a run that crashed afterwards, or one whose front end
        # delivered CQPSK symbols, still has numbers in every column. Paired as normal, b would read +39.50 here.
        rows = [
            analog_row("a", 1, "20.00"), analog_row("b", 1, "21.50"),
            analog_row("a", 2, "30.00"), analog_row("b", 2, "99.00", rc="139"),
            analog_row("a", 3, "10.00"), analog_row("b", 3, "70.00", off_path="1"),
        ]
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        line = metric_line(result.stdout, "tone_snr_db", "b")
        self.assertRegex(line, r"\s1/3\s+21\.50\s")
        # One usable pair is a difference but no interval.
        self.assertIn("+1.50 +/- n/a", line)
        self.assertTrue(line.rstrip().endswith("1/1"), line)
        self.assertIn("warning: b: 2 of 3 repeats left out of the report: 1 exited non-zero (status 139); 1 ran off "
                      "the monitor path", result.stdout)
        self.assertIn("note: b produced usable analog measurements in only 1 of 3 repeats", result.stdout)
        self.assertNotIn("warning: a:", result.stdout)

    def test_build_flagged_in_every_repeat_fails_the_report(self):
        rows = []
        for rep in (1, 2):
            rows.append(analog_row("host.main", rep, "25.00"))
            rows.append(analog_row("host.branch", rep, "25.00", rc="139"))
        write_summary(self.summary, rows)
        result = report(self.summary, "--baseline", "host.main")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertRegex(metric_line(result.stdout, "tone_snr_db", "host.branch"), r"\s0/2\s+NA\s")
        self.assertIn("warning: host.branch produced no usable analog measurement in any of 2 repeats",
                      result.stdout)

    def test_summary_without_run_status_columns_still_pairs(self):
        # summary.tsv files written before replay_ab.sh recorded rc and off_path.
        rows = [analog_row("a", 1, "20.00")[:-2], analog_row("b", 1, "21.00")[:-2]]
        write_summary(self.summary, rows, COLUMNS[:-2])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("+1.00 +/- n/a", metric_line(result.stdout, "tone_snr_db", "b"))
        self.assertNotIn("left out of the report", result.stdout)

    def test_digital_summary_still_reports_errors_per_voice_frame(self):
        rows = [
            ["before", "cap.json-fast", "1", "40", "20", "5"],
            ["after", "cap.json-fast", "1", "20", "20", "5"],
            ["before", "cap.json-fast", "2", "60", "30", "5"],
            ["after", "cap.json-fast", "2", "30", "30", "5"],
        ]
        write_summary(self.summary, rows, COLUMNS[:6])
        result = report(self.summary, "--baseline", "before")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("err/voice", result.stdout)
        self.assertIn("-1.00 +/- 0.00", result.stdout)

    def test_single_pair_has_no_interval(self):
        # One repeat cannot estimate the repeat-to-repeat spread, so neither report may print a zero-width interval
        # for it (two identical differences, as in the A-vs-A control, do give a real +/- 0.00).
        write_summary(self.summary, [analog_row("a", 1, "20.00"), analog_row("b", 1, "21.50")])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("+1.50 +/- n/a", metric_line(result.stdout, "tone_snr_db", "b"))
        self.assertIn("needs at least two paired repeats", " ".join(result.stdout.split()))

        digital = [["before", "cap.json-fast", "1", "40", "20", "5"], ["after", "cap.json-fast", "1", "20", "20", "5"]]
        write_summary(self.summary, digital, COLUMNS[:6])
        result = report(self.summary, "--baseline", "before")
        self.assertEqual(result.returncode, 0, result.stdout)
        after = [line for line in result.stdout.splitlines() if line.split()[:1] == ["after"]]
        self.assertEqual(len(after), 1, result.stdout)
        self.assertIn("-1.00 +/- n/a", after[0])
        self.assertIn("needs at least two paired repeats", " ".join(result.stdout.split()))

    def test_report_names_the_realizations_the_repeats_replayed(self):
        rows = []
        for rep, shift in ((1, "0"), (2, "214"), (3, "428")):
            rows.append(["before", "cap.json-fast", str(rep), "40", "20", "5", shift])
            rows.append(["after", "cap.json-fast", str(rep), "20", "20", "5", shift])
        write_summary(self.summary, rows, COLUMNS[:6] + ["shift"])
        result = report(self.summary, "--baseline", "before")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("realizations: 3 (events shifted 0 to 428 input samples)", result.stdout)
        self.assertIn("interval spans the realizations", " ".join(result.stdout.split()))
        self.assertNotIn("same realization of the capture", result.stdout)

        analog = []
        for rep, shift in ((1, "0"), (2, "214")):
            analog.append(analog_row("a", rep, "20.00") + [shift])
            analog.append(analog_row("b", rep, "21.00") + [shift])
        write_summary(self.summary, analog, SUMMARY_COLUMNS)
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("realizations: 2 (events shifted 0 to 214 input samples)", result.stdout)

    def test_one_realization_in_every_repeat_is_called_out(self):
        # --no-realizations, or a capture with no events: the repeats are identical replays, so the difference
        # reads +/- 0.00 whatever the capture would say about it, and the report must not let that pass for a
        # resolved difference.
        rows = []
        for rep in (1, 2, 3):
            rows.append(["before", "cap.json-fast", str(rep), "40", "20", "5", "0"])
            rows.append(["after", "cap.json-fast", str(rep), "20", "20", "5", "0"])
        write_summary(self.summary, rows, COLUMNS[:6] + ["shift"])
        result = report(self.summary, "--baseline", "before")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("-1.00 +/- 0.00", result.stdout)
        self.assertIn("realizations: 1 (the capture as recorded)", result.stdout)
        self.assertIn("note: every repeat replayed the same realization of the capture", result.stdout)
        self.assertNotIn("interval spans the realizations", " ".join(result.stdout.split()))

        analog = [analog_row(build, rep, "20.00") + ["0"] for rep in (1, 2) for build in ("a", "b")]
        write_summary(self.summary, analog, SUMMARY_COLUMNS)
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("note: every repeat replayed the same realization of the capture", result.stdout)

    def test_summary_without_a_shift_column_names_no_realizations(self):
        rows = [["before", "cap.json-fast", "1", "40", "20", "5"], ["after", "cap.json-fast", "1", "20", "20", "5"],
                ["before", "cap.json-fast", "2", "40", "20", "5"], ["after", "cap.json-fast", "2", "20", "20", "5"]]
        write_summary(self.summary, rows, COLUMNS[:6])
        result = report(self.summary, "--baseline", "before")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertNotIn("realization", result.stdout)

    def test_analog_request_without_analog_rows_fails(self):
        write_summary(self.summary, [["a", "cap.json-fast", "1", "4", "2", "1"]], COLUMNS[:6])
        result = report(self.summary, "--metric", "analog")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no analog", result.stdout)


    # TETRA metric (replay_ab.sh --metric tetra): canned summaries in the layout replay_ab.sh writes.
    def tetra_summary(self, rows):
        write_summary(self.summary, rows, TETRA_SUMMARY_COLUMNS)

    def test_tetra_report_compares_the_wanted_identity_per_repeat(self):
        self.tetra_summary([
            tetra_row("a", 1, wanted=10, ok=5, first="4"), tetra_row("b", 1, wanted=12, ok=6, first="3"),
            tetra_row("b", 2, wanted=22, ok=8, first="2"), tetra_row("a", 2, wanted=20, ok=7, first="5"),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("metric: tetra", result.stdout)
        self.assertIn("wanted 228/8889/0x01", result.stdout)
        self.assertIn("+2.00 +/- 0.00", metric_line(result.stdout, "wanted_bsch", "b"))
        self.assertIn("+1.00 +/- 0.00", metric_line(result.stdout, "tch_ok", "b"))
        self.assertIn("-2.00 +/- 1.96", metric_line(result.stdout, "first_wanted_s", "b"))
        self.assertIn("2/2", metric_line(result.stdout, "completed", "b"))

    def test_tetra_rejected_speech_is_not_counted_as_decoded(self):
        # Rejected TCH/FS bursts are their own column: a build that decodes the same bursts worse reads as fewer
        # tch_ok and more tch_bad, never as extra decodes.
        self.tetra_summary([
            tetra_row("a", 1, wanted=3, ok=9, bad=0), tetra_row("b", 1, wanted=3, ok=2, bad=7),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("-7.00", metric_line(result.stdout, "tch_ok", "b"))
        self.assertIn("+7.00", metric_line(result.stdout, "tch_bad", "b"))

    def test_tetra_zero_decode_completed_run_is_kept_and_is_not_incomplete(self):
        self.tetra_summary([
            tetra_row("a", 1, wanted=4, ok=3, first="2"),
            tetra_row("b", 1, wanted=0, ok=0, first="NA", samples="468000"),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("-4.00", metric_line(result.stdout, "wanted_bsch", "b"))
        self.assertIn("1/1", metric_line(result.stdout, "completed", "b"))
        self.assertIn("0/1", metric_line(result.stdout, "first_wanted_s", "b"))
        self.assertNotIn("warning:", result.stdout)

    def test_tetra_incomplete_run_is_left_out_and_named(self):
        # No end-of-capture notice: the replay stopped early or its reader failed. Whatever it printed before
        # stopping is not a measurement of the build, so it is counted as incomplete, not as a zero-decode run.
        self.tetra_summary([
            tetra_row("a", 1, wanted=4, ok=3), tetra_row("b", 1, wanted=1, ok=1, completed="0", samples="NA"),
            tetra_row("b", 2, wanted=4, ok=3), tetra_row("a", 2, wanted=4, ok=3),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("warning: b: 1 of 2 runs incomplete", result.stdout)
        self.assertIn("1/2", metric_line(result.stdout, "completed", "b"))
        self.assertIn("+0.00", metric_line(result.stdout, "wanted_bsch", "b"))

    def test_tetra_build_with_no_completed_run_fails_the_report(self):
        self.tetra_summary([
            tetra_row("a", 1, wanted=4, ok=3), tetra_row("b", 1, wanted=0, completed="0", samples="NA", rc="124"),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("b completed no run", result.stdout)

    def test_tetra_nonzero_exit_makes_a_run_incomplete_even_with_the_notice(self):
        self.tetra_summary([
            tetra_row("a", 1, wanted=4, ok=3), tetra_row("b", 1, wanted=4, ok=3, rc="139"),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("exited non-zero", result.stdout)

    def test_tetra_build_from_before_the_end_notice_is_judged_by_exit_status_when_named(self):
        # "before" is a build from before replay printed its end-of-capture notice: none of its runs has it. Unnamed,
        # it completes no run and the report fails with a hint; named with --no-end-notice, its runs that exited zero
        # pair with the new build's, one that exited non-zero is still left out, and the new build still needs the
        # notice.
        self.tetra_summary([
            tetra_row("before", 1, wanted=25, ok=24, bad=1, completed="0", samples="NA"),
            tetra_row("after", 1, wanted=25, ok=25),
            tetra_row("after", 2, wanted=25, ok=25),
            tetra_row("before", 2, wanted=24, ok=23, completed="0", samples="NA"),
            tetra_row("before", 3, wanted=3, completed="0", samples="NA", rc="139"),
            tetra_row("after", 3, wanted=25, ok=25),
            tetra_row("after", 4, wanted=2, ok=1, completed="0", samples="NA"),
            tetra_row("before", 4, wanted=25, ok=24, completed="0", samples="NA"),
        ])
        result = report(self.summary, "--baseline", "before")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("0/4", metric_line(result.stdout, "completed", "before"))
        self.assertIn("report it with --no-end-notice before", result.stdout)

        result = report(self.summary, "--baseline", "before", "--no-end-notice", "before")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("3/4", metric_line(result.stdout, "completed", "before"))
        self.assertIn("3/4", metric_line(result.stdout, "completed", "after"))
        self.assertIn("note: before: judged by exit status alone (--no-end-notice)", result.stdout)
        self.assertIn("warning: before: 1 of 4 runs incomplete and left out of the report (0 without an "
                      "end-of-capture notice, 1 exited non-zero)", result.stdout)
        self.assertIn("warning: after: 1 of 4 runs incomplete and left out of the report (1 without an "
                      "end-of-capture notice, 0 exited non-zero)", result.stdout)
        # Paired over repeats 1 and 2, where both completed: +0 and +1 wanted, +1 and +2 tch_ok.
        self.assertIn("+0.50", metric_line(result.stdout, "wanted_bsch", "after"))
        self.assertIn("+1.50", metric_line(result.stdout, "tch_ok", "after"))

    def test_tetra_no_end_notice_is_refused_for_a_build_that_printed_the_notice(self):
        self.tetra_summary([
            tetra_row("a", 1, wanted=4), tetra_row("b", 1, wanted=4, completed="0", samples="NA"),
            tetra_row("b", 2, wanted=4), tetra_row("a", 2, wanted=4),
        ])
        result = report(self.summary, "--baseline", "a", "--no-end-notice", "b")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("b printed the end-of-capture notice in 1 run(s)", result.stdout)
        result = report(self.summary, "--no-end-notice", "c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("build 'c' not present", result.stdout)
        write_summary(self.summary, [["a", "cap.json-fast", "1", "4", "2", "1"]], COLUMNS[:6])
        result = report(self.summary, "--no-end-notice", "a")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("only applies to the TETRA metric", result.stdout)

    def test_tetra_identity_dominance_is_never_used_to_pick_the_wanted_identity(self):
        # In build b another network outnumbers the wanted one. The wanted column stays the fixed identity's count,
        # the other network stays in other_bsch, and the report only notes the dominance.
        self.tetra_summary([
            tetra_row("a", 1, wanted=20, other=2), tetra_row("b", 1, wanted=3, other=30, unknown=4),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("-17.00", metric_line(result.stdout, "wanted_bsch", "b"))
        self.assertIn("+28.00", metric_line(result.stdout, "other_bsch", "b"))
        self.assertIn("note: b: other identities outnumber the wanted one in 1 of 1 runs", result.stdout)
        self.assertNotIn("note: a: other", result.stdout)
        line = metric_line(result.stdout, "unknown_bsch", "b")
        self.assertIn("4.00", line)

    def test_tetra_mixed_wanted_identities_are_refused(self):
        self.tetra_summary([
            tetra_row("a", 1, wanted=4), tetra_row("b", 1, wanted=4, ident="228/8889/0x02"),
        ])
        result = report(self.summary, "--baseline", "a")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("one --tetra-wanted identity", result.stdout)

    def test_tetra_auto_metric_needs_the_tetra_columns(self):
        write_summary(self.summary, [["a", "cap.json-fast", "1", "4", "2", "1"]], COLUMNS[:6])
        result = report(self.summary, "--metric", "tetra")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no TETRA columns", result.stdout)


FAKE_HOST = """#!/usr/bin/env bash
# Stands in for dsd-neo_test_analog_replay: its output depends only on its own name and on
# a per-variant flag, the way a wrapper script passes one to the real host.
# The received-tone fields follow the contract in tests/engine/analog_replay.c's file comment.
snr=25.00
tone=NA
lock=NA
pct=0.00
case "$*" in *--fake-boost*) snr=26.00 ;; esac
case "$*" in *--fake-tone*) tone=D023N/D047I lock=312.50 pct=87.50 ;; esac
echo "NOTICE: Total audio errors: 0"
echo "ANALOG METRIC: rate_hz=48000 total_ms=1500.00 captured_ms=1500.00 audible_ms=1480.00" \\
  "first_audible_ms=20.00 rms_dbfs=-36.00 peak_dbfs=-31.00 clip=0 inband_db=30.50 tone_hz=1000.00" \\
  "tone_dbfs=-36.00 tone_snr_db=$snr tone=$tone tone_lock_ms=$lock tone_lock_pct=$pct"
echo "ANALOG PROBE: hz=12500.0 dbfs=-100.00 dbc=-64.00"
echo "ANALOG PROBE: hz=5000.0 dbfs=-80.00 dbc=-44.00"
# The host's own warning text (tests/engine/analog_replay.c), which replay_ab.sh matches.
case "$*" in *--fake-off-path*)
  echo "analog replay: warning: the RTL front end delivered 35121 CQPSK symbols instead of monitor samples;" \\
    "total_ms counts them as samples, so it does not measure stream time" >&2 ;;
esac
# Crashes after the stop hook printed its metrics.
case "$*" in *--fake-crash*) exit 139 ;; esac
exit 0
"""


class ReplayAbAnalogMetric(unittest.TestCase):
    """Drives the real replay_ab.sh, so it needs bash and coreutils timeout. tests/CMakeLists.txt runs this class as
    its own test and registers it only where both are found, outside Windows (whose timeout.exe is not coreutils
    timeout, and whose bash is WSL or Git bash with their own path rules)."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="replay-ab-analog-"))
        self.capture = self.tmp / "capture.iq.json"
        self.capture.write_text("{}\n", encoding="utf-8")
        self.host = self.tmp / "host.main"
        write_script(self.host, FAKE_HOST)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def wrapper(self, name, flags):
        path = self.tmp / name
        write_script(path, f'#!/usr/bin/env bash\nexec "{self.host}" {flags} "$@"\n')
        return path

    def replay_ab(self, *args):
        return run([BASH, str(REPLAY_AB), "--capture", str(self.capture), "--mode", "-fA", "--rate", "fast", *args],
                   cwd=str(ROOT))

    def test_analog_columns_come_from_the_host_lines(self):
        boosted = self.wrapper("host.boost", "--fake-boost")
        out = self.tmp / "out"
        result = self.replay_ab("--metric", "analog", "--reps", "2", "--out", str(out), str(self.host), str(boosted))
        self.assertEqual(result.returncode, 0, result.stdout)
        lines = (out / "summary.tsv").read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines[0].split("\t"), SUMMARY_COLUMNS)
        rows = summary_dicts(lines[1:])
        self.assertEqual(len(rows), 4)
        by_variant = {(row["variant"], row["rep"]): row for row in rows}
        self.assertEqual(by_variant[("host.main", "1")]["tone_snr_db"], "25.00")
        self.assertEqual(by_variant[("host.boost", "2")]["tone_snr_db"], "26.00")
        for row in rows:
            self.assertEqual(row["inband_db"], "30.50")
            self.assertEqual(row["clip"], "0")
            self.assertEqual(row["audible_ms"], "1480.00")
            self.assertEqual(row["first_audible_ms"], "20.00")
            self.assertEqual(row["rms_dbfs"], "-36.00")
            # The first probe line, with its frequency, not the last one.
            self.assertEqual(row["probe_hz"], "12500.0")
            self.assertEqual(row["probe_dbfs"], "-100.00")
            self.assertEqual(row["probe_dbc"], "-64.00")
            self.assertEqual(row["tone"], "NA")
            self.assertEqual(row["tone_lock_ms"], "NA")
            self.assertEqual(row["tone_lock_pct"], "0.00")
            self.assertEqual(row["rc"], "0")
            self.assertEqual(row["off_path"], "0")
            # The capture has no events, so no repeat is shifted.
            self.assertEqual(row["shift"], "0")

        result = report(out / "summary.tsv", "--baseline", "host.main")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("+1.00 +/- 0.00", metric_line(result.stdout, "tone_snr_db", "host.boost"))

    def test_crashed_and_off_path_runs_are_recorded_and_left_out(self):
        # Both variants print a full ANALOG METRIC line in every repeat; only the exit status and the host's
        # warning say that none of it measures the build.
        crash = self.wrapper("host.crash", "--fake-crash --fake-boost")
        off_path = self.wrapper("host.offpath", "--fake-off-path --fake-boost")
        out = self.tmp / "out"
        result = self.replay_ab("--metric", "analog", "--reps", "2", "--out", str(out), str(self.host), str(crash),
                                str(off_path))
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("(exit 139)", result.stdout)
        self.assertIn("(off the monitor path)", result.stdout)
        lines = (out / "summary.tsv").read_text(encoding="utf-8").splitlines()
        rows = {(row["variant"], row["rep"]): row for row in summary_dicts(lines[1:])}
        for rep in ("1", "2"):
            self.assertEqual((rows[("host.main", rep)]["rc"], rows[("host.main", rep)]["off_path"]), ("0", "0"))
            self.assertEqual((rows[("host.crash", rep)]["rc"], rows[("host.crash", rep)]["off_path"]), ("139", "0"))
            self.assertEqual((rows[("host.offpath", rep)]["rc"], rows[("host.offpath", rep)]["off_path"]),
                             ("0", "1"))
            self.assertEqual(rows[("host.crash", rep)]["tone_snr_db"], "26.00")

        result = report(out / "summary.tsv", "--baseline", "host.main")
        self.assertEqual(result.returncode, 1, result.stdout)
        for build in ("host.crash", "host.offpath"):
            self.assertRegex(metric_line(result.stdout, "tone_snr_db", build), r"\s0/2\s+NA\s")
            self.assertIn(f"warning: {build} produced no usable analog measurement in any of 2 repeats",
                          result.stdout)
        self.assertIn("warning: host.crash: 2 of 2 repeats left out of the report: 2 exited non-zero (status 139)",
                      result.stdout)
        self.assertIn("warning: host.offpath: 2 of 2 repeats left out of the report: 2 ran off the monitor path",
                      result.stdout)

    def test_received_tone_fields_follow_the_host_contract(self):
        # tone= must not be confused with the host's tone_hz= (the expected test tone), and a detector's label and
        # lock time land in their own columns and in the report. A DCS label is both spellings of the code's
        # signal joined by a slash, one token that reaches the column and the report whole.
        toned = self.wrapper("host.tone", "--fake-tone")
        out = self.tmp / "out"
        result = self.replay_ab("--metric", "analog", "--reps", "2", "--out", str(out), str(self.host), str(toned))
        self.assertEqual(result.returncode, 0, result.stdout)
        lines = (out / "summary.tsv").read_text(encoding="utf-8").splitlines()
        rows = {(row["variant"], row["rep"]): row for row in summary_dicts(lines[1:])}
        self.assertEqual(rows[("host.tone", "1")]["tone"], "D023N/D047I")
        self.assertEqual(rows[("host.tone", "2")]["tone_lock_ms"], "312.50")
        self.assertEqual(rows[("host.main", "1")]["tone"], "NA")
        self.assertEqual(rows[("host.main", "2")]["tone_lock_ms"], "NA")
        self.assertEqual(rows[("host.tone", "1")]["tone_lock_pct"], "87.50")
        self.assertEqual(rows[("host.main", "1")]["tone_lock_pct"], "0.00")

        result = report(out / "summary.tsv", "--baseline", "host.main")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertRegex(metric_line(result.stdout, "tone", "host.tone"), r"\sD023N/D047I\s+2/2$")
        self.assertRegex(metric_line(result.stdout, "tone", "host.main"), r"NA\s+0/2")
        self.assertRegex(metric_line(result.stdout, "tone_lock_ms", "host.main"), r"\s0/2\s+NA")
        self.assertIn("+87.50 +/- 0.00", metric_line(result.stdout, "tone_lock_pct", "host.tone"))

    def test_builds_with_the_same_name_are_rejected(self):
        other = self.tmp / "other"
        other.mkdir()
        twin = other / "host.main"
        shutil.copy(self.host, twin)
        twin.chmod(0o755)
        result = self.replay_ab("--metric", "analog", "--reps", "1", "--out", str(self.tmp / "out"), str(self.host),
                                str(twin))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("same name", result.stdout)

    def test_unknown_metric_is_rejected(self):
        result = self.replay_ab("--metric", "loudness", "--out", str(self.tmp / "out"), str(self.host),
                                str(self.wrapper("host.copy", "")))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--metric", result.stdout)


FAKE_DIGITAL_HOST = """#!/usr/bin/env bash
# Stands in for dsd-neo in a digital replay: the startup notices a ProVoice or EDACS preset prints, then either
# four ProVoice frames (--fake-provoice), one of them conventional ProVoice as a PVCONVENTIONAL build prints it,
# three D-STAR superframes (--fake-dstar), one behind a header decoded from noise, whose callsigns print as raw
# bytes that are not UTF-8, with some of their -Z AMBE lines, DMR voice bursts of both slots among an idle burst, a
# Connect Plus activity update that names a "Group Voice" and the -Z lines of bursts the voice gate held (--fake-dmr),
# or two frames of a protocol that labels voice as "Voice".
echo "NOTICE: Decoding only ProVoice frames."
echo "NOTICE: EDACS Analog Voice Channels are Experimental."
case "$*" in
  *--fake-provoice*)
    echo "12:00:00 Sync: -PV     VOICE"
    echo " IMBE 965140CC8A0BFFB4BB7FC2 err = [0] [0]  7100"
    echo "12:00:00 Sync: +PV     VOICE"
    echo "12:00:00 Sync: -PV_C  TX: 172 RX: 5 ALL CALL  VOICE"
    echo "12:00:00 Sync: -PV     VOICE"
    echo "NOTICE: Total audio errors: 12"
    ;;
  *--fake-dstar*)
    printf '12:00:00 Sync: +DSTAR HEADER  RPT 2: \\xf1\\x9e~\\xa4 RPT 1: \\xc3( DST: CQCQCQ   SRC: \\xff\\xfe\\n'
    echo " AMBE F709018E901180 err = [0] [0] "
    echo " AMBE F7880B21882080 err = [1] [2] "
    echo "12:00:00 Sync: -DSTAR VOICE  "
    echo " AMBE F757D8434C3A80 err = [0] [0] "
    echo "12:00:00 Sync: +DSTAR VOICE  "
    echo "NOTICE: Total audio errors: 9"
    ;;
  *--fake-dmr*)
    printf '\033[33m Activity Update TS1: Group Voice; Hash: 7; TS2: Idle; Hash: 0;\033[0m\n'
    echo "12:00:00 Sync: +DMR   slot1  [slot2] | Color Code=04 | IDLE "
    echo "12:00:00 Sync: +DMR   slot1  [SLOT2] | Color Code=04 | VC1* (held)"
    echo " AMBE B15125B7843680 err = [0] [0] "
    echo "12:00:00 Sync: +DMR   slot1  [SLOT2] | Color Code=04 | VC2 (held)"
    echo "12:00:00 Sync: +DMR  [SLOT1]  slot2  | Color Code=04 | VC1* "
    echo "12:00:00 Sync: +DMR  [SLOT1]  slot2  | Color Code=04 | VC2 "
    echo "12:00:00 Sync: +DMR   slot1  [SLOT2] | Color Code=04 | VC6 "
    echo "12:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC* (held, frame 3) "
    echo "12:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC2 (held)"
    echo "NOTICE: Total audio errors: 7"
    ;;
  *)
    echo "12:00:00 Sync: +NXDN48 RTCH Voice"
    echo "12:00:00 Sync: +NXDN48 RTCH Voice"
    echo "NOTICE: Total audio errors: 4"
    ;;
esac
exit 0
"""


class ReplayAbDigitalMetric(unittest.TestCase):
    """The digital columns replay_ab.sh reads from a real run's log, driven through the real script. Needs bash and
    coreutils timeout, so tests/CMakeLists.txt registers it beside ReplayAbAnalogMetric (issue #588)."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="replay-ab-digital-"))
        self.capture = self.tmp / "capture.iq.json"
        self.capture.write_text("{}\n", encoding="utf-8")
        self.host = self.tmp / "host.main"
        write_script(self.host, FAKE_DIGITAL_HOST)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def rows(self, flags, env=None):
        wrapper = self.tmp / "host.variant"
        write_script(wrapper, f'#!/usr/bin/env bash\nexec "{self.host}" {flags} "$@"\n')
        out = self.tmp / "out"
        result = run([BASH, str(REPLAY_AB), "--capture", str(self.capture), "--mode", "-fp", "--rate", "fast",
                      "--reps", "1", "--out", str(out), str(self.host), str(wrapper)], cwd=str(ROOT), env=env)
        self.assertEqual(result.returncode, 0, result.stdout)
        lines = (out / "summary.tsv").read_text(encoding="utf-8").splitlines()
        return {row["variant"]: row for row in summary_dicts(lines[1:])}

    def test_provoice_voice_frames_are_counted_and_startup_notices_are_not(self):
        # ProVoice prints " VOICE" after its sync, trunked or conventional; the two startup notices that mention
        # "Voice" are not frames.
        rows = self.rows("--fake-provoice")
        self.assertEqual(rows["host.variant"]["voice"], "4")
        self.assertEqual(rows["host.variant"]["errs"], "12")
        self.assertEqual(rows["host.variant"]["sync"], "4")

    def test_dstar_superframes_are_counted_and_ambe_lines_are_not(self):
        # D-STAR prints nothing labelled "Voice": each sync line, voice or header, opens a superframe of 21 AMBE
        # voice frames (issue #599). The -Z AMBE lines are not counted, since DMR and NXDN print them too. The
        # header's raw callsign bytes make a UTF-8 grep treat the log as binary, and without -a it stops printing
        # lines at the first of them, so the frames after it would go uncounted.
        rows = self.rows("--fake-dstar", env={**os.environ, "LC_ALL": "C.UTF-8"})
        self.assertEqual(rows["host.variant"]["voice"], "3")
        self.assertEqual(rows["host.variant"]["errs"], "9")
        self.assertEqual(rows["host.variant"]["sync"], "3")

    def test_dmr_voice_bursts_are_counted_and_activity_updates_are_not(self):
        # DMR labels a voice burst "| VCn" (VC1* bootstrapped, VC* in MS mode) and never "Voice"; the CSBK activity
        # update that names a "Group Voice" on a timeslot is signalling, not a frame (issue #729). Under -Z a burst the
        # voice gate held prints a line marked "(held)": neither a voice burst nor a sync to count, as a run without -Z
        # prints none; the MS bootstrap's line, which it marks, still counts as it did (discussion #958).
        rows = self.rows("--fake-dmr")
        self.assertEqual(rows["host.variant"]["voice"], "4")
        self.assertEqual(rows["host.variant"]["sync"], "5")
        self.assertEqual(rows["host.variant"]["errs"], "7")

    def test_voice_lines_of_other_protocols_are_still_counted(self):
        rows = self.rows("")
        self.assertEqual(rows["host.main"]["voice"], "2")
        self.assertEqual(rows["host.variant"]["voice"], "2")
        self.assertEqual(rows["host.main"]["errs"], "4")


FAKE_REPLAY_HOST = """#!/usr/bin/env bash
# Stands in for dsd-neo: says which sidecar it was given to replay, so a test can see what each repeat replayed.
while [ $# -gt 0 ]; do
  if [ "$1" = --iq-replay ]; then
    echo "REPLAYED: $2"
  fi
  shift
done
echo "12:00:00 Sync: +NXDN48 RTCH Voice"
echo "NOTICE: Total audio errors: 1"
exit 0
"""

NO_EVENTS_WARNING = "the capture has no events: every repeat replays the same realization; compare it across captures"
# The no-events warning's verdict, which a capture whose shifted events all collapse onto one schedule gets too.
ONE_REALIZATION = "every repeat replays the same realization; compare it across captures"


def frequency_event(kind, offset, rate):
    return {"kind": kind, "byte_offset": offset, "center_frequency_hz": 467756250,
            "capture_center_frequency_hz": 467756250, "sample_rate_hz": rate, "reason": "frequency"}


def mute_event(offset, duration):
    return {"kind": "MUTE", "byte_offset": offset, "duration_bytes": duration, "reason": "retune_mute"}


def sidecar(sample_format, rate, data_file, data_bytes, events=None):
    """A sidecar with every field dsd-neo's replay requires, laid out as tests/fixtures/iq writes them."""
    retunes = sum(1 for event in events or () if event["kind"] == "RETUNE")
    meta = {
        "format": "dsd-neo-iq", "version": 1 if events is None else 2, "sample_format": sample_format, "iq_order": "IQ",
        "endianness": "none" if sample_format == "cu8" else "little", "capture_stage": "post_mute_pre_widen",
        "sample_rate_hz": rate, "center_frequency_hz": 467087500, "capture_center_frequency_hz": 467087500, "ppm": 0,
        "tuner_gain_tenth_db": 270, "rtl_dsp_bw_khz": 48, "base_decimation": rate // 48000, "post_downsample": 1,
        "demod_rate_hz": 48000, "offset_tuning_enabled": False, "fs4_shift_enabled": False,
        "combine_rotate_enabled": False, "muted_bytes_excluded": True, "contains_retunes": retunes > 0,
        "capture_retune_count": retunes, "source_backend": "rtl", "source_args": "fixture",
        "capture_started_utc": "2026-01-01T00:00:00Z", "data_file": data_file, "data_bytes": data_bytes,
        "capture_drops": 0, "capture_drop_blocks": 0, "input_ring_drops": 0, "notes": "scan of the caf\u00e9 site",
    }
    if events is not None:
        meta["events"] = events
    return meta


class ReplayAbRealizations(unittest.TestCase):
    """Replay is deterministic, so identical repeats of one capture are one draw of it, and a paired interval over
    them reports a precision the capture does not have. replay_ab.sh therefore replays repeat r from a copy of the
    sidecar whose every event is moved forward by s_r = floor((r-1) * P / reps) + (r-1) input samples, with P one
    2400-baud symbol at the capture's rate, so the shifts spread across a symbol. A shift after the first that lands
    on a whole multiple of the front end's total decimation moves up one sample, since such a shift hands every dwell
    the same output samples. Every build replays the same copy in a repeat. Drives the real script, so
    tests/CMakeLists.txt registers it beside ReplayAbAnalogMetric."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="replay-ab-realizations-"))
        (self.tmp / "caps").mkdir()
        self.capture = self.tmp / "caps" / "capture.iq.json"
        self.out = self.tmp / "out"
        self.builds = [self.tmp / "host.main", self.tmp / "host.copy"]
        for build in self.builds:
            write_script(build, FAKE_REPLAY_HOST)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def write_capture(self, meta, data_size=None):
        """Writes the sidecar and, unless it is already there, the data file it names, data_size bytes long (by
        default data_bytes): replay_ab.sh reads the data file's size, as replay does, to bound the shifted events."""
        with open(self.capture, "w", encoding="utf-8") as handle:
            json.dump(meta, handle, indent=2, ensure_ascii=False)
            handle.write("\n")
        data = meta.get("data_file")
        if isinstance(data, str) and data:
            path = Path(data) if os.path.isabs(data) else self.capture.parent / data
            if not path.exists():
                path.parent.mkdir(parents=True, exist_ok=True)
                with open(path, "wb") as handle:
                    handle.truncate(meta["data_bytes"] if data_size is None else data_size)
        return self.capture.read_bytes()

    def replay_ab(self, *args, capture=None, cwd=None):
        return run([BASH, str(REPLAY_AB), "--capture", str(capture or self.capture), "--mode", "-fi", "--rate", "fast",
                    "--out", str(self.out), *args, *(str(build) for build in self.builds)], cwd=str(cwd or ROOT))

    def summary_rows(self):
        lines = (self.out / "summary.tsv").read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines[0].split("\t"), SUMMARY_COLUMNS)
        return summary_dicts(lines[1:])

    def replayed(self, build, rep):
        log = (self.out / f"{build}__r{rep}.log").read_text(encoding="utf-8")
        return [line[len("REPLAYED: "):] for line in log.splitlines() if line.startswith("REPLAYED: ")]

    def realization(self, rep):
        with open(self.out / "realizations" / f"r{rep}.json", encoding="utf-8") as handle:
            return json.load(handle)

    def assert_realizations(self, original, shifts, offsets, data_file):
        """Repeat r replayed realizations/r<r>.json in every build, which is the original sidecar with an absolute
        data_file naming the file data_file names and each event's byte_offset replaced by offsets[r-1], and
        summary.tsv records shifts[r-1]."""
        rows = self.summary_rows()
        self.assertEqual(len(rows), 2 * len(shifts))
        for rep, (shift, rep_offsets) in enumerate(zip(shifts, offsets, strict=True), start=1):
            copy_path = str(self.out / "realizations" / f"r{rep}.json")
            for build in ("host.main", "host.copy"):
                self.assertEqual(self.replayed(build, rep), [copy_path])
            for row in rows:
                if row["rep"] == str(rep):
                    self.assertEqual(row["shift"], str(shift), row)
            copy = self.realization(rep)
            self.assertTrue(os.path.isabs(copy["data_file"]), copy["data_file"])
            self.assertEqual(os.path.realpath(copy["data_file"]), os.path.realpath(data_file))
            self.assertEqual([event["byte_offset"] for event in copy["events"]], rep_offsets)
            expected = json.loads(json.dumps(original))
            expected["data_file"] = copy["data_file"]
            for event, offset in zip(expected["events"], rep_offsets, strict=True):
                event["byte_offset"] = offset
            self.assertEqual(copy, expected)

    def test_each_repeat_replays_its_own_copy_with_the_events_shifted(self):
        # 48 kHz cu8: P = 20 samples, so four repeats shift by 0, 6, 12 and 18 samples, 2 bytes each. The event at
        # 3990 stops at data_bytes from the second repeat on, and one already there stays. The capture is given by
        # a path relative to the working directory, so data_file must resolve against the sidecar's own directory.
        events = [frequency_event("RETUNE", 1000, 48000), mute_event(1000, 200), frequency_event("RESET", 1000, 48000),
                  frequency_event("RETUNE", 3990, 48000), frequency_event("RESET", 4000, 48000)]
        original = sidecar("cu8", 48000, "capture.iq", 4000, events)
        before = self.write_capture(original)
        result = self.replay_ab("--reps", "4", capture="caps/capture.iq.json", cwd=self.tmp)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assert_realizations(original, [0, 6, 12, 18],
                                 [[1000, 1000, 1000, 3990, 4000], [1012, 1012, 1012, 4000, 4000],
                                  [1024, 1024, 1024, 4000, 4000], [1036, 1036, 1036, 4000, 4000]],
                                 str(self.tmp / "caps" / "capture.iq"))
        self.assertEqual(self.capture.read_bytes(), before)
        self.assertRegex(result.stdout, r"(?m)^  r2\s+host\.\w+\s+shift=6\s")
        self.assertIn("0 to 18 input samples", result.stdout)
        self.assertNotIn(NO_EVENTS_WARNING, result.stdout)

        result = report(self.out / "summary.tsv", "--baseline", "host.main")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("realizations: 4 (events shifted 0 to 18 input samples)", result.stdout)

    def test_cf32_events_move_eight_bytes_a_sample(self):
        # 1.536 Msps: P = 640 samples, so three repeats shift by 0, 214 and 428 samples, 8 bytes each in cf32. An
        # absolute data_file is kept as it is.
        data = str(self.tmp / "elsewhere" / "capture.cf32")
        events = [frequency_event("RETUNE", 8000, 1536000), mute_event(8000, 4096),
                  frequency_event("RESET", 78000, 1536000)]
        original = sidecar("cf32", 1536000, data, 80000, events)
        self.write_capture(original)
        result = self.replay_ab("--reps", "3")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assert_realizations(original, [0, 214, 428],
                                 [[8000, 8000, 78000], [9712, 9712, 79712], [11424, 11424, 80000]], data)
        self.assertEqual({self.realization(rep)["data_file"] for rep in (1, 2, 3)}, {data})

    def test_absolute_cu8_data_file_is_kept(self):
        # 48 kHz, three repeats: 0, 7 and 15 samples, 2 bytes each.
        data = str(self.tmp / "elsewhere" / "capture.iq")
        events = [frequency_event("RETUNE", 1000, 48000), mute_event(1000, 200), frequency_event("RESET", 1000, 48000)]
        original = sidecar("cu8", 48000, data, 4000, events)
        self.write_capture(original)
        result = self.replay_ab("--reps", "3")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assert_realizations(original, [0, 7, 15], [[1000] * 3, [1014] * 3, [1030] * 3], data)
        self.assertEqual({self.realization(rep)["data_file"] for rep in (1, 2, 3)}, {data})

    def test_a_shift_on_a_whole_multiple_of_the_decimation_moves_up_a_sample(self):
        # 1.536 Msps decimated to 48 kHz: D = 32 and P = 640. Of nine repeats, the fifth and the ninth would shift by
        # 288 and 576 samples, 9 and 18 whole decimations, which hand every dwell the same output samples only later,
        # so each moves up one sample. D is sample_rate_hz / demod_rate_hz, else base_decimation x post_downsample;
        # with neither it is 1, every shift is a multiple of it, and none moves.
        bumped = [0, 72, 144, 216, 289, 360, 432, 504, 577]
        unbumped = [0, 72, 144, 216, 288, 360, 432, 504, 576]
        cases = (("demod_rate_hz", (), bumped, True),
                 ("base_decimation x post_downsample", ("demod_rate_hz",), bumped, True),
                 ("neither", ("demod_rate_hz", "base_decimation", "post_downsample"), unbumped, False))
        for name, missing, shifts, says_decimation in cases:
            with self.subTest(name):
                shutil.rmtree(self.out, ignore_errors=True)
                original = sidecar("cu8", 1536000, "capture.iq", 400000, [frequency_event("RESET", 8000, 1536000)])
                for key in missing:
                    del original[key]
                self.write_capture(original)
                result = self.replay_ab("--reps", "9")
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assert_realizations(original, shifts, [[8000 + 2 * shift] for shift in shifts],
                                         str(self.tmp / "caps" / "capture.iq"))
                if says_decimation:
                    self.assertIn("multiple of the 32-sample decimation", result.stdout)
                else:
                    self.assertNotIn("decimation", result.stdout)

    def test_events_are_held_to_the_length_replay_reads(self):
        # Replay reads min(data_bytes, the data file's size) bytes, or the whole file when data_bytes is 0, rounded
        # down to whole samples (dsd_iq_replay_compute_effective_bytes()), and the shifted events are held to that.
        # The file here is 4001 bytes, 4000 of them whole cu8 samples. Repeat 1 keeps every offset as recorded;
        # repeat 2 moves each by 11 samples (22 bytes), and the event at 3990 stops at 4000.
        for name, data_bytes in (("data_bytes 0", 0), ("data_bytes past the file", 8000)):
            with self.subTest(name):
                shutil.rmtree(self.out, ignore_errors=True)
                (self.tmp / "caps" / "capture.iq").unlink(missing_ok=True)
                events = [frequency_event("RESET", 1000, 48000), frequency_event("RESET", 3990, 48000)]
                original = sidecar("cu8", 48000, "capture.iq", data_bytes, events)
                self.write_capture(original, data_size=4001)
                result = self.replay_ab("--reps", "2")
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assert_realizations(original, [0, 11], [[1000, 3990], [1022, 4000]],
                                         str(self.tmp / "caps" / "capture.iq"))

        # Replay refuses an event past that length, so no copy of such a sidecar is written.
        shutil.rmtree(self.out, ignore_errors=True)
        (self.tmp / "caps" / "capture.iq").unlink()
        self.write_capture(sidecar("cu8", 48000, "capture.iq", 0, [frequency_event("RESET", 4002, 48000)]),
                           data_size=4001)
        result = self.replay_ab("--reps", "2")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("events[0].byte_offset 4002 is past the 4000 bytes replay reads", result.stdout)
        self.assertFalse((self.out / "realizations").exists())
        self.assertEqual(list(self.out.glob("*.log")), [])

    def progress_lines(self, output, rep):
        return [line for line in output.splitlines() if line.startswith(f"  r{rep} ")]

    def test_events_all_at_the_end_make_every_repeat_one_realization(self):
        # Every event sits at the end of the 4000 bytes replay reads, where no shift moves it, so the three repeats'
        # copies hold one event schedule. The run is then one realization, warned of as a capture with no events
        # is, and neither the summary nor the report may count three.
        events = [frequency_event("RETUNE", 4000, 48000), frequency_event("RESET", 4000, 48000)]
        original = sidecar("cu8", 48000, "capture.iq", 4000, events)
        self.write_capture(original)
        result = self.replay_ab("--reps", "3")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(result.stdout.count(ONE_REALIZATION), 1, result.stdout)
        self.assertNotIn(NO_EVENTS_WARNING, result.stdout)
        self.assert_realizations(original, [0, 0, 0], [[4000, 4000]] * 3, str(self.tmp / "caps" / "capture.iq"))
        for line in self.progress_lines(result.stdout, 1):
            self.assertNotIn("same realization", line)
        for rep in (2, 3):
            lines = self.progress_lines(result.stdout, rep)
            self.assertEqual(len(lines), 2, result.stdout)
            for line in lines:
                self.assertRegex(line, r"\sshift=0\s.*\(same realization as r1\)$")

        result = report(self.out / "summary.tsv", "--baseline", "host.main")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("realizations: 1 (the capture as recorded)", result.stdout)
        self.assertIn("note: every repeat replayed the same realization of the capture", result.stdout)

    def test_repeats_whose_events_are_held_at_the_end_share_a_realization(self):
        # The events sit 10 bytes before the end of the 4000 replay reads. Three repeats at 48 kHz shift them by 0,
        # 7 and 15 samples, 0, 14 and 30 bytes, so repeats 2 and 3 both hold them at 4000: one realization between
        # them, recorded with repeat 2's shift, and two in the run, which the run and the report both say.
        events = [frequency_event("RETUNE", 3990, 48000), frequency_event("RESET", 3990, 48000)]
        original = sidecar("cu8", 48000, "capture.iq", 4000, events)
        self.write_capture(original)
        result = self.replay_ab("--reps", "3")
        self.assertEqual(result.returncode, 0, result.stdout)
        notice = " ".join(line for line in result.stdout.splitlines() if line.startswith("notice: "))
        self.assertIn("notice: 1 of 3 repeats replay the same event schedule as an earlier repeat", notice)
        self.assertEqual(result.stdout.count("so the run has 2 distinct realizations"), 1, result.stdout)
        # Two causes give a shared schedule, and the notice blames neither alone.
        self.assertIn("events at the end of the bytes replay reads, or shifts that coincide", notice)
        self.assertNotIn(ONE_REALIZATION, result.stdout)
        self.assert_realizations(original, [0, 7, 7], [[3990, 3990], [4000, 4000], [4000, 4000]],
                                 str(self.tmp / "caps" / "capture.iq"))
        for rep in (1, 2):
            for line in self.progress_lines(result.stdout, rep):
                self.assertNotIn("same realization", line)
        lines = self.progress_lines(result.stdout, 3)
        self.assertEqual(len(lines), 2, result.stdout)
        for line in lines:
            self.assertRegex(line, r"\sshift=7\s.*\(same realization as r2\)$")

        result = report(self.out / "summary.tsv", "--baseline", "host.main")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("realizations: 2 (events shifted 0 to 7 input samples)", result.stdout)
        self.assertIn("note: the 3 repeats replayed only 2 distinct realizations", " ".join(result.stdout.split()))
        self.assertNotIn("same realization of the capture", result.stdout)

    def test_one_repeat_says_it_runs_unshifted(self):
        self.write_capture(sidecar("cu8", 48000, "capture.iq", 4000, [frequency_event("RESET", 1000, 48000)]))
        result = self.replay_ab("--reps", "1")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("realizations: only repeat 1 runs, unshifted", result.stdout)
        self.assertNotIn("0 to 0", result.stdout)
        self.assertNotIn("moved", result.stdout)
        self.assertEqual({row["shift"] for row in self.summary_rows()}, {"0"})

    def test_paths_with_spaces(self):
        # A space in the capture's directory, in its name and in --out reaches the sidecar copies, the hosts and the
        # summary whole.
        (self.tmp / "my caps").mkdir()
        self.capture = self.tmp / "my caps" / "scan capture.iq.json"
        self.out = self.tmp / "ab out"
        original = sidecar("cu8", 48000, "scan capture.iq", 4000, [frequency_event("RESET", 1000, 48000)])
        self.write_capture(original)
        result = self.replay_ab("--reps", "2")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn(f"results: {self.out}", result.stdout)
        self.assert_realizations(original, [0, 11], [[1000], [1022]], str(self.tmp / "my caps" / "scan capture.iq"))
        self.assertEqual({row["case"] for row in self.summary_rows()}, {"scan capture.iq.json-fast"})

        shutil.rmtree(self.out)
        result = self.replay_ab("--reps", "2", "--no-realizations")
        self.assertEqual(result.returncode, 0, result.stdout)
        for rep in (1, 2):
            for build in ("host.main", "host.copy"):
                self.assertEqual(self.replayed(build, rep), [str(self.capture)])

    @unittest.skipUnless(hasattr(os, "symlink"), "needs symbolic links")
    def test_relative_data_file_resolves_as_replay_does_under_a_symlinked_directory(self):
        # Replay joins the sidecar's directory, as given, with a relative data_file, and the system then resolves
        # the path, following a symlinked directory before any "..". A copy that collapsed the ".." by itself would
        # name another file: here the decoy beside the link.
        real = self.tmp / "real" / "a" / "b"
        real.mkdir(parents=True)
        recorded = b"recorded".ljust(4000, b"\0")
        (self.tmp / "real" / "a" / "capture.iq").write_bytes(recorded)
        (self.tmp / "capture.iq").write_bytes(b"decoy".ljust(4000, b"\0"))
        os.symlink(real, self.tmp / "link")
        self.capture = self.tmp / "link" / "capture.iq.json"
        self.write_capture(sidecar("cu8", 48000, "../capture.iq", 4000, [frequency_event("RESET", 1000, 48000)]))
        result = self.replay_ab("--reps", "2")
        self.assertEqual(result.returncode, 0, result.stdout)
        for rep in (1, 2):
            data = self.realization(rep)["data_file"]
            self.assertTrue(os.path.isabs(data), data)
            self.assertEqual(Path(data).read_bytes(), recorded, data)

    def test_capture_without_events_warns_once_and_replays_as_recorded(self):
        for events in (None, []):
            with self.subTest(events=events):
                shutil.rmtree(self.out, ignore_errors=True)
                self.write_capture(sidecar("cu8", 48000, "capture.iq", 4000, events))
                result = self.replay_ab("--reps", "3")
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertEqual(result.stdout.count(NO_EVENTS_WARNING), 1, result.stdout)
                self.assertIn("realizations: none", result.stdout)
                self.assertFalse((self.out / "realizations").exists())
                for rep in (1, 2, 3):
                    for build in ("host.main", "host.copy"):
                        self.assertEqual(self.replayed(build, rep), [str(self.capture)])
                self.assertEqual({row["shift"] for row in self.summary_rows()}, {"0"})

    def test_no_realizations_replays_every_repeat_as_recorded(self):
        # The determinism control: identical repeats, which must pair to +0.00 +/- 0.00.
        self.write_capture(sidecar("cu8", 48000, "capture.iq", 4000, [frequency_event("RESET", 1000, 48000)]))
        result = self.replay_ab("--reps", "3", "--no-realizations")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("realizations: off", result.stdout)
        self.assertNotIn(NO_EVENTS_WARNING, result.stdout)
        self.assertFalse((self.out / "realizations").exists())
        for rep in (1, 2, 3):
            for build in ("host.main", "host.copy"):
                self.assertEqual(self.replayed(build, rep), [str(self.capture)])
        self.assertEqual({row["shift"] for row in self.summary_rows()}, {"0"})

    def test_unknown_sample_format_fails_before_any_replay(self):
        # The bytes a sample takes are known only for cu8 and cf32, the formats replay accepts.
        self.write_capture(sidecar("cs16", 48000, "capture.iq", 4000, [frequency_event("RESET", 1000, 48000)]))
        result = self.replay_ab("--reps", "2")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("sample_format 'cs16'", result.stdout)
        self.assertEqual(list(self.out.glob("*.log")), [])

        # --no-realizations needs no shift, so it still replays such a capture.
        result = self.replay_ab("--reps", "2", "--no-realizations")
        self.assertEqual(result.returncode, 0, result.stdout)


def tetra_host(log_text):
    """A fake dsd-neo that prints log_text (a replay log) and exits 0 (or the exit status named by a final
    "EXIT n" line)."""
    return ("#!/usr/bin/env bash\ncat <<'LOG_EOF'\n" + log_text + "LOG_EOF\n"
            "exit 0\n")


def bsch(stamp, mcc=228, mnc=8889, cc="0x01"):
    return (f"{stamp} Sync: -TETRA SB  [TETRA SB  rot=0 first12=001000000110][TETRA BSCH] MCC={mcc} MNC={mnc} "
            f"CC={cc} TN=3 FN=2 MN=23\n")


def tch(stamp, crc="ok", mismatches=0, bits=274):
    return (f"{stamp} Sync: -TETRA NDB  [TETRA NDB  NTS1  pol=1 rot=0  AACH 3/51/51]"
            f"[TETRA TCH/FS] CC=1  dec_bits={bits}  crc={crc}  mismatches={mismatches}\n")


def aach_only(stamp, text="0/9/9"):
    return f"{stamp} Sync: +TETRA NDB  [TETRA NDB  NTS2  pol=1 rot=0  AACH {text}][TETRA MAC raw] 124 bits: 00\n"


END = "IQ replay: end of capture after 468000 samples\n"


class ReplayAbTetraMetric(unittest.TestCase):
    """--metric tetra, driven through the real script with fake hosts whose logs follow what dsd-neo prints under
    -fT -Z. TZ is pinned to UTC, so the decode clock's stamps (the capture's start time, local) are known: a capture
    whose sidecar has no usable start reads from 2000-01-01T00:00:00Z, stamp 00:00:00. Needs bash and coreutils
    timeout, so tests/CMakeLists.txt registers it beside the other script halves."""

    WANTED = "228/8889/0x01"

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="replay-ab-tetra-"))
        self.capture = self.tmp / "capture.iq.json"
        self.capture.write_text("{}\n", encoding="utf-8")
        self.env = {**os.environ, "TZ": "UTC"}

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def replay_ab(self, logs, *extra, capture=None, wanted: Optional[str] = WANTED, reps="1"):
        builds = []
        for name, text in logs.items():
            path = self.tmp / name
            write_script(path, tetra_host(text))
            builds.append(str(path))
        args = [BASH, str(REPLAY_AB), "--capture", str(capture or self.capture), "--mode", "-fT -Z", "--rate", "fast",
                "--reps", reps, "--metric", "tetra", "--out", str(self.tmp / "out")]
        if wanted:
            args += ["--tetra-wanted", wanted]
        return run(args + list(extra) + builds, cwd=str(ROOT), env=self.env)

    def rows(self):
        lines = (self.tmp / "out" / "summary.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        self.assertEqual(header, TETRA_SUMMARY_COLUMNS)
        return {(row["variant"], row["rep"]): row for row in summary_dicts(lines[1:], header)}

    def test_accepted_log_is_counted_by_class(self):
        log = (bsch("00:00:03") + bsch("00:00:04") + bsch("00:00:04", mcc=250, mnc=13, cc="0x2c")
               + tch("00:00:05") + tch("00:00:05", mismatches=28) + aach_only("00:00:06") + aach_only("00:00:06", "?")
               + "[TETRA BSCH] scrambling seed=0x3922b907\n" + END)
        result = self.replay_ab({"host.a": log, "host.b": log})
        self.assertEqual(result.returncode, 0, result.stdout)
        row = self.rows()[("host.a", "1")]
        self.assertEqual([row[k] for k in TETRA_COLUMNS],
                         ["2", "1", "0", "2", "0", "3", "3", "1", "468000", self.WANTED])

    def test_rejected_speech_is_not_accepted(self):
        # Accepted needs crc=ok and mismatches <= 28 (TETRA_TCH_MAX_MISMATCH) over the 274 decoded bits; a bad CRC, a
        # 29th mismatch, another bit count and a line that does not parse are all rejected.
        log = (tch("00:00:01", crc="bad") + tch("00:00:01", mismatches=29) + tch("00:00:01", bits=137)
               + "00:00:01 Sync: -TETRA NDB  [TETRA TCH/FS] garbled\n" + tch("00:00:02") + END)
        result = self.replay_ab({"host.a": log, "host.b": log})
        self.assertEqual(result.returncode, 0, result.stdout)
        row = self.rows()[("host.a", "1")]
        self.assertEqual((row["tch_ok"], row["tch_bad"]), ("1", "4"))

    def test_mismatch_limit_matches_the_decoder(self):
        source = (ROOT / "src" / "protocol" / "tetra" / "tetra.c").read_text(encoding="utf-8")
        self.assertRegex(source, r"#define TETRA_TCH_MAX_MISMATCH\s+28\b")

    def test_empty_completed_log_keeps_its_zero_row(self):
        result = self.replay_ab({"host.a": END, "host.b": END})
        self.assertEqual(result.returncode, 0, result.stdout)
        row = self.rows()[("host.a", "1")]
        self.assertEqual([row[k] for k in TETRA_COLUMNS],
                         ["0", "0", "0", "0", "0", "0", "NA", "1", "468000", self.WANTED])

    def test_run_without_the_end_notice_is_incomplete_not_empty(self):
        log = bsch("00:00:03") + tch("00:00:04")
        result = self.replay_ab({"host.a": END, "host.b": log})
        self.assertEqual(result.returncode, 0, result.stdout)
        row = self.rows()[("host.b", "1")]
        self.assertEqual((row["wanted_bsch"], row["tch_ok"], row["completed"], row["samples"]), ("1", "1", "0", "NA"))
        self.assertIn("incomplete", result.stdout)

    def test_end_notice_glued_to_another_line_still_completes(self):
        log = bsch("00:00:03") + "[TETRA SYSINFO] CC=1 carrier=1068" + END + "soft stopping...\n"
        result = self.replay_ab({"host.a": log, "host.b": log})
        self.assertEqual(result.returncode, 0, result.stdout)
        row = self.rows()[("host.a", "1")]
        self.assertEqual((row["completed"], row["samples"], row["aach_fec"]), ("1", "468000", "0"))

    def test_identity_dominance_is_not_promoted(self):
        # Another network outnumbers the wanted one in b. wanted stays the fixed identity's count; the other network
        # is other_bsch, and a BSCH line whose identity does not parse is unknown_bsch, never merged into either.
        a = bsch("00:00:02") * 3 + bsch("00:00:03", mcc=250, mnc=13, cc="0x2c") + END
        b = (bsch("00:00:02") + bsch("00:00:03", mcc=250, mnc=13, cc="0x2c") * 4
             + "00:00:04 Sync: -TETRA SB  [TETRA BSCH] MCC=999 MNC=xx CC=0x01 TN=1\n" + END)
        result = self.replay_ab({"host.a": a, "host.b": b})
        self.assertEqual(result.returncode, 0, result.stdout)
        rows = self.rows()
        self.assertEqual([rows[("host.a", "1")][k] for k in ("wanted_bsch", "other_bsch", "unknown_bsch")],
                         ["3", "1", "0"])
        self.assertEqual([rows[("host.b", "1")][k] for k in ("wanted_bsch", "other_bsch", "unknown_bsch")],
                         ["1", "4", "1"])

    def test_wanted_cc_may_be_given_in_decimal(self):
        log = bsch("00:00:02", cc="0x2c") + END
        result = self.replay_ab({"host.a": log, "host.b": log}, wanted="228/8889/44")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.rows()[("host.a", "1")]["wanted"], "228/8889/0x2c")
        self.assertEqual(self.rows()[("host.a", "1")]["wanted_bsch"], "1")

    def test_first_wanted_is_measured_from_the_capture_start(self):
        # The first decoded line is stamped :03 and an unwanted identity precedes the wanted one; the wanted BSCH is
        # first seen in the second :07 stamp's burst. 1-second resolution: the stamp is the decode clock's HH:MM:SS.
        log = (bsch("00:00:03", mcc=250, mnc=13, cc="0x2c") + aach_only("00:00:05") + bsch("00:00:07")
               + bsch("00:00:09") + END)
        result = self.replay_ab({"host.a": log, "host.b": log})
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.rows()[("host.a", "1")]["first_wanted_s"], "7")

    def test_first_wanted_uses_the_sidecars_start_time(self):
        # The decode clock starts at capture_started_utc, so a stamp of 10:20:37 on a capture that started at
        # 10:20:30Z is 7 s in.
        self.capture.write_text(json.dumps({"capture_started_utc": "2026-03-04T10:20:30Z"}) + "\n", encoding="utf-8")
        log = bsch("10:20:37") + END
        result = self.replay_ab({"host.a": log, "host.b": log})
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.rows()[("host.a", "1")]["first_wanted_s"], "7")

    def test_first_wanted_wraps_midnight(self):
        self.capture.write_text(json.dumps({"capture_started_utc": "2026-03-04T23:59:58Z"}) + "\n", encoding="utf-8")
        log = bsch("00:00:03") + END
        result = self.replay_ab({"host.a": log, "host.b": log})
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.rows()[("host.a", "1")]["first_wanted_s"], "5")

    def test_wav_capture_is_one_realization_and_the_cu8_sidecar_is_unchanged(self):
        # Every container replay reads as a WAV (dsd_iq_wav_sniff()): RIFF, and RF64 and BW64 with their 64-bit sizes
        # (0xFFFFFFFF in the RIFF size), which used to be parsed as a JSON sidecar.
        for head in (b"RIFF\x24\x00\x00\x00WAVEfmt ", b"RF64\xff\xff\xff\xffWAVEds64",
                     b"BW64\xff\xff\xff\xffWAVEds64"):
            with self.subTest(container=head[:4].decode()):
                shutil.rmtree(self.tmp / "out", ignore_errors=True)
                wav = self.tmp / "tetra_426700000Hz.wav"
                wav.write_bytes(head)
                log = bsch("00:00:02") + END
                result = self.replay_ab({"host.a": log, "host.b": log}, capture=wav, reps="3")
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("WAV capture", result.stdout)
                self.assertFalse((self.tmp / "out" / "realizations").exists())
                rows = self.rows()
                self.assertEqual({row["shift"] for row in rows.values()}, {"0"})
                self.assertEqual(len(rows), 6)

    def test_sidecar_whose_data_file_is_a_wav_is_a_wav_capture(self):
        # Replay reads such a sidecar's WAV and ignores its other fields (replay_data_file_decides()): the decode clock
        # starts at the WAV's start time, here 10:20:30Z from its name, not at the sidecar's capture_started_utc, and
        # the sidecar's events never move, so every repeat is one realization. --iq-info on the sidecar names the
        # WAV's start; the fake host prints it only when asked about that sidecar. A stamp of 10:20:37 is 7 s in.
        wav = self.tmp / "rec_20260304_102030Z_426700000Hz.wav"
        wav.write_bytes(b"RIFF\x24\x00\x00\x00WAVEfmt ")
        sidecar = self.tmp / "rec.iq.json"
        sidecar.write_text(json.dumps({
            "sample_format": "cu8", "sample_rate_hz": 72000, "data_file": wav.name, "data_bytes": 0,
            "capture_started_utc": "2026-01-01T00:00:00Z",
            "events": [{"kind": "RETUNE", "byte_offset": 4, "center_frequency_hz": 426700000}],
        }) + "\n", encoding="utf-8")
        log = bsch("10:20:37") + END
        info = ("if [ \"$1\" = --iq-info ]; then\n"
                f"  [ \"$2\" = '{sidecar}' ] && echo '  Start time:          2026-03-04T10:20:30Z (file name)'\n"
                "  exit 0\nfi\n")
        builds = []
        for name in ("host.a", "host.b"):
            path = self.tmp / name
            write_script(path, "#!/usr/bin/env bash\n" + info + "cat <<'LOG_EOF'\n" + log + "LOG_EOF\nexit 0\n")
            builds.append(str(path))
        result = run([BASH, str(REPLAY_AB), "--capture", str(sidecar), "--mode", "-fT -Z", "--rate", "fast", "--reps",
                      "3", "--metric", "tetra", "--tetra-wanted", self.WANTED, "--out", str(self.tmp / "out")]
                     + builds, cwd=str(ROOT), env=self.env)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("data_file is a WAV", result.stdout)
        self.assertFalse((self.tmp / "out" / "realizations").exists())
        rows = self.rows()
        self.assertEqual(len(rows), 6)
        self.assertEqual({row["shift"] for row in rows.values()}, {"0"})
        self.assertEqual({row["first_wanted_s"] for row in rows.values()}, {"7"})

    def test_wav_capture_without_a_start_time_reads_from_the_floor(self):
        wav = self.tmp / "tetra.wav"
        wav.write_bytes(b"RIFF\x24\x00\x00\x00WAVEfmt ")
        log = bsch("00:00:04") + END
        result = self.replay_ab({"host.a": log, "host.b": log}, capture=wav)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.rows()[("host.a", "1")]["first_wanted_s"], "4")

    def test_tetra_metric_requires_the_wanted_identity(self):
        result = self.replay_ab({"host.a": END, "host.b": END}, wanted=None)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--metric tetra needs --tetra-wanted", result.stdout)

    def test_wanted_identity_must_be_well_formed_and_tetra_only(self):
        for bad in ("228/8889", "228/8889/64", "1024/1/1", "a/b/c", "228/8889/0x1g"):
            result = self.replay_ab({"host.a": END, "host.b": END}, wanted=bad)
            self.assertNotEqual(result.returncode, 0, bad)
            self.assertIn("--tetra-wanted", result.stdout)
        result = run([BASH, str(REPLAY_AB), "--capture", str(self.capture), "--mode", "-fi", "--tetra-wanted",
                      self.WANTED, str(self.tmp / "x"), str(self.tmp / "y")], cwd=str(ROOT), env=self.env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--tetra-wanted only applies to --metric tetra", result.stdout)

    def test_report_reads_the_script_summary(self):
        a = bsch("00:00:03") + tch("00:00:04") + END
        b = bsch("00:00:02") * 2 + tch("00:00:04") + tch("00:00:04") + END
        result = self.replay_ab({"host.a": a, "host.b": b}, reps="2")
        self.assertEqual(result.returncode, 0, result.stdout)
        out = report(self.tmp / "out" / "summary.tsv", "--baseline", "host.a")
        self.assertEqual(out.returncode, 0, out.stdout)
        self.assertIn("metric: tetra", out.stdout)
        self.assertIn("+1.00 +/- 0.00", metric_line(out.stdout, "wanted_bsch", "host.b"))

    def test_non_tetra_summary_header_is_unchanged(self):
        host = self.tmp / "host.main"
        write_script(host, FAKE_DIGITAL_HOST)
        other = self.tmp / "host.other"
        write_script(other, FAKE_DIGITAL_HOST)
        result = run([BASH, str(REPLAY_AB), "--capture", str(self.capture), "--mode", "-fp", "--rate", "fast",
                      "--reps", "1", "--out", str(self.tmp / "out2"), str(host), str(other)], cwd=str(ROOT))
        self.assertEqual(result.returncode, 0, result.stdout)
        header = (self.tmp / "out2" / "summary.tsv").read_text(encoding="utf-8").splitlines()[0].split("\t")
        self.assertEqual(header, SUMMARY_COLUMNS)


if __name__ == "__main__":
    unittest.main()
