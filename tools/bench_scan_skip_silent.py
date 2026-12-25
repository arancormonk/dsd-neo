# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

"""Manual benchmark of the scan skip-silent setting against a paced loopback rtl_tcp scene.

The scene is --silent channels that carry receiver noise only and three active channels on finite call schedules:
NFM voice (a 1 kHz tone at 1.5 kHz deviation), a simplex DMR burst train (MS voice bursts, 27.5 ms every 60 ms) and
P25 Phase 1 C4FM voice. Each active channel makes a 4 s call every 20 s, a third of that period after the previous
channel's, and is silent between calls; --jitter moves each call's start by up to that many seconds either way, so a
scan's rotation cannot lock onto the schedule's period, and --seed sets the schedule's phase, the moves and the noise.
Channels sit 2 MHz apart, so the receiver's capture holds one channel at a time. The calls are the reception
calibration's generators (tools/scan_quiet_reception.py) at an S/N over the noise in a 12.5 kHz channel: --level
strong is 30 dB, far above every mode's reception threshold; --level near is 2 dB above each mode's threshold (NFM 9.5,
DMR MS 7.5 and P25 8.0 dB, the calibration's kept thresholds).

The scene runs on tools/bench_signal_search_tcp.py's paced rtl_tcp source, logging every retune. The tool runs the
real dsd-neo against it for --seconds with --scan-skip-silent or --no-scan-skip-silent, --scan-max-visit-ms 8000 (or
--max-visit-ms; 0 runs with no visit cap) and
one of three scans: --trunk-scan conventional targets (--scan trunk), a typed -Y channel map (--scan typed) or an
untyped -Y channel map under -ft (--scan untyped, which has no analog decoder, so it cannot hear the NFM calls). Silent
channels take the three modes in turn, or the modes --silent-modes lists: nxdn48 and dpmr give noise rows whose raw
frame syncs the protocol's checks reject (an NXDN48 target with a 2000 ms dwell; dPMR has no trunk-scan target type,
so --scan trunk leaves its rows out of the target CSV). The untyped map has no mode column: every row runs -ft's DMR
and P25 decoders, so --scan untyped takes no --silent-modes. NFM rows and targets are 12.5 kHz wide with a -42 dB squelch, 5 to 6 dB over
the scene's noise in the channel. It reads the retune log, dsd-neo's output (each line stamped as it arrives), its
frame log, its per-call recordings and their journal, and its RTL perf CSV; the output's, frame log's and journal's
stamps go on the scene clock through the retunes around them (scene_clock()), the frame log's and journal's whole
seconds each as the span of its second (whole_second()). It reports:

  idle visits   time per visit to a silent channel, from the retune onto it to the next retune (median, p95); the
                first visit (start-up) and the last (cut off) are left out
  skips         the skips dsd-neo logged, and of those the skips of an active channel with a call keyed at the skip:
                keyed through (keyed at the landing too, a call read as silent) or keyed after landing (keyed up
                between the landing and the skip); a call is keyed from its key-up up to, not including, its key-down,
                so a DMR call's silent lead (about 200.9 ms, the generator's, before its first burst) is not, nor is a
                call that keyed down before the skip
  calls         scheduled calls inside the run, caught (one frame decoded: a P25 LDU whose link control or encryption
                sync decoded, a DMR AMBE frame whose Golay-protected bits match the generator's; NFM: a call recording
                holding the tone) or missed, and how many the receiver visited at all
  retention     per caught call, frames decoded over frames sent while the receiver sat on the channel; NFM: seconds
                of the tone recorded over the call's seconds the receiver sat on the channel
  CPU           the demodulator's busy time (full_demod, metrics and output write, from the RTL perf CSV) and the
                whole process's CPU time, each per second of run
  drops         the input ring drops the RTL stream counted (a retune that discards a stale block counts too)

With --by-mode it adds, per mode the silent channels run (under --scan untyped, the one decoder set -ft runs on every
row), every scored visit to a silent channel of that mode: how
many were skipped (a skip logged inside the visit) as a share of all of them, visits that never measured included; the
skip latency (the scene's retune onto the channel to the skip's line, median and p95); and how each visit ended:
skipped, left early with no skip (under 1.5 s), left at its dwell or hangtime (1.5 to 3.5 s), or held past it (a
-Y row whose syncs refresh its hangtime, up to the 8 s visit cap); and the visits to an active channel that left while
its call was still on air with at least LEFT_MID_CALL_S of it to go (a call cut short), with those that left within the
call's first LEFT_AT_ONSET_S also reported on their own.

Usage, from the repository root:
    python3 tools/bench_scan_skip_silent.py --dsd build/dev-release/apps/dsd-cli/dsd-neo \\
        --dmr-synth-gen build/dev-debug/tests/dsd-neo_test_dmr_synth_gen --scan typed --skip on --jitter 3 --out DIR
    python3 tools/bench_scan_skip_silent.py --summary DIR... (one table over earlier runs' result.json files)
    python3 tools/bench_scan_skip_silent.py --rescore --dmr-synth-gen ... --out DIR (score a run again)

A frontend (the Qt or Android app) is measured with --serve PORT --scan trunk|typed|untyped --skip on|off --out DIR
(--scan names the list the app scans, for --by-mode): the tool serves the scene
on that loopback port for --seconds, to one client after another, and writes the lists (trunk.csv is the scan list's
target CSV) and the retunes to DIR. Then put the app's logcat (adb logcat -v epoch) in a file, its recording journal
in DIR/calls.jsonl and its recordings in DIR/calls/, and score the run with --analyze LOGCAT --out DIR: its digital
calls are scored by their recordings' length, as it writes no frame log. The device's clock shift, which --analyze
fits by aligning the app's retunes, in order, with the scene's tune log, goes on its logcat and its journal's stamps
alike, and is saved in DIR/run.json for --rescore. When the retunes do not settle it (none line up, too few do, or an
alignment a lap away fits as well), --analyze says so and exits non-zero, leaving dsd.log and run.json as they were.
Requires NumPy. Never opens physical hardware, and serves the loopback interface only.
"""

import argparse
import bisect
import collections
import csv
import itertools
import json
import math
import os
import re
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave
from pathlib import Path

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench_signal_search_tcp as tcp_bench
import build_iq_fixtures as bif
import scan_quiet_reception as reception

