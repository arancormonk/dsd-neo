# SPDX-License-Identifier: GPL-3.0-or-later
"""A receiver's IF audio input on a real sound server, run as the CLI runs it (issue #947).

The test loads a pipe source into the running PulseAudio or PipeWire server (pactl load-module module-pipe-source,
48 kHz 16-bit stereo), feeds it a receiver IF recording at real time (a 48 kHz one-channel IF WAV, its sample on both
channels), and runs `dsd-neo -fs -i ifaudio::<source>` on it: the IF audio input opens that source exactly, reads it,
converts the IF and decodes the DMR call it carries. The recording is fed once the decoder says it opened the source,
so a slow start loses none of it. Once the whole recording is fed, the source goes away under the running input (the
unload must succeed): the input says, after that point in its log, that it lost the device, keeps trying to reopen it,
and the decoder keeps running. SIGINT ends the run, which must exit 0.

Opt-in, since it loads a module into the user's sound server: it runs only with DSD_NEO_TEST_LIVE_AUDIO=1 in the
environment (`DSD_NEO_TEST_LIVE_AUDIO=1 ctest -L live-audio`), and exits 77 (skipped) otherwise, and when no sound
server answers or pactl is missing, as on CI.

Usage: if_audio_live_check.py DSD_NEO IF_WAV
"""
import os
import re
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave

SANITIZER = re.compile(r"AddressSanitizer|UndefinedBehaviorSanitizer|ThreadSanitizer|runtime error:")
SKIP = 77
RATE = 48000


def isolated_env():
    """The environment without DSD_NEO_CONFIG: --no-config does nothing, so this keeps the caller's config out (the
    decoder would load it, and its exit autosave write this run's settings over it)."""
    env = dict(os.environ)
    env.pop("DSD_NEO_CONFIG", None)
    return env


def pactl(*args):
    return subprocess.run(["pactl", *args], capture_output=True, text=True, timeout=10)


def server_answers():
    try:
        return pactl("info").returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def stereo_frames(path):
    """The one-channel 16-bit WAV at @path as 16-bit stereo frames, its sample on both channels."""
    with wave.open(path, "rb") as w:
        if w.getnchannels() != 1 or w.getsampwidth() != 2 or w.getframerate() != RATE:
            raise SystemExit(f"{path}: not a 48 kHz one-channel 16-bit WAV")
        mono = w.readframes(w.getnframes())
    samples = struct.unpack(f"<{len(mono) // 2}h", mono)
    return b"".join(struct.pack("<hh", s, s) for s in samples)


def feed(fifo, frames, stop, done):
    """Write @frames into the pipe source's FIFO at real time, set @done once all of them are written, then silence
    until @stop is set. A write that fails ends it without @done."""
    chunk = RATE // 50 * 4  # 20 ms
    silence = bytes(chunk)
    start = time.monotonic()
    sent = 0
    with open(fifo, "wb", buffering=0) as out:
        while not stop.is_set():
            if sent >= len(frames):
                done.set()
            data = frames[sent : sent + chunk] if sent < len(frames) else silence
            try:
                out.write(data)
            except (BrokenPipeError, OSError):
                return
            sent += len(data)
            ahead = sent / 4 / RATE - (time.monotonic() - start)
            if ahead > 0:
                time.sleep(ahead)


def read_text(path):
    with open(path, "rb") as f:
        return f.read().decode(errors="replace")


