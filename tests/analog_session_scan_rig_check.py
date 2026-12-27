# SPDX-License-Identifier: GPL-3.0-or-later
"""A -Y scan's digital row on an analog session decodes (issue #1195).

The paced rtl_tcp scene of trunk_scan_simplex_rig_check.py plays one YSF transmission (ysf_synth, over and over) on the
only row of a channel map, mode ysf, for a session started with an analog preset at the 48 kHz DSP bandwidth. Each leg
is a run of its own, side by side:

  carrier     -fA, opened on the row's own frequency: the carrier holds the monitor open from the start. The scan has
              to enter its first row all the same.
  quiet       -fA, opened on a silent frequency with a squelch that closes: the row is entered as ever, and has to be
              decoded on the digital receive path, not from the monitor's audio.
  am          -fM, as carrier.

A leg passes once the decoder has printed MIN_FRAMES YSF frames whose FICH passed its CRC, and as many voice frames for
each as a V/D mode 2 frame carries, after its retune onto the row. An I/Q replay cannot run this: it refuses retunes, so
it never enters a row. Each leg ends as soon as it has passed (about 5 s), or fails after --seconds.

Usage: analog_session_scan_rig_check.py DSD_NEO FIXTURE_DIR [--seconds S]
Exit 0 on success, 1 on a failed check, 77 when numpy is missing (the rig needs it). Serves the loopback interface
only and never opens hardware.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
import time

try:
    import trunk_scan_simplex_rig_check as rig
except ImportError as missing:
    if missing.name != "numpy":
        raise
    print(f"SKIP: the scan rig needs numpy, which {sys.executable} does not have")
    sys.exit(77)

DSP_KHZ = 48
CAPTURE_HZ = 1536000
MIN_FRAMES = 10
VOICE_PER_FRAME = 5
LANDED = "Retune applied: "
# The frame type prints only from a FICH whose CRC passed (ysf_print_fich_type()).
FRAME = re.compile(r"Sync: \+YSF +V/D2 ")
VOICE = re.compile(r"^ ?(?:.* )?AMBE [0-9A-F]{14} ")
LEGS = (("carrier", "-fA", True), ("quiet", "-fA", False), ("am", "-fM", True))


def count_after_landing(output):
    """(YSF frames, voice frames) among the lines printed after the first retune."""
    lines = [line for _t, line in list(output)]
    start = next((i for i, line in enumerate(lines) if LANDED in line), len(lines))
    after = lines[start:]
    return sum(1 for line in after if FRAME.search(line)), sum(1 for line in after if VOICE.search(line))


def run_leg(args, preset, on_row, work):
    """(the counts, the decoder's exit code, its output) of one leg."""
    row = rig.Row(0, ("ysf", "ysf", "ysf_synth", 1, "air", "", {}), args.fixture_dir)
    silent = rig.Row(1, ("silent", "nfm", None, 0, None, "", {}), args.fixture_dir)
    scene = rig.RigScene([row, silent], seed=1195)
    row.scene = silent.scene = scene
    row.at_rate(CAPTURE_HZ)  # before the run: on the paced source's thread it would stall the stream
    start = row.frequency if on_row else silent.frequency
    scene.frequency = start
    (work / "map.csv").write_text(f"channel,frequency_hz,mode\n1,{row.frequency},ysf\n", encoding="utf-8")
    cmd = [str(Path(args.dsd).resolve()), "--no-config", "--frontend", "none"]
    cmd += ["-i", f"rtltcp:127.0.0.1:{scene.port}:{start}:0:0:{DSP_KHZ}", "-o", "null"]
    cmd += [preset, "-Y", "-C", "map.csv", "-t", "1", "-Z"]
    if not on_row:
        cmd += ["--squelch", "-45"]
    env = {k: v for k, v in os.environ.items() if not k.startswith("DSD_NEO_")}
    output = []
    scene.thread.start()
    proc = subprocess.Popen(cmd, cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    reader = threading.Thread(target=rig.stamp_output, args=(proc.stdout, output), daemon=True)
    reader.start()
    try:
        deadline = time.monotonic() + args.seconds
        while proc.poll() is None and time.monotonic() < deadline:
            if passed(count_after_landing(output)):
                break
            time.sleep(0.2)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        reader.join(timeout=5)
        scene.close()
    return count_after_landing(output), proc.returncode, "\n".join(line for _t, line in output)


def passed(counts):
    frames, voice = counts
    return frames >= MIN_FRAMES and voice >= MIN_FRAMES * VOICE_PER_FRAME


def check_leg(args, leg):
    name, preset, on_row = leg
    failures = []
    with tempfile.TemporaryDirectory(prefix="analog-scan-rig-") as scratch:
        counts, code, text = run_leg(args, preset, on_row, Path(scratch).resolve())
    print(f"{name}: {counts[0]} YSF frames, {counts[1]} voice frames after the row's retune")
    if not passed(counts):
        landed = "after its retune" if LANDED in text else "and never tuned to its row"
        failures.append(f"{name} ({preset}): {counts[0]} YSF frames and {counts[1]} voice frames {landed}")
    if rig.SANITIZER.search(text):
        failures.append(f"{name}: sanitizer report in the decoder's output")
    if code not in (0, -15):
        failures.append(f"{name}: the decoder exited with {code}")
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dsd")
    parser.add_argument("fixture_dir", type=Path)
    parser.add_argument("--seconds", type=float, default=60.0, help="the longest a leg may take (default 60)")
    args = parser.parse_args()
    with ThreadPoolExecutor(max_workers=len(LEGS)) as pool:
        # A leg that raises fails the run here, as its result is read.
        failures = [failure for found in pool.map(lambda leg: check_leg(args, leg), LEGS) for failure in found]
    for failure in failures:
        print(f"FAIL: {failure}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