BASE_HZ = 451000000
SPACING_HZ = 2000000
CALL_S = 4.0
PERIOD_S = 20.0
NOISE_SIGMA = 4.0  # per I/Q component, in cu8 steps
BLOCK = 8192
CLASS_WIDTH_HZ = 12500
NFM_DEVIATION_HZ = 1500.0
NFM_SQUELCH_DB = -42
THRESHOLD_DB = {"nfm": 9.5, "dmr": 7.5, "p25": 8.0}
STRONG_DB = 30.0
NEAR_MARGIN_DB = 2.0
ACTIVE = ("nfm", "dmr", "p25")
SILENT_MODES = ACTIVE + ("nxdn48", "dpmr")  # the modes a silent channel can run (--silent-modes)
UNTYPED_MODE = "-ft (dmr, p25)"  # --by-mode's one row under --scan untyped: what every untyped row decodes
NXDN48_DWELL_MS = 2000
EARLY_S = 1.5  # --by-mode's visit end buckets: under this a visit left early, past HELD_S it was held
HELD_S = 3.5
LEFT_MID_CALL_S = 0.5  # --by-mode: a visit to an active channel that ends with this much of its call still to go
LEFT_AT_ONSET_S = 0.2  # --by-mode: of those, the ones that ended this soon after the call began (reported on their own)
P25_LDU_S = 0.18
DMR_FRAMES_PER_BURST = 3
SCHEDULE_PHASE_S = 7.3  # the schedule's shift per seed, in seconds (mod PERIOD_S)
SCHEDULE_S = 86400.0  # calls are scheduled for a day of scene time
LATE_S = 2.0  # how long after a call's end its decoded frames may still arrive
TONE_SHARE = 0.5  # a 20 ms block of NFM audio is the call's tone when the tone holds this share of its power
ANSI = re.compile(r"\x1b\[[0-9;]*m")
STAMPED = re.compile(r"^(\d+\.\d+) (.*)$")
SKIP = re.compile(r"NOTICE: scan: skipped quiet .* (\d+\.\d+) MHz: ")
P25_FRAME = re.compile(reception.P25P1_PASS)
DMR_SYSTEM = "DMR_CC_2"  # the recording journal's system names for the scene's DMR and P25 calls
P25_SYSTEM = "P25_293"
DEVICE_SHIFT = "device_clock_shift_s"  # run.json: a frontend's clock less the host's, as analyze() measured it
RETUNE_MATCH_S = 0.25  # --analyze: a retune pair supports an alignment when its gap is this close to the alignment's
MIN_RETUNE_MATCHES = 3  # --analyze: the fewest retune pairs a device clock shift is taken from
AMBE = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d) FRAME AMBE slot=\d+ data=([0-9A-F]{14})")


class Channel:
    def __init__(self, index, kind, silent_index=None):
        self.index = index
        self.kind = kind  # "silent", "nfm", "dmr" or "p25"
        self.silent_index = index if silent_index is None else silent_index  # its place among the silent channels
        self.mode = None  # the mode a saved run's typed map gave it (apply_saved_modes()), if any
        self.frequency = BASE_HZ + index * SPACING_HZ
        self.starts: np.ndarray | None = None  # call start times, scene time s
        self.snr_db: float | None = None
        self.baseband: np.ndarray | None = None  # one call at 48 kHz, scaled to its S/N over unit noise in 12.5 kHz
        self.frames: list[tuple[float, float]] = []  # (start_s, end_s) of each frame inside a call
        self.expected: list[str] | None = None  # DMR: the AMBE frames a call sends
        # (on s, off s) into a call that its carrier is keyed (keyed_span()): all of CALL_S for a continuous call, from
        # the end of the generator's silent lead for DMR. Every judgement of a call on air uses it.
        self.keyed = (0.0, CALL_S)
        self.cache: dict[int, np.ndarray] = {}  # stream rate -> the call at that rate

    @property
    def name(self):
        return f"{self.kind}-{self.index + 1:02d}"

    def air(self, start):
        """The scene time span a call scheduled at start is keyed on air."""
        return start + self.keyed[0], start + self.keyed[1]

    def calls(self, end_s):
        """Scheduled start times of the calls whose keyed air ends inside the run."""
        if self.starts is None:
            return []
        return [float(t) for t in self.starts if t + self.keyed[1] <= end_s]

    def call_at(self, t):
        """The scheduled start of the call keyed on air at scene time t, or None (a DMR call's silent lead is not):
        keyed from its key-up up to, not including, its key-down. The key-ups are searched as air() computes them, each
        start plus the lead: t less the lead can round below a start, so a call would not be keyed at its own key-up."""
        if self.starts is None:
            return None
        k = int(np.searchsorted(self.starts + self.keyed[0], t, side="right")) - 1
        if k < 0:
            return None
        start = float(self.starts[k])
        return start if t < self.air(start)[1] else None

    def playing_at(self, t):
        """The scheduled start of the call whose samples the scene plays at scene time t (a block starting there),
        silent lead included, or None."""
        if self.starts is None:
            return None
        k = int(np.searchsorted(self.starts, t, side="right")) - 1
        return float(self.starts[k]) if k >= 0 and t < self.starts[k] + CALL_S + 0.1 else None

    def at_rate(self, rate):
        if rate not in self.cache:
            call = bif.resample_to_fixture_rate(self.baseband, bif.SAMPLE_RATE_HZ, rate)
            self.cache[rate] = call.astype(np.complex64)
        return self.cache[rate]


def dmr_burst_period(burst):
    """The 30 ms period an MS voice burst occupies (the LC header first, then six bursts a superframe)."""
    superframe, vc = divmod(burst, 6)
    return reception.dmr_ms_voice_period(superframe, vc + 1)


def keyed_span(on, rate, ramp_s=reception.DMR_RAMP_S, call_s=CALL_S):
    """(on s, off s) into a call that its carrier is keyed, inside the call's first call_s: for a burst train, from
    its on-mask (each burst's region B samples, tools/scan_quiet_reception.py dmr_ms_source()), from the first keyed
    sample less the power ramp before it to the last keyed sample plus the ramp after it; a continuous call (no mask)
    is keyed all of it. The DMR call keys about 200.9 ms in, after the generator's silent lead."""
    if on is None:
        return 0.0, call_s
    n = round(call_s * rate)
    keyed = np.flatnonzero(on[:n])
    if len(keyed) == 0:
        raise SystemExit("the DMR generator keyed no burst inside the call")
    ramp_n = round(ramp_s * rate)
    return max(0, int(keyed[0]) - ramp_n) / rate, min(n, int(keyed[-1]) + 1 + ramp_n) / rate


