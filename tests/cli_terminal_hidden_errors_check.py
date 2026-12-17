# SPDX-License-Identifier: GPL-3.0-or-later
"""The terminal UI shows the errors it hid once it closes (issue #1023).

The terminal UI points stderr at the null device while it runs. An error logged between its open and its close, a
start failure of a short run in particular, is shown once when the terminal gives stderr back, under its header, and
after the terminal left its alternate screen (xterm discards what was written to that screen when it leaves): after
the last rmcup of the system's xterm description, read through Python's curses module. Each case runs dsd-neo -N on a
pseudo-terminal (TERM=xterm, TERMINFO and TERMINFO_DIRS unset, so the system database answers) with no config (every
DSD_NEO_* variable unset, HOME and the config folders pointing at a fresh folder) and no sound server:

- `-o null -r missing.mbe`: the playback's "Error: could not open missing.mbe", and exit status 1;
- with --api (when the build has the API): `-o null -i silence.wav --api <port>` on a port already taken, the
  listener's reason and "Failed to start the control/telemetry API; decoding continues without it", and exit status 0.

Exits 77 (skipped) with no pseudo-terminal, no curses module or no xterm description; an xterm description without
rmcup skips only the alternate-screen check.
"""
import argparse
import errno
import os
import re
import select
import socket
import subprocess
import sys
import tempfile
import termios
import time
import wave

HEADER = "Messages written while the terminal UI hid the console:"
SKIP = 77
TERMINFO_OVERRIDES = ("TERMINFO", "TERMINFO_DIRS", "TERMCAP")
ESCAPES = re.compile(r"\x1b\[[0-9;?<>=]*[A-Za-z]|\x1b[()][0-9A-Za-z]|\x1b[=>78]|\x1b\][^\x07]*\x07")
SANITIZER_REPORT = re.compile(r"AddressSanitizer|ThreadSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:")
TIMEOUT_S = 60.0


class Skip(Exception):
    """The host cannot run this check."""


def xterm_rmcup(work):
    """The xterm description's rmcup (leave the alternate screen) as the child reads it (the same HOME, no TERMINFO
    overrides), or None when it has none."""
    for name in TERMINFO_OVERRIDES:
        os.environ.pop(name, None)
    os.environ["HOME"] = work
    try:
        import curses
        curses.setupterm("xterm", sys.stdout.fileno())
        rmcup = curses.tigetstr("rmcup")
    except Exception as exc:  # no curses module, or no xterm description
        raise Skip(f"no xterm terminal description: {exc}") from exc
    return rmcup or None


def terminal_modes(fd):
    """The ECHO and ICANON flags of the terminal @p fd names."""
    return termios.tcgetattr(fd)[3] & (termios.ECHO | termios.ICANON)