def wait_for_text(path, needle, timeout, start=0):
    """Whether @needle shows in the log at @path past byte @start within @timeout seconds."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        with open(path, "rb") as f:
            f.seek(start)
            if needle.search(f.read().decode(errors="replace")):
                return True
        time.sleep(0.05)
    return False


LOSS = re.compile(r"IF audio: the input (failed|lost audio); reopening the device\.")


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    dsd_neo, if_wav = sys.argv[1], sys.argv[2]
    if os.environ.get("DSD_NEO_TEST_LIVE_AUDIO") != "1":
        print("if_audio_live_check: opt-in; set DSD_NEO_TEST_LIVE_AUDIO=1 to run it: skipped")
        return SKIP
    if not server_answers():
        print("if_audio_live_check: no PulseAudio or PipeWire server answers: skipped")
        return SKIP
    frames = stereo_frames(if_wav)
    source = f"dsdneo_if_test_{os.getpid()}"
    with tempfile.TemporaryDirectory(prefix="dsd-neo-ifaudio-") as tmp:
        fifo = os.path.join(tmp, "if.fifo")
        loaded = pactl(
            "load-module", "module-pipe-source", f"source_name={source}", f"file={fifo}", "format=s16le",
            f"rate={RATE}", "channels=2",
        )
        if loaded.returncode != 0:
            print(f"if_audio_live_check: cannot load a pipe source ({loaded.stderr.strip()}): skipped")
            return SKIP
        module = loaded.stdout.strip()
        stop = threading.Event()
        done = threading.Event()
        feeder = threading.Thread(target=feed, args=(fifo, frames, stop, done))
        unloaded = False
        unload_failed = None
        fed = False
        lost_after_unload = False
        decoder = None
        alive = False
        # The decoder writes to a file, never a pipe nobody reads until the end, so its output cannot hold it up.
        log_path = os.path.join(tmp, "decoder.log")
        log = open(log_path, "wb")
        try:
            decoder = subprocess.Popen(
                [dsd_neo, "--frontend", "none", "-fs", "-i", f"ifaudio::{source}", "-o", "null"],
                stdout=log, stderr=subprocess.STDOUT, env=isolated_env(),
            )
            opened = wait_for_text(log_path, re.compile(re.escape(f"IF audio: reading {source} at 48 kHz")), 20)
            # Fed only once the source is open, so nothing of the recording goes before the decoder reads it.
            feeder.start()
            # The source goes away only once the whole recording was fed: a feeder that stalled or failed is a
            # failure of its own, never an unload that a partial recording could pass.
            fed = opened and done.wait(timeout=len(frames) / 4 / RATE + 20) and feeder.is_alive()
            if fed:
                time.sleep(0.5)
                # The loss counted is one after this point, from the unload: not an earlier dropout.
                mark = os.path.getsize(log_path)
                result = pactl("unload-module", module)
                if result.returncode == 0:
                    unloaded = True
                    lost_after_unload = wait_for_text(log_path, LOSS, 10, mark)
                else:
                    unload_failed = result.stderr.strip() or f"exit {result.returncode}"
                time.sleep(0.5)
            alive = decoder.poll() is None
            decoder.send_signal(signal.SIGINT)
            try:
                decoder.wait(timeout=15)
            except subprocess.TimeoutExpired:
                decoder.kill()
                decoder.wait()
                log.close()
                print(read_text(log_path))
                print("if_audio_live_check: FAIL: the decoder did not stop on SIGINT")
                return 1
        finally:
            stop.set()
            if not unloaded:
                pactl("unload-module", module)
            if feeder.is_alive() or feeder.ident is not None:
                feeder.join(timeout=5)
            log.close()
            if decoder is not None and decoder.poll() is None:
                decoder.kill()
                decoder.wait()
        text = read_text(log_path)
    failures = []
    if SANITIZER.search(text):
        failures.append("a sanitizer reported")
    if f"IF audio: reading {source} at 48 kHz, 2 channels." not in text:
        failures.append("the input did not open the pipe source with two channels")
    voice = len(re.findall(r"Sync: .DMR [^\n]*Color Code=02 \| VC[1-6]", text))
    if voice < 40:
        failures.append(f"{voice} DMR voice bursts decoded, want at least 40")
    if not fed:
        failures.append("the recording was not fed whole (the source never opened, or the feeder stalled or failed)")
    elif unload_failed is not None:
        failures.append(f"the pipe source could not be unloaded: {unload_failed}")
    elif not lost_after_unload:
        failures.append("the input did not notice its source went away after the unload")
    if not alive:
        failures.append("the decoder ended when its source went away")
    if decoder.returncode != 0:
        failures.append(f"the decoder exited {decoder.returncode} on SIGINT")
    if failures:
        print(text)
        for failure in failures:
            print(f"if_audio_live_check: FAIL: {failure}")
        return 1
    print(f"if_audio_live_check: {voice} DMR voice bursts decoded from the pipe source; the input survived its loss")
    return 0


if __name__ == "__main__":
    sys.exit(main())
