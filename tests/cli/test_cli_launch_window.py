#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""dsd-neo and the window's program: a copy of dsd-neo starts a stand-in beside it.

Usage: test_cli_launch_window.py <dsd-neo> <stand-in>
"""

import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

WINDOWS = os.name == "nt"
SUFFIX = ".exe" if WINDOWS else ""
VARIABLES = ("DSD_NEO_CONFIG", "DSD_NEO_NO_BOOTSTRAP", "DSD_NEO_API_PORT", "DISPLAY", "WAYLAND_DISPLAY",
             "WAYLAND_SOCKET", "XDG_SESSION_TYPE")
FELL_BACK = "starting in the terminal instead"
failures = []


def check(what, ok, detail=""):
    if not ok:
        failures.append(what)
        print("FAIL: {} {}".format(what, detail), file=sys.stderr)


def text_of(output):
    return output.decode("utf-8", "replace")


class Install:
    """dsd-neo in a folder of its own, with or without a window beside it."""

    def __init__(self, folder, dsd_neo, stand_in):
        os.makedirs(folder)
        self.folder = folder
        self.program = os.path.join(folder, "dsd-neo" + SUFFIX)
        shutil.copy2(dsd_neo, self.program)
        if stand_in:
            shutil.copy2(stand_in, os.path.join(folder, "dsd-neo-gui" + SUFFIX))
        self.libraries = os.path.dirname(os.path.abspath(dsd_neo))

    def environment(self, plan, screen=True, extra=None):
        env = {name: value for name, value in os.environ.items() if name not in VARIABLES}
        env["PATH"] = self.libraries + os.pathsep + env.get("PATH", "")
        env["DSD_TEST_STAND_IN"] = plan
        env["HOME"] = env["XDG_CONFIG_HOME"] = env["APPDATA"] = self.folder
        if screen:
            env["DISPLAY"] = ":99"
        env.update(extra or {})
        return env

    def start(self, plan, *arguments, **options):
        return subprocess.Popen([self.program] + list(arguments), env=self.environment(plan, **options),
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def run(self, plan, *arguments, **options):
        process = self.start(plan, *arguments, **options)
        try:
            out, err = process.communicate(timeout=60)
        except subprocess.TimeoutExpired:
            process.kill()
            out, err = process.communicate()
            err += b"\n(timed out)"
        return process.returncode, text_of(out), text_of(err)


def until(process, text, limit=60.0):
    """Read standard error until a line holds text. The lines so far."""
    lines = []
    end = time.monotonic() + limit
    while time.monotonic() < end:
        line = text_of(process.stderr.readline())
        if not line:
            break
        lines.append(line)
        if text in line:
            break
    return "".join(lines)


def words(install):
    """What each word of the window's makes of the start."""
    opened = 0 if WINDOWS else 3  # Windows does not wait for a window that is open
    for plan, code in (("open:3", opened), ("open:0", 0), ("raised:0", 0), ("busy:1", 1)):
        for arguments in ((), ("--gui",)):
            got, _, err = install.run(plan, *arguments)
            check("{} {}".format(plan, arguments), got == code and "stand-in: started" in err or WINDOWS and got == code,
                  "rc {} {}".format(got, err))
            check("{} {} never decodes".format(plan, arguments), FELL_BACK not in err)
    for plan in ("-:0", "-:5", "-:0:crash"):
        got, _, err = install.run(plan, "--gui")
        check("--gui, {}".format(plan), got == 1 and "the window could not open" in err, "rc {} {}".format(got, err))
        process = install.start(plan)
        err = until(process, FELL_BACK)
        process.kill()
        process.communicate()
        check("fall back, {}".format(plan), FELL_BACK in err, err)


def left_alone(install):
    """Starts that are the terminal's: the window's program is never started."""
    for arguments, extra in ((("-h",), {}), (("--gui", "-h"), {}), (("--console", "-h"), {})):
        _, _, err = install.run("open:3", *arguments, extra=extra)
        check("left alone {}".format(arguments), "stand-in" not in err, err)
    for arguments, extra in ((("--console",), {}), ((), {"DSD_NEO_NO_BOOTSTRAP": "1"}), ((), {"DSD_NEO_API_PORT": "x"}),
                             ((), {"DSD_NEO_CONFIG": os.path.join(install.folder, "none.ini")})):
        process = install.start("open:3", *arguments, extra=extra)
        time.sleep(1.0)
        ended = process.poll()
        process.kill()
        err = text_of(process.communicate()[1])
        check("terminal {} {}".format(arguments, extra), "stand-in" not in err and FELL_BACK not in err and ended != 3, err)


def no_window(bare, install):
    """Without the program, or without a screen, --gui says so and a start without arguments goes on in the terminal."""
    got, _, err = bare.run("open:3", "--gui")
    check("no program", got == 1 and "has no window" in err, "rc {} {}".format(got, err))
    if not WINDOWS and sys.platform != "darwin":
        got, _, err = install.run("open:3", "--gui", screen=False)
        check("no screen", got == 1 and "shows no windows" in err, "rc {} {}".format(got, err))
        got, _, err = install.run("open:4", "--gui", screen=False, extra={"XDG_SESSION_TYPE": "wayland"})
        check("a Wayland session on its usual socket", got == 4, "rc {} {}".format(got, err))


def signals(install):
    """What asks dsd-neo to end asks the window, once."""
    for number in (signal.SIGTERM, signal.SIGINT):
        process = install.start("open:7:wait")
        until(process, "stand-in: started")
        process.send_signal(number)
        err = text_of(process.communicate(timeout=60)[1])
        check("{} is passed on".format(number), process.returncode == 7 and "signals 1" in err,
              "rc {} {}".format(process.returncode, err))
    process = install.start("-:0:wait")
    until(process, "stand-in: started")
    process.send_signal(signal.SIGTERM)
    err = text_of(process.communicate(timeout=60)[1])
    check("cancelled before its word", process.returncode == 128 + signal.SIGTERM and FELL_BACK not in err,
          "rc {} {}".format(process.returncode, err))
    linked = os.path.join(install.folder, "elsewhere")
    os.symlink(install.program, linked)
    ended = subprocess.run([linked, "--gui"], env=install.environment("open:5"), stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60, check=False)
    check("through a link", ended.returncode == 5, "rc {}".format(ended.returncode))


def main():
    dsd_neo, stand_in = sys.argv[1:3]
    with tempfile.TemporaryDirectory() as folder:
        install = Install(os.path.join(folder, "a folder \u00fc \u65e5"), dsd_neo, stand_in)
        words(install)
        left_alone(install)
        no_window(Install(os.path.join(folder, "bare"), dsd_neo, None), install)
        if not WINDOWS:
            signals(install)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