def run_on_pty(binary, args, work, rmcup, stdout_redirected=False):
    """Run @p binary with @p args in @p work with stderr on a pseudo-terminal, and stdin and stdout on it too unless
    @p stdout_redirected (both then on the null device); its exit status and what reached the terminal, escapes
    removed. The terminal's ECHO and ICANON must be as they were before the run. When @p rmcup is known and the screen
    goes to the terminal, the hidden-errors header must come after its last use."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("DSD_NEO_") and k not in TERMINFO_OVERRIDES}
    env.update({
        "TERM": "xterm",
        "HOME": work,
        "XDG_CONFIG_HOME": work,
        "APPDATA": work,
        "PULSE_RUNTIME_PATH": work,
        "PULSE_SERVER": "unix:" + os.path.join(work, "no-server"),
    })
    try:
        master, slave = os.openpty()
    except OSError as exc:
        raise Skip(f"no pseudo-terminal: {exc}") from exc
    out = b""
    proc = None
    try:
        modes_before = terminal_modes(slave)
        with open(os.devnull, "r+b") as null:
            other = null if stdout_redirected else slave
            proc = subprocess.Popen([binary] + args, cwd=work, env=env, stdin=other, stdout=other, stderr=slave,
                                    start_new_session=True)
        deadline = time.monotonic() + TIMEOUT_S
        while True:
            # The deadline holds while output keeps arriving, too.
            if time.monotonic() > deadline:
                raise AssertionError(f"{args}: no exit within {TIMEOUT_S:.0f} s\n{out.decode('utf-8', 'replace')}")
            ready, _, _ = select.select([master], [], [], 0.2)
            if ready:
                try:
                    out += os.read(master, 65536)
                except OSError as exc:
                    # EIO: nothing holds the terminal's other end any more, so everything written was read.
                    if exc.errno != errno.EIO:
                        raise
                    if proc.poll() is not None:
                        break
            elif proc.poll() is not None:
                break  # exited, and nothing more to read
        modes_after = terminal_modes(slave)
    finally:
        # Never leave the child running, whatever ended the wait.
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        os.close(slave)
        os.close(master)
    raw = out.decode("utf-8", "replace")
    text = ESCAPES.sub("", raw).replace("\r", "")
    if SANITIZER_REPORT.search(text):
        raise AssertionError(f"{args}: sanitizer report\n{text}")
    if modes_after != modes_before:
        raise AssertionError(f"{args}: the terminal's ECHO/ICANON went from {modes_before:#x} to {modes_after:#x}\n{text}")
    if rmcup is not None and not stdout_redirected:
        left = out.rfind(rmcup)
        if left < 0 or out.find(HEADER.encode()) < left:
            raise AssertionError(f"{args}: \"{HEADER}\" written before the terminal left its alternate screen\n{text}")
    return proc.returncode, text


def expect_shown_after_close(case, text, lines):
    """Each of @p lines appears once, after the header the close prints before the errors it hid."""
    at = text.find(HEADER)
    if at < 0:
        raise AssertionError(f"{case}: no \"{HEADER}\"\n{text}")
    for line in lines:
        if text.count(line) != 1 or text.find(line) < at:
            raise AssertionError(f"{case}: \"{line}\" not shown once after the header\n{text}")


def check_missing_playback_file(binary, work, rmcup):
    rc, text = run_on_pty(binary, ["-N", "-o", "null", "-r", "missing.mbe"], work, rmcup)
    if rc != 1:
        raise AssertionError(f"missing playback file: exit {rc}, want 1\n{text}")
    expect_shown_after_close("missing playback file", text, ["Error: could not open missing.mbe"])


def check_modes_with_stdout_redirected(binary, work, rmcup):
    """stdout redirected, stderr on the terminal: curses sets and puts back the terminal's modes through stderr, which
    must reach the terminal through the set-up and at endwin()."""
    rc, text = run_on_pty(binary, ["-N", "-i", "-", "-o", "null"], work, rmcup, stdout_redirected=True)
    if rc != 0:
        raise AssertionError(f"stdout redirected: exit {rc}, want 0\n{text}")
    rc, text = run_on_pty(binary, ["-N", "-o", "null", "-r", "missing.mbe"], work, rmcup, stdout_redirected=True)
    if rc != 1:
        raise AssertionError(f"stdout redirected, missing playback file: exit {rc}, want 1\n{text}")
    expect_shown_after_close("stdout redirected, missing playback file", text, ["Error: could not open missing.mbe"])


def check_api_port_taken(binary, work, rmcup):
    path = os.path.join(work, "silence.wav")
    with wave.open(path, "wb") as out:
        out.setnchannels(1)
        out.setsampwidth(2)
        out.setframerate(48000)
        out.writeframes(b"\0\0" * 4800)
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as taken:
        taken.bind(("127.0.0.1", 0))
        taken.listen(1)
        port = taken.getsockname()[1]
        rc, text = run_on_pty(binary, ["-N", "-o", "null", "-i", "silence.wav", "--api", str(port)], work, rmcup)
    if rc != 0:
        raise AssertionError(f"API port taken: exit {rc}, want 0\n{text}")
    expect_shown_after_close("API port taken", text, [
        f"API: failed to bind 127.0.0.1:{port}",
        "Failed to start the control/telemetry API; decoding continues without it",
    ])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--api", action="store_true", help="the build has the control/telemetry API")
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="dsdneo_hidden_errors_") as work:
            rmcup = xterm_rmcup(work)
            if rmcup is None:
                print("cli_terminal_hidden_errors_check: xterm has no rmcup; the alternate-screen check is skipped")
            binary = os.path.abspath(args.binary)
            check_missing_playback_file(binary, work, rmcup)
            check_modes_with_stdout_redirected(binary, work, rmcup)
            if args.api:
                check_api_port_taken(binary, work, rmcup)
    except Skip as skip:
        print(f"cli_terminal_hidden_errors_check: skipped: {skip}")
        return SKIP
    print("cli_terminal_hidden_errors_check: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
