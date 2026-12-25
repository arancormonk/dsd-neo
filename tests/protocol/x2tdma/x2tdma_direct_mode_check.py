# SPDX-License-Identifier: GPL-3.0-or-later
"""X2-TDMA direct-mode voice through the real frame sync (X2TDMA_DIRECT_MODE).

A direct-mode transmission carries its sync word on burst A of each voice superframe and nothing in the other
timeslot, so no later sync word corroborates a superframe: the next superframe's sync following it with no hunt gap
(exactly 24 symbols after the decoder finished reading it) is what does. Its voice plays only once a superframe of the
transmission was corroborated that way, and from then on through the call, a hunt gap included (x2tdma_voice.c).

The script writes float symbol files (one native-order float per symbol at the nominal levels) holding superframes of
encoded AMBE voice frames, with clear embedded signalling, between random symbols, decodes them with
`dsd-neo -fx -i <file>.sym -Z`, and counts the AMBE frames the vocoder decoded and checks the 49 bits each decoded to
against the frame sent:
- one lone superframe: no frame;
- eight superframes back to back: all but the first, 7 x 18 frames, which needs the frame sync to land the chain gap;
- the same with a 48-symbol hunt gap after the fourth: still 7 x 18, the transmission being corroborated already, and
  every frame as sent. The first burst after the gap is decoded partly from before its sync word, from the dibits the
  frame sync re-read from the symbol history at the sync: the hunt keeps only each symbol's sign, so read from where
  it wrote them, the first frame and half of the second decoded wrong;
- the chain again with the level halved from the third superframe's sync word on (a fade or an AGC step): the dibits
  before that sync word were read by the second superframe's decoder on the thresholds that fitted them, and decode as
  it read them. Sliced again on the thresholds the half-level sync word sets, inner symbols read as outer.
"""
import random
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

# The sync word the decoder reads as an X2-TDMA voice burst in this file's polarity (the frame sync names it -X2-TDMA).
SYNC = "131331111333333311111131"
LEVELS = (1.0, 3.0, -1.0, -3.0)
FRAMES_PER_SUPERFRAME = 18
# Voiced AMBE 3600x2450 frames: the 49 bits, and the 36 dibits of the encoded frame in the order they are sent, as the
# decoder reads them (mbe_encodeAmbe3600x2450Frame(), then the AMBE 2450 interleave). Frame n of the file carries
# VOICE[n % 4].
VOICE = (
    ("0010000010100000000010000000001000000000100000000", "001020020000021232133000201020302012"),
    ("0001000001001000000000100000000001000000000010000", "100201201012121002200010202110301010"),
    ("0100000100010000000000000100000000010000000001000", "123202121310022002021030222001203000"),
    ("0000101000000100000001000000000100000000010000000", "011000123210320210100310102010200000"),
)


def voice_hex(frame):
    """The frame's 49 bits as -Z prints them: MSB first, shifted to fill 56 bits."""
    return f"{int(VOICE[frame % len(VOICE)][0], 2) << 7:014X}"


class Stream:
    def __init__(self, seed):
        self.rng = random.Random(seed)
        self.symbols = []
        self.frames = 0

    def noise(self, count):
        self.symbols += [self.rng.choice(LEVELS) for _ in range(count)]

    def dibits(self, dibits):
        # The file's polarity is inverted against the decoder's (it names the sync -X2-TDMA): a dibit the decoder reads
        # as d is sent at the level of d with its high bit flipped.
        self.symbols += [-LEVELS[int(d)] for d in dibits]

    def burst(self, sync):
        # CACH, three AMBE frames around the sync word or embedded signalling (all zeros: clear, no encryption
        # indicator), 144 symbols: the first frame and half of the second, the sync position, the rest.
        voice = "".join(VOICE[(self.frames + i) % len(VOICE)][1] for i in range(3))
        self.frames += 3
        self.symbols += [LEVELS[0]] * 12
        self.dibits(voice[:54])
        if sync:
            self.symbols += [-3.0 if c == "1" else 3.0 for c in SYNC]
        else:
            self.dibits("0" * 24)
        self.dibits(voice[54:])

    def superframe(self):
        for k in range(6):
            self.burst(k == 0)
            self.noise(144)  # the silent other timeslot

    def write(self, path):
        path.write_bytes(struct.pack(f"={len(self.symbols)}f", *self.symbols))


def decode(binary, directory, name, stream):
    path = directory / f"{name}.sym"
    stream.write(path)
    result = subprocess.run([binary, "--frontend", "none", "-fx", "-i", str(path), "-o", "null", "-Z"],
                            capture_output=True, text=True, errors="replace", timeout=120, check=False)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    assert not re.search(r"AddressSanitizer|UndefinedBehaviorSanitizer|runtime error:", output), output
    syncs = len(re.findall(r"Sync: [+-]X2-TDMA .*VOICE", output))
    decoded = re.findall(r"^ *AMBE ([0-9A-F]+) err", output, re.MULTILINE)
    return syncs, decoded


def case(binary, directory, name, superframes, gap_after=None, gap=0, step_at=None):
    stream = Stream(7)
    stream.noise(3000)
    step = None
    for i in range(superframes):
        if gap_after is not None and i == gap_after:
            stream.noise(gap)
        if step_at is not None and i == step_at:
            step = len(stream.symbols) + 12 + 54  # the superframe's first sync word, after its CACH and 54 dibits
        stream.superframe()
    stream.noise(3000)
    if step is not None:
        stream.symbols[step:] = [0.5 * level for level in stream.symbols[step:]]
    syncs, decoded = decode(binary, directory, name, stream)
    return syncs, len(decoded), decoded


def main():
    binary = sys.argv[1]
    with tempfile.TemporaryDirectory(prefix="dsd-x2tdma-direct-") as temporary:
        directory = Path(temporary)
        syncs, frames, _ = case(binary, directory, "lone", 1)
        assert syncs == 1 and frames == 0, f"lone superframe: {syncs} syncs, {frames} frames"
        # Every superframe but the first plays whole: frames 18 to 143 of the file, in order.
        sent = [voice_hex(n) for n in range(FRAMES_PER_SUPERFRAME, 8 * FRAMES_PER_SUPERFRAME)]
        for name, gap_after, gap, step_at in (("chained", None, 0, None), ("gap", 4, 48, None),
                                              ("level step", None, 0, 2)):
            syncs, frames, decoded = case(binary, directory, name, 8, gap_after=gap_after, gap=gap, step_at=step_at)
            assert syncs == 8 and frames == 7 * FRAMES_PER_SUPERFRAME, f"{name}: {syncs} syncs, {frames} frames"
            wrong = [(n + FRAMES_PER_SUPERFRAME, got, want)
                     for n, (got, want) in enumerate(zip(decoded, sent, strict=True)) if got != want]
            assert not wrong, f"{name}: frames decoded other than sent (frame, decoded, sent): {wrong}"
    print("X2TDMA_DIRECT_MODE: OK")


if __name__ == "__main__":
    main()
