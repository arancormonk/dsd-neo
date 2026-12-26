# SPDX-License-Identifier: GPL-3.0-or-later
"""DMR receptions that end under a voice reader, end to end (issue #1176).

The repeater burst loop reads one 144-symbol window after another, with its own slot order and burst counts. When the
stream it counted on ended (a retune, a replay starting over), it read on: the next system's bursts went to the wrong
slot or decoded at the old call's position, and one taken for burst F published the left call's talkgroup.

Break: a symbol capture holds system Y's calls from inside a superframe, noise, then system X's up to inside a
superframe. Looped (-~), its second pass starts with a break in the stream under X's calls. The first pass read the same
symbols from a cold start, so both passes must decode alike, to the frame. Y starts and X stops at bursts of every slot
phase, on one 144-symbol grid or on two, under one colour code or two; the MS reader has the same cases.

Splice: Y follows X at once on the same grid, in the other slot order, with no break. Only the bursts read before two
TACTs told the order apart may go to the wrong slot.

Recording: the voice Y sends before its own identity is read is not X's call's, whose recording ends with X, and an encrypted
call's voice is not recorded before its LC says so.

Slot preference: a call on slot 2 that starts right after the loop ended under a call on slot 1 is heard whichever slot is
preferred.
"""
import argparse
import json
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import wave

SAMPLES = 10  # a symbol at 48 kHz
BURST = 144
FIRST_BURST = 960  # the generator's symbols before its first burst
HEADER = 20  # slot 1's voice LC header, after 0.6 s of lead, by burst
SUPERFRAME = 12 * BURST
SYNC_AT = 66
SYNCS = {"bs": "313333111331131131331131", "ms": "311131133313133331131113"}  # data syncs, by sign
COMMON = ("-t", "6", "--pulse", "rc", "--snr", "60")
X_CALLS = ("--cc", "1", "--tg", "100", "--src", "1001", "--voice-t0", "17.9")
Y_CALLS = ("--tg", "200", "--src", "2001", "--voice-t0", "3.3")


