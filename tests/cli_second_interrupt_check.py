# SPDX-License-Identifier: GPL-3.0-or-later
"""A second Ctrl-C ends the program at once (issue #1023).

A run opens its outputs as it starts, in one step a stop does not interrupt. An open can wait: a symbol capture (-c)
named at a FIFO with no reader waits for one. `dsd-neo -o null -i silence.wav -d mbe -c capture.fifo` is started with
no config (every DSD_NEO_* variable unset, HOME and the config folders pointing at a fresh folder) and no sound server.
Once its MBE folder exists, the opening has begun; then:

- a first SIGINT asks the run to stop, which it cannot see while the open waits: the process is still there 2 s later;
- a second SIGINT ends the process at once, by that signal, within 10 s.

Linux only: there the write-only open of a FIFO waits for a reader; macOS refuses it at once.
"""
import argparse
import os
import signal
import subprocess
import sys
import tempfile
import time
import wave

WAIT_S = 30.0


def write_silence(path):
    with wave.open(path, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(48000)
        wav.writeframes(b"\0\0" * 24000)


def environment(work):
    env = {k: v for k, v in os.environ.items() if not k.startswith("DSD_NEO_")}
    env.update({
        "HOME": work,
        "XDG_CONFIG_HOME": work,
        "PULSE_RUNTIME_PATH": work,
        "PULSE_SERVER": "unix:" + os.path.join(work, "no-server"),
    })
    return env


def wait_for(predicate, timeout_s):
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.05)
    return predicate()


def interrupt_twice(proc, work):
    """The two SIGINTs, once the run began opening its outputs; None when each did what it should, else the problem."""
    if not wait_for(lambda: os.path.isdir(os.path.join(work, "mbe")) or proc.poll() is not None, WAIT_S):
        return "the run never began opening its outputs"
    if proc.poll() is not None:
        return f"the run ended before its capture opened (status {proc.returncode})"
    proc.send_signal(signal.SIGINT)
    if wait_for(lambda: proc.poll() is not None, 2.0):
        return f"the first SIGINT ended the run while its capture's open waited (status {proc.returncode})"
    proc.send_signal(signal.SIGINT)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        return "the second SIGINT did not end the process"
    if proc.returncode != -signal.SIGINT:
        return f"the process ended with status {proc.returncode}, not by SIGINT"
    return None


def check(binary, work):
    write_silence(os.path.join(work, "silence.wav"))
    os.mkfifo(os.path.join(work, "capture.fifo"))
    args = [binary, "-o", "null", "-i", "silence.wav", "-d", "mbe", "-c", "capture.fifo"]
    with open(os.path.join(work, "run.log"), "wb") as log:
        with subprocess.Popen(args, cwd=work, env=environment(work), stdin=subprocess.DEVNULL, stdout=log,
                              stderr=subprocess.STDOUT) as proc:
            try:
                return interrupt_twice(proc, work)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    opts = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        problem = check(os.path.abspath(opts.binary), work)
        if problem:
            with open(os.path.join(work, "run.log"), "rb") as log:
                sys.stderr.write(log.read().decode(errors="replace"))
            print(f"CLI_SECOND_INTERRUPT: {problem}", file=sys.stderr)
            return 1
    print("CLI_SECOND_INTERRUPT: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