def dmr_call(channel, work_dir):
    """The MS burst train's first CALL_S, its keyed air (keyed_span()) and the AMBE frames of the bursts that end
    inside it."""
    source = reception.dmr_ms_source(work_dir)
    channel.keyed = keyed_span(source.on, reception.RATE_HZ)
    symbol_s = 1.0 / 4800

    def burst_span(burst):
        first = reception.DMR_LEAD_SYMBOLS + dmr_burst_period(burst) * reception.DMR_SLOT_SYMBOLS
        return first * symbol_s, (first + reception.DMR_SLOT_SYMBOLS) * symbol_s

    bursts = [b for b in range(len(source.expected) // DMR_FRAMES_PER_BURST) if burst_span(b)[1] <= CALL_S]
    channel.frames = [burst_span(b) for b in bursts for _ in range(DMR_FRAMES_PER_BURST)]
    channel.expected = source.expected[: len(channel.frames)]
    return source.samples, float(np.mean(np.abs(source.samples[source.on]) ** 2))  # burst-on power


def schedule(seed, k, jitter_s):
    """Active channel k's call starts: every PERIOD_S, a third of it after the previous channel's, each moved by up to
    jitter_s either way. The seed sets the schedule's phase and the moves, so realizations differ."""
    rng = np.random.default_rng([seed, k])
    first = 2.0 + jitter_s + (seed * SCHEDULE_PHASE_S + k * PERIOD_S / len(ACTIVE)) % PERIOD_S
    count = int(SCHEDULE_S / PERIOD_S)
    return first + PERIOD_S * np.arange(count) + rng.uniform(-jitter_s, jitter_s, count)


def scene_layout(silent):
    """The channels in frequency order, the three active ones spread among the silent ones, each silent one numbered
    among the silent ones (the silent modes go to them in turn)."""
    count = silent + len(ACTIVE)
    kinds = ["silent"] * count
    for k, kind in enumerate(ACTIVE):
        kinds[(k * count) // len(ACTIVE) + count // (2 * len(ACTIVE))] = kind
    channels = []
    for i, kind in enumerate(kinds):
        channels.append(Channel(i, kind, sum(1 for c in channels if c.kind == "silent")))
    return channels


def build_scene(silent, level, seed, jitter_s, work_dir):
    """The channels in frequency order (scene_layout()), the active ones with their calls."""
    channels = scene_layout(silent)
    n = round(CALL_S * bif.SAMPLE_RATE_HZ)
    for k, kind in enumerate(ACTIVE):
        channel = next(c for c in channels if c.kind == kind)
        channel.starts = schedule(seed, k, jitter_s)
        channel.snr_db = STRONG_DB if level == "strong" else THRESHOLD_DB[kind] + NEAR_MARGIN_DB
        if kind == "nfm":
            samples, power = reception.nfm_source(NFM_DEVIATION_HZ).samples, 1.0
        elif kind == "dmr":
            samples, power = dmr_call(channel, work_dir)
        else:
            samples = reception.p25p1_source().samples
            power = float(np.mean(np.abs(samples[:n]) ** 2))
            channel.frames = [(f * P25_LDU_S, (f + 1) * P25_LDU_S) for f in range(int(CALL_S / P25_LDU_S))]
        channel.baseband = samples[:n] / math.sqrt(power) * 10.0 ** (channel.snr_db / 20.0)
    return channels


def scene_channels(silent, level, seed, jitter_s):
    """build_scene with the DMR generator's work files in a temporary folder that is removed afterwards."""
    with tempfile.TemporaryDirectory(prefix="scene-") as work_dir:
        return build_scene(silent, level, seed, jitter_s, work_dir)


class Scene(tcp_bench.Source):
    """tools/bench_signal_search_tcp.py's paced rtl_tcp source, serving the scene and logging every retune."""

    def __init__(self, channels, seed, port=0, keep_serving=False):
        super().__init__(port)
        self.channels = channels
        self.keep_serving = keep_serving
        self.tunes = []  # (scene time s, monotonic s, centre Hz, rate Hz)
        self.started = None
        self.sample_time = 0.0
        self.sample_index = 0
        self.rng = np.random.default_rng(seed)

    def serve(self):
        if not self.keep_serving:
            super().serve()
            return
        self.socket.settimeout(1)
        while not self.stop.is_set():
            try:
                connection, _ = self.socket.accept()
            except TimeoutError:
                continue
            except OSError:
                return
            with connection:
                connection.settimeout(1)
                connection.sendall(b"RTL0" + struct.pack("!II", 1, 1))  # the paced source's dongle info
                reader = threading.Thread(target=self.commands, args=(connection,), daemon=True)
                reader.start()
                try:
                    self.stream(connection)
                except OSError:
                    pass  # the client went away; wait for the next one
                reader.join(timeout=2)

    def block(self, centre, rate):
        """One block of the scene at this centre and rate: the noise plus every call in the capture."""
        iq = self.rng.standard_normal(2 * BLOCK, dtype=np.float32).view(np.complex64) * np.float32(NOISE_SIGMA)
        t0 = self.sample_time
        scale = np.float32(math.sqrt(2.0 * NOISE_SIGMA**2 * CLASS_WIDTH_HZ / rate))
        for channel in self.channels:
            delta = channel.frequency - centre
            start = channel.playing_at(t0)
            if start is None or abs(delta) > 0.45 * rate:
                continue
            into = t0 - start
            call = channel.at_rate(rate)
            first = round(into * rate)
            if first >= len(call):
                continue
            piece = call[first : first + BLOCK]
            n = np.arange(self.sample_index, self.sample_index + len(piece)) % rate
            shift = np.exp(2j * np.pi * (delta / rate) * n).astype(np.complex64)
            iq[: len(piece)] += piece * shift * scale
        out = np.empty(2 * BLOCK, dtype=np.float32)
        out[::2], out[1::2] = iq.real + 127.5, iq.imag + 127.5
        return np.clip(np.rint(out), 0, 255).astype("u1").tobytes()

    def stream(self, connection):
        if self.started is None:
            self.started = time.monotonic()
        deadline = time.monotonic()
        tuned = None
        while not self.stop.is_set():
            rate, centre = self.rate, self.frequency
            if (centre, rate) != tuned:
                self.tunes.append((self.sample_time, time.monotonic(), centre, rate))
                tuned = (centre, rate)
            connection.sendall(self.block(centre, rate))
            self.sample_index += BLOCK
            self.sample_time += BLOCK / rate
            deadline += BLOCK / rate
            self.stop.wait(max(0, deadline - time.monotonic()))


# ---------------------------------------------------------------- channel lists and the run


def channel_mode(channel, silent_modes=ACTIVE):
    """The mode a channel runs: an active channel its own, a silent one the silent modes in turn."""
    if channel.kind != "silent":
        return channel.kind
    return channel.mode or silent_modes[channel.silent_index % len(silent_modes)]


def apply_saved_modes(channels, out_dir):
    """A saved run scored again (--rescore, --analyze): each silent channel takes the mode the run's own typed map
    (OUT_DIR/typed.csv) gave its frequency, so a run made under another mode rotation is scored as it ran."""
    path = os.path.join(out_dir, "typed.csv")
    if not os.path.exists(path):
        return
    with open(path, encoding="ascii") as typed:
        saved = {int(row["frequency_hz"]): row["mode"] for row in csv.DictReader(typed)}
    for c in channels:
        if c.kind == "silent" and c.frequency in saved:
            c.mode = saved[c.frequency]


def write_lists(channels, out_dir, silent_modes=ACTIVE):
    """The target CSV (--scan trunk) and the typed and untyped channel maps (-Y). Silent channels take the modes in
    turn, so every mode has silent rows; a dPMR row has no target type and is left out of the target CSV."""
    nfm_options = f"--nfm-bandwidth-hz {CLASS_WIDTH_HZ} --squelch-db {NFM_SQUELCH_DB}"
    target_type = {
        "nfm": "nfm-conventional",
        "dmr": "dmr-conventional",
        "p25": "p25-conventional",
        "nxdn48": "nxdn48-conventional",
    }
    paths = {key: os.path.join(out_dir, key + ".csv") for key in ("trunk", "typed", "untyped")}
    with open(paths["trunk"], "w", encoding="ascii") as trunk, open(paths["typed"], "w", encoding="ascii") as typed:
        trunk.write("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,modulation,rtl_gain,options\n")
        typed.write("channel,frequency_hz,name,mode,options\n")
        for c in channels:
            kind = channel_mode(c, silent_modes)
            modulation = "c4fm" if kind == "p25" else ""
            options = nfm_options if kind == "nfm" else ""
            dwell = str(NXDN48_DWELL_MS) if kind == "nxdn48" else ""
            if kind in target_type:
                trunk.write(f"{c.name},{target_type[kind]},{c.frequency},,{dwell},,,{modulation},,{options}\n")
            typed.write(f"{c.index + 1},{c.frequency},{c.name},{kind},{options}\n")
    with open(paths["untyped"], "w", encoding="ascii") as untyped:
        untyped.write("channel,frequency_hz,name\n")
        for c in channels:
            untyped.write(f"{c.index + 1},{c.frequency},{c.name}\n")
    return paths


def dsd_command(args, port, lists):
    cmd = [str(Path(args.dsd).resolve()), "--frontend", "none", "-i", f"rtltcp:127.0.0.1:{port}:{BASE_HZ}:0:0:48:0:1"]
    cmd += ["-o", "null"]
    # Always given, 0 included: a cap a DSD_NEO_CONFIG file sets must not stay in force on an uncapped run.
    cmd += ["--scan-max-visit-ms", str(args.max_visit_ms)]
    cmd += ["--frame-log", "frames.log"]
    cmd += ["-P", "-7", "calls", "--wav-journal", "calls.jsonl", "--analog-record-preroll-ms", "0"]
    cmd += ["--scan-skip-silent" if args.skip == "on" else "--no-scan-skip-silent"]
    if args.scan == "trunk":
        cmd += ["--trunk-scan", lists["trunk"]]
    elif args.scan == "typed":
        cmd += ["-Y", "-C", lists["typed"]]
    else:
        cmd += ["-ft", "-Y", "-C", lists["untyped"]]
    return cmd + args.extra


def stamp_lines(pipe, log):
    """Each line dsd-neo writes, prefixed with the monotonic time it arrived (the retune log's clock). A line's end is
    LF, or CRLF where dsd-neo runs on Windows: either is taken off, so no line keeps a carriage return."""
    for raw in pipe:
        text = ANSI.sub("", raw.decode("utf-8", "replace")).rstrip("\r\n")
        log.write(f"{time.monotonic():.3f} {text}\n")


def process_cpu_s(pid):
    """utime + stime of the process and all its threads, in seconds."""
    try:
        with open(f"/proc/{pid}/stat", encoding="ascii") as handle:
            fields = handle.read().rsplit(")", 1)[1].split()
    except OSError:
        return None
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def run(args):
    out_dir = os.path.abspath(args.out)
    os.makedirs(out_dir, exist_ok=True)
    channels = scene_channels(args.silent, args.level, args.seed, args.jitter)
    lists = write_lists(channels, out_dir, args.silent_modes)
    scene = Scene(channels, args.seed)
    scene.thread.start()
    cmd = dsd_command(args, scene.port, lists)
    env = dict(os.environ, DSD_NEO_RTL_PERF_CSV="1", DSD_NEO_RTL_PERF_INTERVAL_MS="1000")
    wall_offset = time.time() - time.monotonic()
    with open(os.path.join(out_dir, "dsd.log"), "w", encoding="utf-8") as log:
        proc = subprocess.Popen(cmd, cwd=out_dir, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        reader = threading.Thread(target=stamp_lines, args=(proc.stdout, log), daemon=True)
        reader.start()
        started = time.monotonic()
        while proc.poll() is None and time.monotonic() - started < args.seconds:
            time.sleep(0.25)
        cpu_s, wall_s = process_cpu_s(proc.pid), time.monotonic() - started
        proc.terminate()
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        reader.join(timeout=5)
    end_s = scene.sample_time
    scene.close()
    record = {
        "command": cmd,
        "scan": args.scan,
        "skip": args.skip,
        "level": args.level,
        "seed": args.seed,
        "silent": args.silent,
        "jitter_s": args.jitter,
        "exit": proc.returncode,
        "wall_s": wall_s,
        "process_cpu_s": cpu_s,
        "load_average_end": os.getloadavg(),
        "scene_started": scene.started,
        "wall_offset_s": wall_offset,
        "end_s": end_s,
        "tunes": scene.tunes,
    }
    if args.silent_modes != ACTIVE or args.by_mode:
        record["silent_modes"] = list(args.silent_modes)
        record["by_mode"] = bool(args.by_mode)
        record["max_visit_ms"] = args.max_visit_ms
    with open(os.path.join(out_dir, "run.json"), "w", encoding="utf-8") as handle:
        json.dump(record, handle, indent=1)
    return record, channels


# ---------------------------------------------------------------- scoring


def visits(record, channels):
    """(channel, start s, end s) per visit, in scene time; retunes off the scene's channels are not visits."""
    by_centre = {}
    out = []
    tunes = record["tunes"]
    for (t, _wall, centre, _rate), nxt in itertools.pairwise([*tunes, (record["end_s"], 0, 0, 0)]):
        channel = by_centre.get(centre)
        if channel is None:
            near = min(channels, key=lambda c: abs(c.frequency - centre))
            channel = by_centre.setdefault(centre, near if abs(near.frequency - centre) < SPACING_HZ / 2 else None)
        out.append((channel, t, nxt[0]))
    return out


def scene_clock(record):
    """A function from a monotonic stamp (the retune log's clock) to scene time, through the retunes the scene logged
    (record["tunes"] rows are (scene s, monotonic s, centre Hz, rate Hz)), not by wall time from the run's start: when
    the host stalls, the paced server falls behind the wall clock and then catches up, so the scene time that a wall
    time holds drifts.

    Each retune the scene logged is a known (monotonic, scene time) pair, and a stamp between retune i and retune i+1
    is put on the straight line between them:

        scene = scene_i + (mono - mono_i) * (scene_i+1 - scene_i) / (mono_i+1 - mono_i)

    With no stall in between, that is scene_i + (mono - mono_i). With a stall, scene_i + (mono - mono_i) alone goes
    wrong near retune i+1: when the next retune's scene time is behind its wall time (the server stalled after retune
    i) it runs past scene_i+1, and when the server was behind at retune i and caught up by retune i+1 it stays behind.
    The line puts a stamp just before retune i+1 at about scene_i+1, and never past it, in both cases. That is where a
    skip line is: the skip is what makes the next retune. A stamp just after retune i is at about scene_i; in between,
    a stall's lag is spread evenly, as the log does not say when the stall came. A stamp before the first retune or
    after the last runs at the wall's pace from it."""
    pairs = sorted((float(mono), float(scene)) for scene, mono, _centre, _rate in record["tunes"])
    monos = [mono for mono, _scene in pairs]

    def clock(mono):
        if not pairs:
            return mono - record["scene_started"]
        i = bisect.bisect_right(monos, mono) - 1
        if i < 0:
            return pairs[0][1] + (mono - pairs[0][0])
        mono_i, scene_i = pairs[i]
        if i + 1 == len(pairs):
            return scene_i + (mono - mono_i)
        mono_next, scene_next = pairs[i + 1]
        if mono_next <= mono_i:
            return scene_i
        return scene_i + (mono - mono_i) * (scene_next - scene_i) / (mono_next - mono_i)

    return clock


def read_stamped(path):
    """dsd-neo's stamped lines as (monotonic s, text): the retune log's clock, as stamp_lines() stamped them."""
    lines = []
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            match = STAMPED.match(line.rstrip("\n"))
            if match:
                lines.append((float(match.group(1)), match.group(2)))
    return lines


def skip_lines(lines):
    """The skip lines among (stamp, text) lines, as (stamp, the skipped frequency in Hz)."""
    return [(t, float(m.group(1)) * 1e6) for t, m in ((t, SKIP.search(text)) for t, text in lines) if m]


def whole_second(clock, stamp_s):
    """The scene time span of an event stamped with a whole second stamp_s on the retune log's clock: it happened in
    [stamp_s, stamp_s + 1), and both ends go on the scene clock. While the paced server catches up after a stall, one
    second of the host's can hold more than a second of the scene's, so the start of the second alone can fall well
    before the event."""
    return clock(stamp_s), clock(stamp_s + 1.0)


def frame_log_ambe(path, record):
    """The frame log's AMBE frames as (scene time s from, to, hex): its stamps are whole wall-clock seconds, put on the
    monotonic clock by the run's wall offset and on the scene clock by scene_clock(), each as the span of its second
    (whole_second())."""
    out = []
    if not os.path.exists(path):
        return out
    clock = scene_clock(record)
    with open(path, encoding="ascii", errors="replace") as handle:
        for line in handle:
            match = AMBE.match(line)
            if match:
                wall = time.mktime(time.strptime(match.group(1), "%Y-%m-%d %H:%M:%S"))
                out.append((*whole_second(clock, wall - record["wall_offset_s"]), match.group(2)))
    return out


def journal_recordings(path, record, systems, device_shift_s=0.0):
    """Each published call recording of these systems (journal "system" names) as (scene time s its start was from, to,
    seconds heard): for NFM the seconds of the call's tone in it, for a digital call its length. The journal's start is
    a whole wall-clock second, put on the scene clock as frame_log_ambe() puts its stamps (the span of that second),
    less device_shift_s: a frontend's journal is stamped by its device, whose clock runs that far from the host's
    (analyze()). A recording missing from the journal's folder is looked for in calls/ beside the journal (a frontend's
    recordings pulled from the device)."""
    out = []
    if not os.path.exists(path):
        return out
    clock = scene_clock(record)
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            try:
                entry = json.loads(line)
            except ValueError:
                continue
            if entry.get("type") != "publish" or entry.get("system") not in systems:
                continue
            start = whole_second(clock, float(entry["start"]) - record["wall_offset_s"] - device_shift_s)
            if entry["system"] != "NFM":
                out.append((*start, float(entry["duration_ms"]) / 1000.0))
                continue
            wav_path = os.path.join(entry["folder"], os.path.basename(entry["file"]))
            if not os.path.exists(wav_path):
                wav_path = os.path.join(os.path.dirname(path), "calls", os.path.basename(entry["file"]))
            out.append((*start, tone_seconds(wav_path)))
    return out


def tone_seconds(path):
    """Seconds of a recording whose 20 ms blocks are mostly the call's 1 kHz tone: the audio actually heard."""
    try:
        with wave.open(path, "rb") as wav:
            rate = wav.getframerate()
            audio = np.frombuffer(wav.readframes(wav.getnframes()), dtype="<i2").astype(np.float64)
            if wav.getnchannels() > 1:
                audio = audio.reshape(-1, wav.getnchannels())[:, 0]
    except (OSError, wave.Error, EOFError):
        return 0.0
    size = rate // 50
    blocks = audio[: len(audio) // size * size].reshape(-1, size)
    if len(blocks) == 0:
        return 0.0
    tone = np.exp(-2j * math.pi * bif.NFM_SYNTH_TONE_HZ * np.arange(size) / rate)
    tone_power = 2.0 * np.abs(blocks @ tone) ** 2 / size
    total = np.sum(blocks**2, axis=1)
    heard = (total > 0) & (tone_power > TONE_SHARE * np.maximum(total, 1e-12))
    return float(np.count_nonzero(heard)) * size / rate


def overlap(a0, a1, b0, b1):
    return max(0.0, min(a1, b1) - max(a0, b0))


def score_call(channel, start, on_channel, decoded, in_seconds):
    """Caught, frames sent while on the channel and frames decoded; in seconds instead when in_seconds (NFM, and a
    frontend's digital calls, which are scored by their recordings), of the call's keyed air. decoded holds (scene time
    s from, to, frame or seconds heard): a stamp's span, the second a whole-second stamp names (whole_second()), and
    one that meets the call's window counts."""
    on_s, off_s = channel.air(start)
    if in_seconds:
        sent = sum(overlap(v0, v1, on_s, off_s) for v0, v1 in on_channel)
        heard = sum(length for t0, t1, length in decoded if t0 <= off_s and on_s - 1.5 <= t1)
        return heard > 0.0, sent, min(heard, sent)
    sent = sum(1 for f0, f1 in channel.frames for v0, v1 in on_channel if v0 <= start + f0 and start + f1 <= v1)
    window = [x for t0, t1, x in decoded if t0 <= off_s + LATE_S and on_s - 1.5 <= t1]
    if channel.kind == "dmr":
        got = sum(
            (collections.Counter(h[:6] for h in window) & collections.Counter(e[:6] for e in channel.expected)).values()
        )
    else:
        got = len(window)
    return got > 0, sent, min(got, sent)


def score(record, channels, out_dir):
    if record["scene_started"] is None:
        raise SystemExit(f"dsd-neo never connected to the scene, so there is nothing to score (see {out_dir}/dsd.log)")
    stamped = read_stamped(os.path.join(out_dir, "dsd.log"))
    clock = scene_clock(record)
    lines = [(clock(mono), text) for mono, text in stamped]
    all_visits = visits(record, channels)
    # Left out: the tunes off the scene before it (the source's own centre, when the stream started before dsd-neo's
    # first tune), the start-up visit before the first scan retune, and the last visit, which the run cut off.
    lead = next((i for i, (c, _v0, _v1) in enumerate(all_visits) if c is not None), len(all_visits))
    scored = all_visits[lead + 1 : -1]
    first_s = scored[0][1] if scored else record["end_s"]
    idle = [v1 - v0 for c, v0, v1 in scored if c is not None and c.kind == "silent"]
    journal = os.path.join(out_dir, "calls.jsonl")
    # A frontend's journal is on its device's clock: the shift analyze() measured and saved. dsd-neo's is the host's.
    device_shift = record.get(DEVICE_SHIFT, 0.0) if record["scan"] == "frontend" else 0.0
    decoded = {
        "p25": [(t, t, 1) for t, text in lines if P25_FRAME.search(text)],
        "dmr": frame_log_ambe(os.path.join(out_dir, "frames.log"), record),
        "nfm": journal_recordings(journal, record, ("NFM",), device_shift),
    }
    in_seconds = {"nfm": True, "dmr": False, "p25": False}
    if record["scan"] == "frontend":  # no frame log and no decode lines: score its calls by their recordings
        decoded["dmr"] = journal_recordings(journal, record, (DMR_SYSTEM,), device_shift)
        decoded["p25"] = journal_recordings(journal, record, (P25_SYSTEM,), device_shift)
        in_seconds = dict.fromkeys(ACTIVE, True)
    calls = {}
    for channel in channels:
        if channel.kind == "silent":
            continue
        rows = []
        for start in channel.calls(record["end_s"]):
            on_s, off_s = channel.air(start)
            if on_s < first_s:
                continue
            on = [(v0, v1) for c, v0, v1 in all_visits if c is channel and overlap(v0, v1, on_s, off_s) > 0]
            caught, sent, got = score_call(channel, start, on, decoded[channel.kind], in_seconds[channel.kind])
            rows.append({"start": start, "tuned": bool(on), "caught": caught, "sent": sent, "decoded": got})
        calls[channel.kind] = rows
    perf = perf_summary(os.path.join(out_dir, "dsd-neo-rtl-perf.csv"))
    skips = skip_lines(lines)
    result = {
        "scan": record["scan"],
        "skip": record["skip"],
        "level": record["level"],
        "seed": record["seed"],
        "run_s": record["wall_s"],
        "scene_s": record["end_s"],
        "jitter_s": record["jitter_s"],
        "load_average_end": record["load_average_end"],
        "idle_visits": len(idle),
        "idle_median_s": statistics.median(idle) if idle else None,
        "idle_p95_s": float(np.percentile(idle, 95)) if idle else None,
        "skips": len(skips),
        "skips_on_air": skips_on_air(skips, all_visits),
        "calls": calls,
        "process_cpu_pct": 100.0 * record["process_cpu_s"] / record["wall_s"] if record["process_cpu_s"] else None,
        **perf,
    }
    if record.get("by_mode"):
        result["silent_modes"] = record["silent_modes"]
        result["silent_by_mode"] = silent_by_mode(record, channels, skip_lines(stamped))
        result["left_mid_call"] = left_mid_call(record, channels)
    with open(os.path.join(out_dir, "result.json"), "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=1)
    return result


def skips_on_air(skips, visit_list):
    """Skips of an active channel with a call keyed at the skip: (keyed through, keyed after landing). The call is the
    one keyed at the skip's time (Channel.call_at(): keyed from its key-up up to, not including, its key-down, so a DMR
    call's silent lead is not, nor is a call that keyed down before the skip). Keyed at the landing too, it was keyed
    through the reading: a call read as silent. Keyed up after the landing, it was keyed after landing. The scorer knows
    the landing and the skip, not the reading's first sample, so that bucket holds a call that keyed up during the
    reading, which the check cannot see (a documented limit), and one that keyed up before the reading began alike."""
    through = after = 0
    for t, frequency in skips:
        landings = [v0 for c, v0, _v1 in visit_list if c is not None and c.frequency == round(frequency) and v0 <= t]
        channel = next((c for c, _v0, _v1 in visit_list if c is not None and c.frequency == round(frequency)), None)
        if channel is None or not landings or channel.kind == "silent":
            continue
        start = channel.call_at(t)
        if start is None:
            continue
        if channel.air(start)[0] <= landings[-1]:
            through += 1
        else:
            after += 1
    return [through, after]


def silent_by_mode(record, channels, skips):
    """--by-mode: per mode the silent channels run, every scored visit to one of them: skipped or how it ended, and the
    skip latency, from the scene's retune onto the channel (its monotonic stamp) to the skip's line; skips are
    (monotonic stamp, Hz), the stamps as dsd-neo's log has them, on the retunes' clock, so a stall moves neither. An
    untyped map's rows all run -ft, whatever mode the typed map would give them: their visits are one row,
    UNTYPED_MODE. A frontend run's record says which list it scanned in "scan_variant" ("scan" is "frontend" there,
    which picks its scoring)."""
    modes = tuple(record["silent_modes"])
    untyped = record.get("scan_variant", record["scan"]) == "untyped"
    tunes = record["tunes"]
    spans = []  # (channel, start mono s, end mono s), the visits() order and bounds
    for (_t, mono, centre, _rate), nxt in itertools.pairwise([*tunes, (0, None, 0, 0)]):
        near = min(channels, key=lambda c: abs(c.frequency - centre))
        end = nxt[1] if nxt[1] is not None else record["scene_started"] + record["wall_s"]
        spans.append((near if abs(near.frequency - centre) < SPACING_HZ / 2 else None, mono, end))
    lead = next((i for i, (c, _v0, _v1) in enumerate(spans) if c is not None), len(spans))
    out = {}
    for c, v0, v1 in spans[lead + 1 : -1]:
        if c is None or c.kind != "silent":
            continue
        mode = UNTYPED_MODE if untyped else channel_mode(c, modes)
        row = out.setdefault(mode, {"visits": 0, "skipped": 0, "ends": {}, "latency_s": []})
        row["visits"] += 1
        skip = next((t for t, hz in skips if round(hz) == c.frequency and v0 <= t <= v1 + 0.05), None)
        if skip is not None:
            row["skipped"] += 1
            row["latency_s"].append(skip - v0)
            end = "skipped"
        elif v1 - v0 < EARLY_S:
            end = "left early, no skip"
        elif v1 - v0 <= HELD_S:
            end = "left at its dwell or hangtime"
        else:
            end = "held past it"
        row["ends"][end] = row["ends"].get(end, 0) + 1
    for row in out.values():
        latency = row.pop("latency_s")
        row["share"] = row["skipped"] / row["visits"] if row["visits"] else None
        row["skip_latency_median_s"] = statistics.median(latency) if latency else None
        row["skip_latency_p95_s"] = float(np.percentile(latency, 95)) if latency else None
    return out


def left_mid_call(record, channels):
    """--by-mode: per active mode, the visits that left the channel while a call was keyed on air with LEFT_MID_CALL_S
    or more of it still to go (scene time, the scored visits only), and under "<mode> in its first 200 ms" those of them
    that left within the call's first LEFT_AT_ONSET_S on air (counted in the mode's total too)."""
    out = {}
    scored = visits(record, channels)
    lead = next((i for i, (c, _v0, _v1) in enumerate(scored) if c is not None), len(scored))
    for c, _v0, v1 in scored[lead + 1 : -1]:
        if c is None or c.kind == "silent":
            continue
        start = c.call_at(v1)  # the call keyed on air when the visit left, if any
        cut = start is not None and c.air(start)[1] - v1 >= LEFT_MID_CALL_S
        out[c.kind] = out.get(c.kind, 0) + (1 if cut else 0)
        if cut and v1 - c.air(start)[0] < LEFT_AT_ONSET_S:
            onset = f"{c.kind} in its first {LEFT_AT_ONSET_S * 1000:.0f} ms"
            out[onset] = out.get(onset, 0) + 1
    return out


def perf_summary(path):
    """The demodulator's busy time per second and the input drops, from the RTL perf CSV."""
    if not os.path.exists(path):
        return {"demod_busy_pct": None, "input_drops": None}
    with open(path, encoding="ascii") as handle:
        header = handle.readline().strip().split(",")
        rows = [dict(zip(header, line.strip().split(","), strict=False)) for line in handle if line.strip()]
    rows = rows[1:]  # the first window holds the prebuffer
    if len(rows) < 2:
        return {"demod_busy_pct": None, "input_drops": None}
    span_ms = int(rows[-1]["time_ms"]) - int(rows[0]["time_ms"])
    busy_ns = sum(int(r["full_demod_ns"]) + int(r["post_metrics_ns"]) + int(r["output_write_ns"]) for r in rows[1:])
    return {
        "demod_busy_pct": 100.0 * busy_ns / (span_ms * 1e6) if span_ms > 0 else None,
        "input_drops": max(int(r["input_drops"]) for r in rows),
    }


# ---------------------------------------------------------------- summary


def call_totals(result, kind):
    rows = result["calls"].get(kind, [])
    caught = [r for r in rows if r["caught"]]
    ratios = [r["decoded"] / r["sent"] for r in caught if r["sent"] > 0]
    return len(caught), len(rows) - len(caught), statistics.median(ratios) if ratios else None, len(ratios)


def fmt(value, spec=".2f"):
    return "-" if value is None else format(value, spec)


def by_mode_table(results):
    """--by-mode's table: one row per run and silent mode."""
    lines = [
        "| scan | skip | seed | silent mode | visits | skipped | share | skip latency median s | p95 s | visit ends |",
        "|" + "---|" * 10,
    ]
    for r in sorted(results, key=lambda r: (r["scan"], r["seed"], r["skip"])):
        if "left_mid_call" in r:
            cut = ", ".join(f"{k} {v}" for k, v in sorted(r["left_mid_call"].items()))
            lines.append(f"| {r['scan']} | {r['skip']} | {r['seed']} | (active channels left mid-call: {cut}) |")
        for mode, row in sorted(r.get("silent_by_mode", {}).items()):
            ends = ", ".join(f"{k} {v}" for k, v in sorted(row["ends"].items(), key=lambda kv: -kv[1]))
            cells = [r["scan"], r["skip"], str(r["seed"]), mode, str(row["visits"]), str(row["skipped"])]
            cells += [fmt(row["share"], ".1%"), fmt(row["skip_latency_median_s"], ".3f")]
            cells += [fmt(row["skip_latency_p95_s"], ".3f"), ends]
            lines.append("| " + " | ".join(cells) + " |")
    return "\n".join(lines)


def summary_table(results):
    lines = [
        (
            "| scan | level | jitter s | seed | skip | idle visits | idle median s | idle p95 s "
            "| skips (keyed through / keyed after landing) | NFM caught/missed (visited) retention "
            "| DMR caught/missed (visited) retention | P25 caught/missed (visited) retention "
            "| demod busy % | process CPU % | drops |"
        ),
        "|" + "---|" * 15,
    ]
    for r in sorted(results, key=lambda r: (r["scan"], r["level"], -r["jitter_s"], r["seed"], r["skip"])):
        cells = [r["scan"], r["level"], fmt(r["jitter_s"], "g"), str(r["seed"]), r["skip"], str(r["idle_visits"])]
        cells += [
            fmt(r["idle_median_s"]),
            fmt(r["idle_p95_s"]),
            f"{r['skips']} ({r['skips_on_air'][0]}/{r['skips_on_air'][1]})",
        ]
        for kind in ACTIVE:
            caught, missed, retention, _n = call_totals(r, kind)
            visited = sum(1 for row in r["calls"].get(kind, []) if row["tuned"])
            cells.append(f"{caught}/{missed} ({visited}) {fmt(retention)}")
        cells += [fmt(r["demod_busy_pct"]), fmt(r["process_cpu_pct"]), fmt(r["input_drops"], "d")]
        lines.append("| " + " | ".join(cells) + " |")
    return "\n".join(lines)


# ---------------------------------------------------------------- serving a frontend


def frontend_record(args):
    """A frontend run's record (--serve), the silent channels' mode list, the list it scans (--scan, as
    "scan_variant": "scan" is "frontend", which scores its calls by their recordings) and the report option included,
    so --analyze can report its visits by mode."""
    record = {"scan": "frontend", "skip": args.skip, "level": args.level, "seed": args.seed, "silent": args.silent}
    record["scan_variant"] = args.scan
    record.update({"jitter_s": args.jitter, "wall_offset_s": time.time() - time.monotonic()})
    record.update({"process_cpu_s": None, "load_average_end": None})
    record.update({"silent_modes": list(args.silent_modes), "by_mode": bool(args.by_mode)})
    return record


def report_options(record, args):
    """A saved run scored again (--rescore, --analyze) reports by mode when this scoring asks for it (--by-mode),
    whatever the run saved; a run that saved no mode list ran the default one."""
    if args.by_mode:
        record["by_mode"] = True
        record.setdefault("silent_modes", list(ACTIVE))
    return record


def serve(args):
    """Serve the scene to whatever connects, for --seconds, rewriting OUT_DIR/run.json (the retunes so far) every
    second; --analyze scores it afterwards."""
    out_dir = os.path.abspath(args.out)
    os.makedirs(out_dir, exist_ok=True)
    channels = scene_channels(args.silent, args.level, args.seed, args.jitter)
    write_lists(channels, out_dir, args.silent_modes)
    scene = Scene(channels, args.seed, port=args.serve, keep_serving=True)
    scene.thread.start()
    print(f"serving the scene on 127.0.0.1:{scene.port}; lists in {out_dir}", flush=True)
    record = frontend_record(args)
    started = time.monotonic()
    try:
        while time.monotonic() - started < args.seconds:
            time.sleep(1.0)
            record.update({"scene_started": scene.started, "end_s": scene.sample_time, "tunes": list(scene.tunes)})
            record["wall_s"] = scene.sample_time
            with open(os.path.join(out_dir, "run.json.tmp"), "w", encoding="utf-8") as handle:
                json.dump(record, handle)
            os.replace(os.path.join(out_dir, "run.json.tmp"), os.path.join(out_dir, "run.json"))
    except KeyboardInterrupt:
        pass  # Ctrl-C ends the run early; run.json already holds the last second, and the scene still closes
    finally:
        scene.close()


def save_device_shift(out_dir, shift):
    """Record the device's clock shift in OUT_DIR/run.json, as the run saved it otherwise, for --rescore."""
    path = os.path.join(out_dir, "run.json")
    with open(path, encoding="utf-8") as handle:
        saved = json.load(handle)
    saved[DEVICE_SHIFT] = shift
    with open(path + ".tmp", "w", encoding="utf-8") as handle:
        json.dump(saved, handle)
    os.replace(path + ".tmp", path)


def channel_steps(entries, channels):
    """(stamp, channel index) of each (stamp, Hz) entry onto one of the scene's channels, in order. An entry onto the
    channel the one before it was on is left out: a rate change or a repeated retune, not a move."""
    out = []
    for stamp, hz in entries:
        near = min(channels, key=lambda c: abs(c.frequency - hz))
        if abs(near.frequency - hz) < SPACING_HZ / 2 and (not out or out[-1][1] != near.index):
            out.append((float(stamp), near.index))
    return out


def fit_device_shift(device, server):
    """Align the device's retunes with the scene's tune log, both channel_steps(), in order: device retune i with
    server retune i + k, for every offset k. A pair on the same channel gives a gap, the device's stamp less the host's;
    the pairs whose gap is within RETUNE_MATCH_S of the offset's median gap support it, and its shift is their median.
    Returns (shift, support, rival shift, rival support) for the best-supported offset, the rival being the best of the
    offsets at another shift (more than RETUNE_MATCH_S away; (None, 0) when none), or None when no pair matches.

    A scan visits its channels in the same order every lap, so the channels alone line up a lap away as well; with
    the stamps too, a lap's offset is told apart where the two logs cover different stretches of retunes or where the
    laps' lengths differ. Offsets at one shift (the logs disagreeing on a retune split one alignment) are no rivals."""
    if not device or not server:
        return None
    device_t = np.array([t for t, _c in device])
    device_c = np.array([c for _t, c in device])
    server_t = np.array([t for t, _c in server])
    server_c = np.array([c for _t, c in server])
    fits = []
    for k in range(1 - len(device), len(server)):
        first, last = max(0, -k), min(len(device), len(server) - k)
        same = device_c[first:last] == server_c[first + k : last + k]
        gaps = (device_t[first:last] - server_t[first + k : last + k])[same]
        if len(gaps) == 0:
            continue
        near = gaps[np.abs(gaps - np.median(gaps)) <= RETUNE_MATCH_S]
        if len(near):
            fits.append((len(near), float(np.median(near))))
    if not fits:
        return None
    support, shift = max(fits)
    rivals = [(n, other) for n, other in fits if abs(other - shift) > RETUNE_MATCH_S]
    rival_support, rival = max(rivals) if rivals else (0, None)
    return shift, support, rival, rival_support


def device_shift(path, record, channels, retunes):
    """The device's clock shift from its retunes ((host monotonic s by the device's clock, Hz)) against the scene's
    tune log (fit_device_shift()), with the pairs it rests on and the device's retunes onto the scene. Refuses, saying
    why, when no retunes line up, too few do (fewer than MIN_RETUNE_MATCHES, or than half the device's retunes) or an
    alignment at another shift is supported as well: then the shift is not known, and nothing may be scored with one."""
    device = channel_steps(retunes, channels)
    server = channel_steps([(mono, centre) for _scene, mono, centre, _rate in record["tunes"]], channels)
    nothing = "so the device's clock shift is not known; nothing was written or scored"
    if not device:
        raise SystemExit(f'{path}: holds no retune ("Retune applied" line) onto a channel of the scene, {nothing}')
    fit = fit_device_shift(device, server)
    enough = max(MIN_RETUNE_MATCHES, (len(device) + 1) // 2)
    if fit is None or fit[1] < enough:
        support = 0 if fit is None else fit[1]
        raise SystemExit(
            f"{path}: only {support} of its {len(device)} retunes onto the scene's channels line up with the scene's "
            f"tune log in order (at least {enough} must), {nothing}"
        )
    shift, support, rival, rival_support = fit
    if rival_support >= support:
        raise SystemExit(
            f"{path}: the retune alignment is ambiguous: its retunes line up with the scene's tune log at a shift of "
            f"{shift:+.3f} s and of {rival:+.3f} s alike ({support} and {rival_support} of {len(device)} retunes), "
            f"{nothing}"
        )
    return shift, support, len(device)


def analyze(args, record, channels):
    """Score a frontend's run: its logcat (adb logcat -v epoch) becomes OUT_DIR/dsd.log, on the scene's clock. The
    device's clock is matched to the scene's by aligning its "Retune applied" lines, in order, with the retunes the
    scene saw (device_shift()); the shift goes on its recording journal's stamps too (the same device's clock), and is
    saved for --rescore. With no shift settled, it refuses before it replaces dsd.log or run.json."""
    logcat = re.compile(r"^\s*(\d+\.\d+)\s+\d+\s+\d+\s+[VDIWEF]\s+dsd-neo\s*:\s?(.*)$")
    lines = []
    with open(args.analyze, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            match = logcat.match(line.rstrip("\n"))
            if match:
                lines.append((float(match.group(1)) - record["wall_offset_s"], match.group(2)))
    retunes = [(t, int(m.group(1))) for t, text in lines for m in [re.search(r"Retune applied: (\d+) Hz", text)] if m]
    shift, support, count = device_shift(args.analyze, record, channels, retunes)
    with open(os.path.join(args.out, "dsd.log"), "w", encoding="utf-8") as log:
        log.writelines(f"{t - shift:.3f} {text}\n" for t, text in lines)
    save_device_shift(args.out, shift)
    record[DEVICE_SHIFT] = shift
    result = score(record, channels, os.path.abspath(args.out))
    print(f"clock shift {shift:+.3f} s from {support} of {count} retunes")
    print_result(result)


def print_result(result):
    """One run's table, and its per-mode table when it has one."""
    print(summary_table([result]))
    if "silent_by_mode" in result:
        print()
        print(by_mode_table([result]))


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dsd", help="the dsd-neo binary (a Release build)")
    parser.add_argument("--dmr-synth-gen", help="dsd-neo_test_dmr_synth_gen, which makes the DMR call")
    parser.add_argument("--scan", choices=("trunk", "typed", "untyped"), default="typed")
    parser.add_argument("--skip", choices=("on", "off"), default="on")
    parser.add_argument("--level", choices=("strong", "near"), default="strong")
    parser.add_argument("--silent", type=int, default=12, help="silent channels (default 12)")
    parser.add_argument(
        "--silent-modes",
        default=",".join(ACTIVE),
        help=f"comma-separated modes the silent channels take in turn, of {','.join(SILENT_MODES)} "
        f"(default {','.join(ACTIVE)})",
    )
    parser.add_argument("--by-mode", action="store_true", help="also report each silent mode's visits and skips")
    parser.add_argument(
        "--max-visit-ms", type=int, default=8000, help="--scan-max-visit-ms for dsd-neo, 0 for none (default 8000)"
    )
    parser.add_argument("--seconds", type=float, default=600.0, help="run length (default 600)")
    parser.add_argument("--seed", type=int, default=1, help="noise and schedule seed (default 1)")
    parser.add_argument(
        "--jitter", type=float, default=0.0, help="move each call's start by up to this many seconds (default 0)"
    )
    parser.add_argument("--out", help="directory for the lists, logs and results")
    parser.add_argument("--serve", type=int, metavar="PORT", help="serve the scene on this loopback port only")
    parser.add_argument("--summary", nargs="+", metavar="DIR", help="print one table over these runs' results")
    parser.add_argument("--rescore", action="store_true", help="score the run in --out again without running it")
    parser.add_argument("--analyze", metavar="LOGCAT", help="score a --serve run in --out from a frontend's logcat")
    parser.add_argument("extra", nargs="*", help="extra dsd-neo arguments, after --")
    args = parser.parse_args()
    if args.summary:
        return args
    if not args.out:
        parser.error("give --out")
    if not args.dmr_synth_gen:
        parser.error("give --dmr-synth-gen")
    if not (args.serve or args.rescore or args.analyze or args.dsd):
        parser.error("give --dsd, or --serve PORT")
    if args.silent < 1:
        parser.error("--silent must be at least 1")
    args.silent_modes = tuple(m.strip() for m in args.silent_modes.split(",") if m.strip())
    if not args.silent_modes or any(m not in SILENT_MODES for m in args.silent_modes):
        parser.error(f"--silent-modes takes modes of {','.join(SILENT_MODES)}")
    if args.scan == "untyped" and args.silent_modes != ACTIVE:
        parser.error(
            "--scan untyped runs every row under -ft (DMR and P25 only) from a map with no mode column: "
            "--silent-modes applies to --scan typed and --scan trunk"
        )
    # Only a run about to start: a saved one (--rescore, --analyze) is scored with the map it ran (apply_saved_modes()).
    if not (args.rescore or args.analyze) and args.scan == "trunk" and all(
        channel_mode(c, args.silent_modes) == "dpmr" for c in scene_layout(args.silent) if c.kind == "silent"
    ):
        parser.error(
            "--scan trunk has no dPMR target type, and the silent modes give every silent channel dPMR: no silent "
            "channel would run; give another silent mode first, or more silent channels"
        )
    reception.ARGS = argparse.Namespace(dsd=args.dsd, dmr_synth_gen=args.dmr_synth_gen)
    return args


def main():
    args = parse_args()
    if args.summary:
        results = []
        for out_dir in args.summary:
            with open(os.path.join(out_dir, "result.json"), encoding="utf-8") as handle:
                results.append(json.load(handle))
        print(summary_table(results))
        if any("silent_by_mode" in r for r in results):
            print()
            print(by_mode_table(results))
        return
    if args.serve:
        serve(args)
        return
    if args.rescore or args.analyze:
        with open(os.path.join(args.out, "run.json"), encoding="utf-8") as handle:
            record = report_options(json.load(handle), args)
        if args.rescore and not args.analyze and record["scan"] == "frontend" and DEVICE_SHIFT not in record:
            raise SystemExit(
                f"{args.out} is a frontend run never scored with --analyze: its journal is on the device's clock, "
                "whose shift comes from the logcat; score it with --analyze LOGCAT first"
            )
        channels = scene_channels(record["silent"], record["level"], record["seed"], record["jitter_s"])
        apply_saved_modes(channels, os.path.abspath(args.out))
        if args.analyze:
            analyze(args, record, channels)
        else:
            print_result(score(record, channels, os.path.abspath(args.out)))
        return
    record, channels = run(args)
    print_result(score(record, channels, os.path.abspath(args.out)))
    if record["exit"] not in (0, -15):
        raise SystemExit(f"dsd-neo exited {record['exit']}")


if __name__ == "__main__":
    main()