def generate(generator, root, name, kind, options):
    """The signal's dibits from its first burst on, and its voice frames as the decoder prints them: slot to burst."""
    result = subprocess.run([generator, "-o", f"{name}.wav", "-e", f"{name}.exp", *COMMON, *options],
                            cwd=root, capture_output=True, text=True, timeout=60, check=False)
    assert result.returncode == 0, result.stdout + result.stderr
    with wave.open(str(root / f"{name}.wav")) as source:
        samples = struct.unpack(f"<{source.getnframes()}h", source.readframes(source.getnframes()))
    # The raised cosine's audio at a symbol's centre is its level, and a sync word is all outer symbols: the centre is
    # where the header's data sync reads as one, at the steadiest level.
    begin = FIRST_BURST * SAMPLES
    best = None
    for phase in range(SAMPLES):
        sync = [samples[begin + phase + (HEADER * BURST + SYNC_AT + i) * SAMPLES] for i in range(24)]
        level = sum(abs(s) for s in sync) / 24
        if "".join("3" if s < 0 else "1" for s in sync) == SYNCS[kind]:
            spread = max(abs(abs(s) - level) for s in sync)
            best = min(best or (spread, phase, level), (spread, phase, level))
    assert best is not None, f"{name}: no data sync at the header"
    _, phase, level = best
    third = level / 3
    dibits = bytes((2 if s < 0 else 0) | (1 if abs(s) > 2 * third else 0) for s in samples[begin + phase::SAMPLES])
    # Each slot's superframe 0 begins at its first voice sync; the slot's bursts are two apart.
    voice = "".join("1" if c == "3" else "3" for c in SYNCS[kind])
    first = {}
    for burst in range(len(dibits) // BURST):
        sync = dibits[burst * BURST + SYNC_AT:burst * BURST + SYNC_AT + 24]
        if "".join("3" if d & 2 else "1" for d in sync) == voice:
            first.setdefault(burst % 2 + 1, burst)
    frames = {}
    for line in (root / f"{name}.exp").read_text().splitlines():
        if not line.startswith("#"):
            slot, superframe, vc, _, bits = line.split()[:5]
            slot = int(slot)
            frames.setdefault(bits, {})[slot] = first[slot] + 2 * (6 * int(superframe) + int(vc) - 1)
    return dibits, frames


def run(binary, root, name, dibits, extra=(), passes=1):
    """The decoder's lines for each pass over the capture, without their clock."""
    capture = root / f"{name}.bin"
    capture.write_bytes(dibits)
    loop = ("-~",) if passes > 1 else ()
    command = [binary, "--frontend", "none", "-o", "null", "-fs", "-Z", "-i", capture.name, *loop, *extra]
    # No user configuration: it would change what is decoded, and the decoder's save on exit would overwrite it.
    environment = {key: value for key, value in os.environ.items() if key != "DSD_NEO_CONFIG"}
    decoder = subprocess.Popen(command, cwd=root, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=environment)
    done = [[]]
    try:
        for raw in decoder.stderr:
            line = raw.decode("utf-8", "replace")
            if line.startswith("End of"):
                done.append([])
                if passes > 1 and len(done) > passes:  # a looped capture has no end
                    break
            else:
                done[-1].append(re.sub(r"\x1b\[[0-9;]*m|^\d\d:\d\d:\d\d ", "", line).rstrip())
    finally:
        if passes > 1 or sys.exc_info()[0] is not None:
            decoder.kill()
        decoder.wait()
        decoder.stderr.close()
    text = "\n".join("\n".join(lines) for lines in done)
    assert not re.search(r"AddressSanitizer|UndefinedBehaviorSanitizer|ThreadSanitizer|runtime error:", text), text
    assert passes > 1 or decoder.returncode == 0, f"{name}: exit {decoder.returncode}\n{text[-4000:]}"
    assert len(done) > passes, f"{name}: the decoder stopped after {len(done) - 1} passes ({decoder.returncode})\n{text[-4000:]}"
    return done[:passes]


def decoded(lines):
    """What a pass decoded, in order: ("frame", slot, bits) and ("call", talkgroup); MS frames are slot 1's."""
    found, slot, held = [], 1, 0
    for line in lines:
        if "Sync:" in line:
            slot = 2 if "[SLOT2]" in line else 1
            mark = re.search(r"\(held(?:, frames? (\d))?", line)
            held = 4 - int(mark.group(1) or 1) if mark else 0  # the burst's three frames, or those from the named one on
        frame = re.search(r"AMBE ([0-9A-F]{14}) err", line)
        if frame and held:
            held -= 1
        elif frame:
            found.append(("frame", slot, frame.group(1)))
        call = re.search(r"(SLOT \d)?\s*TGT=(\d+) SRC=(\d+)", line)
        if call:
            found.append(("call", *call.groups()))
    return found


def right_and_wrong(found, frames):
    """How many decoded frames came on their own slot, and the bursts of those that did not."""
    slots = [(entry[1], frames[entry[2]]) for entry in found if entry[0] == "frame" and entry[2] in frames]
    return sum(slot in own for slot, own in slots), [min(own.values()) for slot, own in slots if slot not in own]


def break_case(binary, root, name, x, y, y_from, x_to, seed):
    source = random.Random(seed)
    noise = bytes(source.randrange(4) for _ in range(2000))
    cold, broken = run(binary, root, name, y[y_from:y_from + 4 * SUPERFRAME] + noise + x[:x_to], passes=2)
    cold, broken = decoded(cold), decoded(broken)
    if not any(entry[0] == "frame" for entry in cold):
        return f"{name}: nothing decoded"
    if cold != broken:
        at = next((i for i, pair in enumerate(zip(cold, broken, strict=False)) if pair[0] != pair[1]), min(len(cold), len(broken)))
        return f"{name}: after the break {broken[at:at + 4]}, from a cold start {cold[at:at + 4]} (entry {at})"
    return None


def splice_case(binary, root, name, x, y, frames, x_bursts, y_from):
    y = y[y_from * BURST:y_from * BURST + 4 * SUPERFRAME]
    cold, _ = right_and_wrong(decoded(run(binary, root, f"{name}-cold", y)[0]), frames)
    spliced = decoded(run(binary, root, name, x[:x_bursts * BURST] + y)[0])
    right, wrong = right_and_wrong(spliced, frames)
    # A cold start may find its first burst A one superframe of a slot sooner. Only Y's first burst may be misplaced.
    if cold == 0 or right < cold - 24 or any(burst != y_from for burst in wrong):
        return f"{name}: {right} of Y's frames right and bursts {wrong} on the wrong slot, {cold} right from a cold start"
    return None


def recording_case(binary, root, name, x, y, looped):
    """X's calls end inside a superframe and Y's begin with a voice header, under one colour code: how long X's recordings are, all
    of a talkgroup's together, against those of X alone. A splice's first burst may still go to the old slot."""
    def recorded(part, dibits, passes):
        entries = journal(root / f"{name}-{part}", name, binary, dibits, passes)
        heard = [i for i, (target, _) in enumerate(entries) if target == "200"]
        # A loop plays Y first: X's recordings are those up to Y's of the second pass, the last ones may still be open.
        entries = entries[:heard[1]] if passes > 1 and len(heard) > 1 else entries
        return {t: sum(length for target, length in entries if target == t) for t in ("100", "101")}, len(heard)

    alone, _ = recorded("alone", x, 1)
    both, heard = recorded("both", y + bytes(2000) + x if looped else x + y, 2 if looped else 1)
    spare = 0 if looped else 60
    if alone["100"] == 0 or any((both[t] == 0) != (alone[t] == 0) or both[t] > alone[t] + spare for t in alone):
        return f"{name}: X's recordings last {both} ms, alone {alone}"
    if heard != (2 if looped else 1):  # Y's own voice is recorded again once its LC is read
        return f"{name}: Y's call was recorded {heard} times"
    return None


def journal(home, name, binary, dibits, passes):
    """What the call recordings of a run hold: (talkgroup, milliseconds) in the order they closed."""
    (home / "calls").mkdir(parents=True)
    run(binary, home, name, dibits, ("-P", "-7", "calls", "--wav-journal", "journal"), passes)
    entries = [json.loads(line) for line in (home / "journal").read_text(encoding="utf-8").splitlines()]
    return [(str(entry["target"]), entry["duration_ms"]) for entry in entries if entry.get("type") == "publish"]


def private_case(binary, root, name, looped):
    """An encrypted direct-mode call with no key, met inside a superframe on every pass of a looped capture, the break before it
    under its own voice or X's clear repeater voice: once a pass is over, its voice is held until its own LC, so nothing of it is recorded."""
    # The first pass is a cold start, whose voice before its LC plays as ever: only the passes after it count.
    recorded = [entry for entry in journal(root / name, name, binary, looped, 4) if entry[0] not in ("100", "101")]
    return f"{name}: recorded {recorded}" if len(recorded) > 1 else None


def private_header_case(binary, root, name, x, y):
    """An encrypted call after X's, its header not read: of a direct-mode call once the repeater loop is over, or of a takeover, and
    the call is not recorded as a clear one meanwhile."""
    recorded = [entry for entry in journal(root / name, name, binary, x + y, 1) if entry[0] not in ("100", "101")]
    return f"{name}: recorded {recorded}" if recorded else None


def next_private_case(binary, root, name, x, y):
    """Clear calls whose end was missed or lost in a fade, then encrypted ones in the same slot order, a header first: nothing more is recorded."""
    alone = journal(root / f"{name}-alone", name, binary, x, 1)
    both = journal(root / name, name, binary, x + y, 1)
    return f"{name}: recorded {both}, alone {alone}" if sorted(both) != sorted(alone) else None


def clear_after_private_case(binary, root, name, x, y):
    """Clear calls that take over from encrypted ones, a header first: they are recorded, on nothing left of X's encryption."""
    alone = dict(journal(root / f"{name}-alone", name, binary, y, 1))
    both = dict(journal(root / name, name, binary, x + y, 1))
    if any(both.get(target, 0) < alone[target] - 420 for target in ("200", "201")):  # held until an LC, a superframe at most
        return f"{name}: Y's recordings last {both} ms, alone {alone}"
    return None


def preference_case(binary, root, x, y):
    """X's calls, the last burst three times over, as from a carrier gone dead, which ends the loop, then Y's from slot 2's
    burst A on: the hint X's call left on slot 1 must not silence slot 2."""
    def audio(name, dibits, preferred):
        out = root / f"{name}-{preferred}.wav"
        run(binary, root, f"{name}-{preferred}", dibits, ("-z", preferred, "-w", out.name))
        with wave.open(str(out)) as source:
            count = source.getnframes() * source.getnchannels()
            rate = source.getframerate() * source.getnchannels()
            return struct.unpack(f"<{count}h", source.readframes(source.getnframes())), rate

    ended = x[:55 * BURST] + x[54 * BURST:55 * BURST] * 3
    for preferred in ("0", "1"):
        before, _ = audio("preference-ended", ended, preferred)
        both, rate = audio("preference", ended + y[37 * BURST:48 * BURST], preferred)
        new = both[len(before):]  # what the new call's bursts C to F added
        if len(new) < 0.2 * rate or max(abs(s) for s in new) == 0:
            return f"slot {int(preferred) + 1} preferred: the new call added {len(new)} samples, peak {max(map(abs, new), default=0)}"
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("generator")
    args = parser.parse_args()
    binary, generator = str(Path(args.binary).resolve()), str(Path(args.generator).resolve())
    with tempfile.TemporaryDirectory(prefix="dsd-dmr-stream-break-") as temporary:
        root = Path(temporary)
        both = ("--s1", "voice", "--s2", "voice", "--s2-delay")
        with ThreadPoolExecutor(max_workers=min(4, max(2, os.cpu_count() or 1))) as pool:
            signals = {name: pool.submit(generate, generator, root, name, kind, options) for name, kind, options in (
                ("x", "bs", (*both, "3", *X_CALLS)), ("y1", "bs", (*both, "7", "--cc", "1", *Y_CALLS)),
                ("y2", "bs", (*both, "7", "--cc", "2", *Y_CALLS)), ("mx", "ms", ("--ms", *X_CALLS)),
                ("my1", "ms", ("--ms", "--cc", "1", *Y_CALLS)), ("my2", "ms", ("--ms", "--cc", "2", *Y_CALLS)),
                ("mp", "ms", ("--ms", "--alg", "bp", "--cc", "1", *Y_CALLS)), ("xp", "bs", (*both, "3", "--alg", "aes128", *X_CALLS)),
                ("mq", "ms", ("--ms", "--alg", "bp", "--cc", "2", *Y_CALLS)),
                ("yp", "bs", (*both, "7", "--alg", "bp", "--cc", "1", *Y_CALLS)))}
            signals = {name: future.result() for name, future in signals.items()}
            x, mx = signals["x"][0], signals["mx"][0]
            jobs = []
            for step in range(6):
                y, my = (signals[name + ("1" if step % 2 == 0 else "2")][0] for name in ("y", "my"))
                # Bursts of X's fifth superframe on, the slot phases of X's end and Y's start the same and opposite.
                x_to, y_from = (5 * 12 + 2 * step + step // 3) * BURST, (4 * 12 + 5 * step) * BURST
                jobs.append((break_case, f"grid-{step}", x, y, y_from, x_to, step))
                jobs.append((break_case, f"offgrid-{step}", x, y, y_from + 31 + 19 * step, x_to + 23 * step, step))
                jobs.append((break_case, f"ms-{step}", mx, my, y_from + 37 * step, x_to + 29 * step, step))
            # An MS break right on Y's burst A, in each part of X's superframe the reader reads or skips: its own burst, the
            # other slot's after burst A, and what is read ahead after burst F.
            for x_burst in (59, 60, 61, 69):
                jobs.append((break_case, f"ms-burst-a-{x_burst}", mx, signals["my1"][0], 46 * BURST, x_burst * BURST, 0))
            # A break after which Y's sync comes within the part of X's burst being read.
            jobs.append((break_case, "ms-sync-ahead", mx, signals["my1"][0], 46 * BURST + 24, 60 * BURST + 12, 0))
            jobs.append((break_case, "bs-sync-ahead", x, signals["y1"][0], 46 * BURST + 24, 60 * BURST + 90, 0))
            for step, name in enumerate(("y1", "y2", "y1", "y2")):
                y, frames = signals[name]
                frames = {bits: own for bits, own in frames.items() if bits not in signals["x"][1]}
                jobs.append((splice_case, f"splice-{step}", x, y, frames, 5 * 12 + 5 + 2 * step, 4 * 12 + 2 * step))
            jobs.append((preference_case, x, signals["y1"][0]))
            y, my = (signals[name][0][19 * BURST:49 * BURST] for name in ("y1", "my1"))
            for x_burst in (58, 60):
                jobs.append((recording_case, f"recording-splice-{x_burst}", x[:x_burst * BURST], y, False))
            private = signals["mp"][0][46 * BURST:60 * BURST]
            jobs.append((private_case, "private", private))
            jobs.append((private_case, "private-after-repeater", private + bytes(2000) + x[40 * BURST:60 * BURST]))
            jobs.append((private_header_case, "private-header", x[:180 * BURST], signals["mq"][0][12 * BURST:80 * BURST]))
            for x_burst in (59, 61):
                jobs.append((clear_after_private_case, f"clear-after-private-{x_burst}", signals["xp"][0][:x_burst * BURST],
                             signals["y1"][0][20 * BURST:76 * BURST]))
            # The loop ended on a carrier gone dead and began again on X's next bursts: Y comes before the colour code is proven anew.
            dead = x[:55 * BURST] + x[54 * BURST:55 * BURST] * 3
            jobs.append((recording_case, "recording-relock", dead + x[58 * BURST:61 * BURST],
                         signals["y1"][0][24 * BURST:54 * BURST], False))
            # So after a fade, whose sync loss left X's calls open to be regained.
            jobs.append((recording_case, "recording-regain", x[:55 * BURST] + bytes(2400) + x[58 * BURST:61 * BURST],
                         signals["y1"][0][34 * BURST:69 * BURST], False))
            yp = signals["yp"][0]  # an encrypted call, its header in the burst that ends the loop, after three bursts of X
            jobs.append((private_header_case, "private-takeover", x[53 * BURST:56 * BURST],
                         yp[37 * BURST:38 * BURST] + yp[20 * BURST:70 * BURST]))
            # The next call after one whose end was missed, encrypted: its header comes before the colour code is proven anew.
            jobs.append((next_private_case, "private-next-call", dead, yp[20 * BURST:70 * BURST]))
            jobs.append((next_private_case, "private-after-fade", x[:55 * BURST] + bytes(2400), yp[20 * BURST:70 * BURST]))
            jobs.append((recording_case, "recording-break", x[:60 * BURST], y, True))
            jobs.append((recording_case, "recording-break-ms", mx[:60 * BURST], my, True))
            results = [pool.submit(job[0], binary, root, *job[1:]) for job in jobs]
            failures = [failure for failure in (result.result() for result in results) if failure]
        assert not failures, "\n".join(failures)
        print(f"DMR stream breaks: {len(jobs)} cases OK")


if __name__ == "__main__":
    main()
