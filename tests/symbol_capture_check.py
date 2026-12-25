# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay a generated I/Q fixture and compare the decoder's symbol decisions with the dibits the generator sent.

The decoder writes every symbol it decides to a -c capture (DSDNSYM2: a 16-byte header, then 10-byte records whose
first byte holds the dibit). The capture is aligned to <fixture>.dibits by the lag with the most agreement, and each
frame the transmission sent after the first --skip-frames (acquisition) and before the last (whose final symbols the
end of the clip cuts out of the filters) is checked outside its sync word, which the hunt records by sign only: a frame
is clean when every one of those symbols matches. The check passes when at
least --min-clean of those frames are clean (and, with --expect-frames, exactly that many frames were checked), and
prints the count either way.

A .dibits file of several lines holds several transmissions, one a line: each is aligned on its own, after the one
before it (the decoder's symbol count across the gap between them is the hunt's), and its frames are checked as a
single transmission's are, from --skip-frames on and, with --check-frames, at most that many of them. --skip-frames
may give one count per transmission, comma-separated (the last applies to any after it). A fixture with carrier after
its last frame, which the filters read whole, checks that frame too with --check-last."""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile

MAGIC = b"DSDNSYM2"
HEADER_SIZE = 16
RECORD_SIZE = 10
ALIGN_SYMBOLS = 2000
MAX_LAG = 400
MAX_GAP = 2000  # symbols the hunt may decide between one transmission's end and the next one's start
REFINE_LAG = 16  # symbols either side of a transmission's placement its checked frames may settle it


def read_capture(path):
    with open(path, "rb") as handle:
        data = handle.read()
    if data[: len(MAGIC)] != MAGIC:
        raise SystemExit(f"{path}: not a DSDNSYM2 symbol capture")
    body = data[HEADER_SIZE:]
    return [body[i] & 3 for i in range(0, len(body) - RECORD_SIZE + 1, RECORD_SIZE)]


def best_lag(got, sent, first=0, last=MAX_LAG, start=0, limit=None):
    """The offset of the sent stream's first symbol in the capture, searched from @p first to @p last, matched on the
    sent symbols from @p start on, at most @p limit of them."""
    part = sent[start:] if limit is None else sent[start : start + limit]
    align = min(ALIGN_SYMBOLS, len(part))
    best = None
    for lag in range(first, last + 1):
        window = got[lag + start : lag + start + align]
        if len(window) < align:
            break
        agree = sum(1 for a, b in zip(window, part, strict=False) if a == b)
        if best is None or agree > best[0]:
            best = (agree, lag)
    if best is None:
        raise SystemExit("the capture is shorter than the alignment window")
    return best[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("fixture", help="the fixture's .iq.json; its dibits are read from <name>.dibits beside it")
    parser.add_argument("--mode", required=True, help="the decoder's frame type flags, space-separated")
    parser.add_argument("--frame", type=int, required=True, help="symbols per frame")
    parser.add_argument("--sync", type=int, required=True, help="sync symbols at the start of each frame")
    parser.add_argument(
        "--skip-frames",
        default="2",
        help="frames left to acquisition, or one count per transmission, comma-separated",
    )
    parser.add_argument("--min-clean", type=float, required=True, help="fraction of checked frames that must be clean")
    parser.add_argument(
        "--check-frames",
        type=int,
        help="check at most this many frames of each transmission after the skipped ones",
    )
    parser.add_argument(
        "--expect-frames",
        type=int,
        help="the number of frames that must be checked, so a capture cut short cannot pass on the frames it holds",
    )
    parser.add_argument(
        "--check-last",
        action="store_true",
        help="check each transmission's last frame too (the fixture holds carrier after it)",
    )
    args = parser.parse_args()
    skips = [int(x) for x in str(args.skip_frames).split(",")]
    # The decoder runs in the work folder: the paths given stay the caller's (a bare name is looked up on PATH).
    if os.path.dirname(args.binary) == "":
        found = shutil.which(args.binary)
        if found is None:
            raise SystemExit(f"{args.binary}: not found on PATH")
        args.binary = found
    args.binary = os.path.abspath(args.binary)
    args.fixture = os.path.abspath(args.fixture)

    dibits_path = args.fixture[: -len(".iq.json")] + ".dibits"
    with open(dibits_path, encoding="ascii") as handle:
        segments = [[int(c) for c in line.strip()] for line in handle if line.strip()]
    with tempfile.TemporaryDirectory(prefix="dsd-symbol-check-") as work:
        capture = os.path.join(work, "symbols.bin")
        cmd = [args.binary, "--frontend", "none", *args.mode.split(), "--iq-replay", args.fixture, "-o", "null"]
        # None of the caller's settings: no DSD_NEO_* override, and no config file of theirs read or autosaved.
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith("DSD_NEO_")}
        env.update({"HOME": work, "XDG_CONFIG_HOME": work, "APPDATA": work})
        run = subprocess.run(
            cmd + ["-c", capture], capture_output=True, text=True, timeout=120, check=False, cwd=work, env=env
        )
        if run.returncode != 0:
            print(run.stderr[-4000:])
            raise SystemExit(f"decoder exited with {run.returncode}")
        if "runtime error:" in run.stderr or "Sanitizer" in run.stderr:
            print(run.stderr[-4000:])
            raise SystemExit("sanitizer report")
        got = read_capture(capture)

    checked = 0
    clean = 0
    dirty = []
    lags = []
    frame_base = 0
    search_from, search_to = 0, MAX_LAG
    for index, sent in enumerate(segments):
        skip_frames = skips[min(index, len(skips) - 1)]
        frames = len(sent) // args.frame
        last = frames if args.check_last else frames - 1
        if args.check_frames is not None:
            last = min(last, skip_frames + args.check_frames)
        # The transmission is placed on all of it, so a frame that repeats elsewhere cannot place it. With
        # --check-frames the frames checked then settle the lag within REFINE_LAG symbols, so a symbol the grid slipped
        # in a frame skipped or after them does not move them.
        lag = best_lag(got, sent, search_from, search_to)
        if args.check_frames is not None and last > skip_frames:
            start = skip_frames * args.frame
            lag = best_lag(
                got, sent, max(0, lag - REFINE_LAG), lag + REFINE_LAG, start, (last - skip_frames) * args.frame
            )
        lags.append(lag)
        for frame in range(skip_frames, last):
            start = frame * args.frame
            body = range(start + args.sync, start + args.frame)
            if lag + body[-1] >= len(got):
                break
            checked += 1
            errors = sum(1 for k in body if got[lag + k] != sent[k])
            if errors == 0:
                clean += 1
            else:
                dirty.append(f"{frame_base + frame}:{errors}")
        frame_base += frames
        search_from = lag + len(sent)
        search_to = search_from + MAX_GAP
    where = ", ".join(str(lag) for lag in lags)
    print(f"aligned at symbol {where}; {clean} of {checked} frames clean outside the sync word")
    if dirty:
        print("frames with symbol errors (frame:errors): " + " ".join(dirty))
    if args.expect_frames is not None and checked != args.expect_frames:
        print(f"FAILED: checked {checked} frames, expected {args.expect_frames}")
        return 1
    if checked == 0 or clean < args.min_clean * checked:
        print(f"FAILED: need at least {args.min_clean:.0%} of the checked frames clean")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
