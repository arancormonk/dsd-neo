# SPDX-License-Identifier: GPL-3.0-or-later
"""A decode preset and -s start an audio file on the symbol timing it runs at (issue #1027).

The symbol timing is kept in 48 kHz units until the input opens, and a preset with one symbol rate starts on its own.
Each command below decoded nothing before:

- `-fi -fs`, `-f2 -fs`, `-fn -fs`: DMR inherited the timing of the preset before it (20 or 8 samples per symbol);
- `-fs -s 11025` on a 48 kHz WAV: the timing was scaled to 11025 Hz, then back from the header's rate, as 9;
- `-fn`: NXDN96 started on NXDN48's 20 samples per symbol.

The captures' discriminator audio (-6, from --iq-replay) is decoded with the plain preset and with each of those, and
the decoded protocol lines must be the same.
"""
import argparse
from pathlib import Path
import os
import re
import subprocess
import tempfile
import wave

# (fixture, pattern of a decoded payload line, plain options, the least lines it decodes, the options that must match it)
CASES = [
    ("dmr_voice", re.compile(r"Sync: .*DMR .*Color Code=01"), ["-fs"], 40,
     [["-fi", "-fs"], ["-f2", "-fs"], ["-fn", "-fs"], ["-fs", "-s", "11025"], ["-s", "22050", "-fs"],
      ["-fs", "-s", "96000"]]),
    ("nxdn96", re.compile(r"Sync: .*NXDN96 .*RAN 00"), ["-fa"], 30, [["-fn"], ["-fi", "-fn"], ["-fn", "-s", "11025"]]),
]
STAMP = re.compile(r"\d\d:\d\d:\d\d(\.\d+)?")
COLOR = re.compile(r"\x1b\[[0-9;]*m")
SANITIZER = re.compile(r"AddressSanitizer|UndefinedBehaviorSanitizer|ThreadSanitizer|runtime error:")


def decoder_environment(cwd):
    """The decoders' environment. When a file input ends, the engine falls back to the PulseAudio input, by design,
    and libpulse then makes its runtime folder: in TMPDIR when XDG_RUNTIME_DIR is unset (as on CI runners), where it
    would be left behind. PULSE_RUNTIME_PATH puts it in this test's own temporary folder, which goes with it, and a
    server that does not exist keeps it from a desktop's real sound server and from starting one."""
    runtime = Path(cwd) / "pulse-runtime"
    environment = dict(os.environ, PULSE_RUNTIME_PATH=str(runtime), PULSE_SERVER=f"unix:{runtime / 'no-server'}")
    environment.pop("DSD_NEO_CONFIG", None)
    return environment


def decoded(binary, options, source, cwd, pattern):
    result = subprocess.run([binary, "--frontend", "none", *options, "-o", "null", "-i", source], cwd=cwd,
                            env=decoder_environment(cwd), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=120, check=False)
    text = result.stdout.decode(errors="replace")
    assert not SANITIZER.search(text), text
    return [STAMP.sub("T", COLOR.sub("", line)) for line in text.splitlines() if pattern.search(COLOR.sub("", line))]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("fixtures")
    args = parser.parse_args()
    binary = str(Path(args.binary).resolve())
    fixtures = Path(args.fixtures).resolve()
    with tempfile.TemporaryDirectory(prefix="dsd-pcm-timing-") as temporary:
        for fixture, pattern, plain, least, others in CASES:
            raw = Path(temporary) / (fixture + "_raw.wav")
            made = subprocess.run([binary, "--frontend", "none", "-fa", "--iq-replay",
                                   str(fixtures / (fixture + ".iq.json")), "-o", "null", "-6", str(raw)],
                                  cwd=temporary, env=decoder_environment(temporary), capture_output=True, timeout=120,
                                  check=False)
            assert made.returncode == 0 and raw.exists(), made.stdout + made.stderr
            with wave.open(str(raw)) as recording:
                assert recording.getframerate() == 48000 and recording.getnchannels() == 1
            want = decoded(binary, plain, str(raw), temporary, pattern)
            assert len(want) >= least, f"{fixture}: {' '.join(plain)} decoded too little:\n" + "\n".join(want)
            for options in others:
                got = decoded(binary, options, str(raw), temporary, pattern)
                assert got == want, (f"{fixture}: {' '.join(options)} decodes {len(got)} lines, "
                                     f"{' '.join(plain)} {len(want)}")
            print(fixture, "OK", len(want), "lines,", len(others), "option sets")
    print("PCM START TIMING OK")


if __name__ == "__main__":
    main()
