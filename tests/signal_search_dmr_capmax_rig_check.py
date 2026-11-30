# SPDX-License-Identifier: GPL-3.0-or-later
"""Signal search shows a RAS Capacity Max payload channel's site with the numbers as sent, end to end.

A Tier III system code's network and site read one higher than sent under the standard's numbering; a Motorola
Capacity Max network shows them as sent (dmr_tiii_site.h). Without -F, and on a payload channel, which never sends a
C_ALOHA, the decoder recognises such a network from two RAS signature bursts its base station sends and a checked
serving-site message on the same carrier after them: here a P_SYS_PARMS short LC. Without that recognition the search
showed this carrier's site as Net 4 · Site 8.

The carrier is dsd-neo_test_dmr_synth_gen's (tests/protocol/dmr/dmr_synth.c), made at test time: a payload channel of
a Large model network 3, site 7 (system code 2307, made up), colour code 5, carrying a clear call on slot 1 (two voice
LC headers, five voice superframes, a terminator) with slot 2 idle, every CACH carrying a P_SYS_PARMS short LC with that
system code (--slc 3:0x2307), and --ras: the voice LC headers and the terminator have their BPTC reserved bits set
and their RS(12,9) parity keyed, so they fail the standard check, the RAS signature. Nothing on it is a C_ALOHA. Its
symbols, read back from the generator's raised-cosine audio (build_iq_fixtures.dmr_synth_symbol_levels()), go through
ETSI TS 102 361-1's square root raised cosine (roll-off 0.2) at the standard's +/-1944 Hz as one circular loop of
LOOP_PERIODS bursts (a whole number of short LCs and of slot pairs), its phase closed, so the loop plays on with no
seam.

The scene is tools/bench_scan_skip_silent.py's paced rtl_tcp source with tests/signal_search_tetra_rig_check.py's
LoopedTransmitter and run_rig(); dsd-neo_test_signal_search_rig runs the search the way the app starts one, configured
from a command line with no -F (the app's default) at the 48 kHz DSP bandwidth the app starts a search with no TETRA
range at, and the native history store around it. One Auto range holds the carrier, which is on the air from the start
and stops ON_S after the search first lands on it.

Checks: the run is strict (the decoder announces the RAS it detected and says -F decodes it); a live status of the
visit shows the hit confirmed as DMR with the site TIII Large · Capacity Max · Net 3 · Site 7 · SYS 2307; every status
that shows the hit ended shows that site, and so do its one history row, confirmed and ended, and the row read back
after the store is closed and opened again, all under the same hit ID; the front end ran the source at the 48 kHz
search's capture rate alone.

Usage: signal_search_dmr_capmax_rig_check.py RIG DMR_SYNTH_GEN [--keep DIR]
Exit 0 on success, 1 on a failed check, 77 when numpy is missing. Serves the loopback interface only and never opens
hardware.
"""

import argparse
import importlib
import importlib.util
import json
import math
from pathlib import Path
import sys
import tempfile

if importlib.util.find_spec("numpy") is None:
    print(f"SKIP: the rig needs numpy, which {sys.executable} does not have")
    sys.exit(77)

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))

tetra_rig = importlib.import_module("signal_search_tetra_rig_check")
bif = tetra_rig.bif
np = tetra_rig.np

