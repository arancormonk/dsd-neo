# SPDX-License-Identifier: GPL-3.0-or-later
"""FSK modes decode at a DSP bandwidth under 48 kHz, where the decoder's input is resampled to 48 kHz.

Each committed 48 kHz capture is replayed through the chain an RTL-SDR runs at the narrower bandwidth: a copy of its
sidecar with more half-band decimation and no forced flag. Without the resampler (digital_resample = "off", what auto did
for a chosen bandwidth) DMR at 12 kHz has 2.5 samples per symbol and EDACS at the 24 kHz `-fh` selects 2.5 as well, and
neither decodes a line; P25 C4FM voice at 24 kHz, a whole 5, loses about half its frames.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from start_timing_check import SANITIZER, decoder_environment

# (fixture, options, bandwidth in kHz, pattern of a line that decoded, the least of them, the most without resampling)
CASES = [
    ("dmr_bs_weak", ["-fs"], 12, re.compile(r"Sync: .*DMR .*Color Code=02"), 130, 5),
    ("edacs", ["-fh"], 24, re.compile(r"Site ID \[02\]\[002\]"), 1, 0),
    ("p25p1_c4fm_vc", ["-f1", "-Z"], 24, re.compile(r"IMBE [0-9A-F]+ err = \[0\] \[0\]"), 75, 60),
]

NARROW = "DSP bandwidth is too narrow"


def replay(binary, sidecar, options, resample, cwd):
    """The replay's output under @p resample; the decoder must end with status 0."""
    config = Path(cwd) / f"{resample}.ini"
    config.write_text(f'[input]\ndigital_resample = "{resample}"\n', encoding="utf-8")
    result = subprocess.run([binary, "--frontend", "none", "--config", str(config), *options, "--iq-replay",
                             str(sidecar), "-o", "null"], cwd=cwd, env=decoder_environment(cwd),
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120, check=False)
    text = result.stdout.decode(errors="replace")
    assert result.returncode == 0, f"{sidecar.name} {resample}: exit status {result.returncode}\n{text}"
    assert not SANITIZER.search(text), text
    return text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("fixtures")
    args = parser.parse_args()
    binary = str(Path(args.binary).resolve())
    fixtures = Path(args.fixtures).resolve()
    with tempfile.TemporaryDirectory(prefix="dsdneo-narrow-bandwidth-") as temporary:
        for fixture, options, khz, pattern, least, most_off in CASES:
            meta = json.loads((fixtures / f"{fixture}.iq.json").read_text(encoding="utf-8"))
            shutil.copyfile(fixtures / meta["data_file"], Path(temporary) / meta["data_file"])
            assert meta["sample_rate_hz"] == 48000 and "capture_rate_device_forced" not in meta, fixture
            meta.update(rtl_dsp_bw_khz=khz, base_decimation=48 // khz, demod_rate_hz=khz * 1000)
            sidecar = Path(temporary) / f"{fixture}-{khz}k.iq.json"
            sidecar.write_text(json.dumps(meta), encoding="utf-8")
            counts = {}
            for resample, output_hz in (("auto", 48000), ("off", khz * 1000)):
                text = replay(binary, sidecar, options, resample, temporary)
                assert f"demod={khz * 1000} Hz" in text and f"output={output_hz} Hz" in text, (
                    f"{fixture} at {khz} kHz, {resample}: not the chain under test\n{text}")
                assert (NARROW in text) == (khz < 16), f"{fixture} at {khz} kHz, {resample}: the bandwidth warning"
                counts[resample] = sum(1 for line in text.splitlines() if pattern.search(line))
            assert counts["auto"] >= least and counts["off"] <= most_off, f"{fixture} at {khz} kHz: {counts}"
            print(fixture, khz, "kHz OK", counts)
            if khz < 16:
                # Not for the M17 encoder, whose monitor decodes nothing on the same chain.
                encoder = replay(binary, sidecar, ["-fZ", "-M", "M17:7:DSD-NEO:TEST:48000:1"], "auto", temporary)
                assert NARROW not in encoder, f"{fixture} at {khz} kHz: the bandwidth warning"
    print("NARROW BANDWIDTH OK")


if __name__ == "__main__":
    main()
