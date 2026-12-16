# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay ysf_header_synth (tools/build_iq_fixtures.py, YSF_HEADER_NAME) and check that each transmission's header frame
was taken with both callsign blocks (issue #1056).

The fixture is two YSF transmissions that open on a header frame with no preamble, after receiver noise with no carrier,
each followed by three V/D mode 2 frames. The decoder's frame lines are joined across the notices and warnings it may
print inside them, and the check needs: exactly two headers, one naming SRC TEST01 and one TEST02, each with its
downlink and uplink fields (CSD2); six communications frames; exactly eight YSF syncs, one per frame sent; and no FICH
that failed its FEC or CRC (a sync matched on the noise would show one)."""

import argparse
import re
import subprocess
import sys

TIMESTAMP = re.compile(r"^\d\d:\d\d:\d\d ")
YSF_SYNC = re.compile(r"Sync: [+-]YSF")
OUTSIDE = re.compile(r"^(WARNING|NOTICE|IQ replay|soft stopping)")


def frame_records(text):
    """Each YSF frame's output: its sync line and the lines after it up to the next timestamped line."""
    records, current = [], None
    for line in re.sub(r"\x1b\[[0-9;]*m", "", text).splitlines():
        if TIMESTAMP.match(line):
            current = [line] if YSF_SYNC.search(line) else None
            if current is not None:
                records.append(current)
            continue
        if current is not None and not OUTSIDE.match(line):
            current.append(line)
    return [" ".join(record) for record in records]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("fixture")
    args = parser.parse_args()
    result = subprocess.run(
        [args.binary, "-fy", "--frontend", "none", "--iq-replay", args.fixture, "-o", "null"],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=100,
        check=False,
    )
    records = frame_records(result.stdout + result.stderr)
    headers = [r for r in records if " HC " in r]
    failures = []
    for source in ("TEST01", "TEST02"):
        named = [r for r in headers if re.search(r"SRC: " + source + r"\b", r)]
        if len(named) != 1:
            failures.append(f"header naming {source}: {len(named)}, expected 1")
        elif "D/L:" not in named[0] or "U/L:" not in named[0]:
            failures.append(f"header naming {source} lost its CSD2: {named[0]}")
    if len(headers) != 2:
        failures.append(f"headers: {len(headers)}, expected 2")
    communications = [r for r in records if re.search(r" CC FN: \d/8", r)]
    if len(communications) != 6:
        failures.append(f"communications frames: {len(communications)}, expected 6")
    if len(records) != 8:
        failures.append(f"YSF syncs: {len(records)}, expected 8")
    fich_failed = [r for r in records if "FICH (" in r]
    if fich_failed:
        failures.append(f"frames whose FICH failed: {len(fich_failed)}")
    if result.returncode != 0:
        failures.append(f"decoder exit status {result.returncode}")
    output = result.stdout + result.stderr
    if "runtime error:" in output or "Sanitizer" in output:
        failures.append("sanitizer report in the decoder's output")
    for record in records:
        print(record)
    if failures:
        for failure in failures:
            print("FAIL: " + failure)
        return 1
    print("PASS: both headers with both callsign blocks, 6 communications frames, 8 syncs")
    return 0


if __name__ == "__main__":
    sys.exit(main())