DSP_KHZ = 48
# The capture rate the RTL front end asks the source for at a 48 kHz DSP bandwidth (32 times it).
CAPTURE_HZ = 1536000
assert tetra_rig.capture_rate(DSP_KHZ) == CAPTURE_HZ
FREQUENCY = 451187500
SNR_DB = 30.0
ON_S = 6.0
# How long the run goes on after the carrier stops: a DMR visit leaves 0.5 to 0.8 s after its carrier.
LINGER_S = 3.0
RUN_SECONDS = 90
DOT = " · "
SYSCODE = 0x2307
CAPMAX_SITE = f"TIII Large{DOT}Capacity Max{DOT}Net 3{DOT}Site 7{DOT}SYS {SYSCODE:04X}"
RAS_NOTICE = "DMR RAS (Restricted Access to System) detected"
# The generator's burst periods (30 ms each) in one loop: a multiple of four, so the short LC's four fragments and the
# two slots both continue across the loop's end. 80 is 2.4 s.
LOOP_PERIODS = 80
# Its lead and tail of random symbols around the bursts (dmr_synth.c: 0.2 s each).
GEN_EDGE_SYMBOLS = 960
GEN_ARGS = ["-t", "2.415", "--cc", "5", "--s1", "voice", "--s2", "idle", "--lead", "0.12", "--tail", "0.12",
            "--hdr-repeat", "2", "--slc", f"3:{SYSCODE:#06x}", "--ras", "--snr", "200", "--seed", "11", "--pulse", "rc"]
RRC_ALPHA = 0.2
RRC_SPAN_SYMBOLS = 8  # either side of the centre


def capmax_carrier(generator, work):
    """One loop of the synthetic carrier at 48 kHz (see the module docstring), as (samples, rate)."""
    audio = bif.dmr_synth_wav_audio(generator, GEN_ARGS, str(work), "capmax_payload")
    levels = bif.dmr_synth_symbol_levels(audio)
    symbols = LOOP_PERIODS * 144
    if len(levels) != 2 * GEN_EDGE_SYMBOLS + symbols:
        raise ValueError(f"the generator wrote {len(levels)} symbols, not {2 * GEN_EDGE_SYMBOLS + symbols}")
    loop = levels[GEN_EDGE_SYMBOLS : GEN_EDGE_SYMBOLS + symbols]
    sps = bif.SAMPLE_RATE_HZ // bif.DMR_SYNTH_SYMBOL_RATE
    impulses = np.zeros(len(loop) * sps)
    impulses[::sps] = loop
    taps = bif.rrc_unity_dc_taps(RRC_ALPHA, sps, RRC_SPAN_SYMBOLS)
    half = len(taps) // 2
    # Circular: the loop's end shapes its start and the other way round.
    wrapped = np.concatenate([impulses[-half:], impulses, impulses[:half]])
    freq_hz = np.convolve(wrapped, taps, mode="valid") * bif.DMR_VOICE_SYNTH_OUTER_HZ / 3.0
    # Close the phase over the loop (a shift of a fraction of a hertz), so its end runs on into its start.
    cycles = float(freq_hz.sum()) / bif.SAMPLE_RATE_HZ
    freq_hz -= (cycles - round(cycles)) * bif.SAMPLE_RATE_HZ / len(freq_hz)
    return np.exp(2j * math.pi * np.cumsum(freq_hz) / bif.SAMPLE_RATE_HZ), bif.SAMPLE_RATE_HZ


def run(args, work):
    tx = tetra_rig.LoopedTransmitter("capmax", FREQUENCY, None, snr_db=SNR_DB, on_s=ON_S, step=12500,
                                     fixture_dir=None, samples=capmax_carrier(args.generator, work))
    ranges = [("capmax", FREQUENCY - 25000, FREQUENCY + 25000, 12500, 16000, 1, 3000, 12000)]

    def done(scene):
        return tx.stop_at is not None and scene.sample_time > tx.stop_at + LINGER_S

    folder = work / "rig"
    folder.mkdir(parents=True, exist_ok=True)
    record = tetra_rig.run_rig(args.rig, [tx], ranges, DSP_KHZ, folder, RUN_SECONDS, done=done)
    return record, tx


def our_hits(record, tx):
    """(live, ended): the hits of status lines that show a landed visit to @p tx, and those that show its hit ended."""
    live, ended = [], []
    for _t, _wall, m in tetra_rig.rig_messages(record, "status"):
        hit = tetra_rig.landed_hit(m)
        if hit is not None and tx.owns(hit["frequency_hz"]):
            live.append(hit)
        shown = m.get("hit") or {}
        if shown.get("hit_id") and shown.get("ended") and tx.owns(shown["frequency_hz"]):
            ended.append(shown)
    return live, ended


def check_row(kind, rows, tx, hit_id, failures):
    mine = [r for r in rows if tx.owns(r["frequency_hz"])]
    if len(mine) != 1:
        failures.append(f"{kind}: {len(mine)} rows at {tx.frequency} Hz, not one: {mine}")
        return
    row = mine[0]
    if row["hit_id"] != hit_id:
        failures.append(f"{kind}: hit {row['hit_id']}, not the visit's {hit_id}")
    if row["protocol"] != "DMR" or not row["confirmed"] or not row["ended"]:
        failures.append(f"{kind}: not a confirmed, ended DMR row: {row}")
    if row["site"] != CAPMAX_SITE:
        failures.append(f"{kind}: site {row['site']!r}, not {CAPMAX_SITE!r}")


def check(record, tx):
    failures = []
    text = "\n".join(line for _t, _wall, line, _m in record["lines"])
    if tetra_rig.SANITIZER.search(text):
        failures.append("sanitizer report in the rig's output")
    if record["exit"] != 0:
        failures.append(f"the rig exited with {record['exit']}")
    if RAS_NOTICE not in text:
        failures.append("the decoder never announced the RAS it detected: was the run strict, and did it hear the "
                        "signatures?")
    rates = {rate for _t, _w, _c, rate in record["tunes"][1:]}
    if rates != {CAPTURE_HZ}:
        failures.append(f"the front end ran the source at {sorted(rates)} Hz, not {CAPTURE_HZ} Hz alone")
    if tx.landed is None:
        failures.append("the search never landed on the carrier")
        return failures
    live, ended = our_hits(record, tx)
    shown = [h for h in live if h["confirmed"] and h["protocol"] == "DMR" and h["site"] == CAPMAX_SITE]
    if not shown:
        sites = sorted({h["site"] for h in live})
        failures.append(f"no live status showed the visit confirmed as DMR at {CAPMAX_SITE!r} (it showed {sites})")
    if not live:
        return failures
    hit_id = (shown or live)[0]["hit_id"]
    if not ended:
        failures.append("no status showed the hit ended")
    for hit in ended:
        if hit["hit_id"] != hit_id or hit["site"] != CAPMAX_SITE:
            failures.append(f"the ended hit showed hit {hit['hit_id']} at {hit['site']!r}")
            break
    history, reload = tetra_rig.rig_rows(record, "history"), tetra_rig.rig_rows(record, "reload")
    check_row("history", history, tx, hit_id, failures)
    check_row("reload", reload, tx, hit_id, failures)
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("rig")
    parser.add_argument("generator")
    parser.add_argument("--keep", type=Path, help="keep the run's journal and a record.json in this folder")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="search-rig-capmax-") as scratch:
        work = args.keep if args.keep else Path(scratch)
        work.mkdir(parents=True, exist_ok=True)
        try:
            record, tx = run(args, work)
        except ValueError as refused:
            print(f"error: {refused}", file=sys.stderr)
            return 2
        failures = check(record, tx)
        rows = [r for r in tetra_rig.rig_rows(record, "history") if tx.owns(r["frequency_hz"])]
        landed = "never" if tx.landed is None else f"{tx.landed:.2f} s"
        print(f"capmax {FREQUENCY / 1e6:.5f} MHz landed {landed}, stopped by {record['stop']}: {rows}")
        if args.keep:
            kept = dict(record, transmitters=[(tx.id, tx.frequency, tx.landed)])
            (work / "record.json").write_text(json.dumps(kept, default=str), encoding="utf-8")
        if failures:
            for _t, _wall, line, _m in record["lines"][-40:]:
                print(line)
    for failure in failures:
        print(f"FAIL: {failure}")
    if failures:
        return 1
    print(f"OK: the strict visit showed {CAPMAX_SITE} live, on the ended hit, and in the history before and after the "
          "store was reopened")
    return 0


if __name__ == "__main__":
    sys.exit(main())
