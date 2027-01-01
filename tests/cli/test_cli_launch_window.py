#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""dsd-neo and the window's program: a copy of dsd-neo starts a stand-in beside it.

Usage: test_cli_launch_window.py <dsd-neo> <stand-in> <packaging/macos/dsd-neo-gui.sh>
"""

import contextlib
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

WINDOWS = os.name == "nt"
SUFFIX = ".exe" if WINDOWS else ""
VARIABLES = ("DSD_NEO_CONFIG", "DSD_NEO_NO_BOOTSTRAP", "DSD_NEO_API_PORT", "DISPLAY", "WAYLAND_DISPLAY",
             "WAYLAND_SOCKET", "XDG_SESSION_TYPE")
ASKED = ("--frontend", "gui")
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
        self.start_folder = os.path.dirname(folder)
        self.mark = os.path.join(self.start_folder, "ran")
        self.libraries = os.path.dirname(os.path.abspath(dsd_neo))

    def environment(self, plan, screen=True, extra=None):
        env = {name: value for name, value in os.environ.items() if name not in VARIABLES}
        env["PATH"] = self.libraries + os.pathsep + env.get("PATH", "")
        env["DSD_TEST_STAND_IN"] = plan
        if os.path.exists(self.mark):
            os.remove(self.mark)
        # A start in the terminal opens the sound, whose client leaves a folder where temporary files go.
        for name in ("HOME", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR", "APPDATA", "TMPDIR", "TMP", "TEMP"):
            env[name] = self.folder
        if screen:
            env["DISPLAY"] = ":99"
        env.update(extra or {})
        return env

    def ran(self):
        """Whether the last start reached the window's program."""
        return os.path.exists(self.mark)

    def start(self, plan, *arguments, group=False, **options):
        return subprocess.Popen([self.program] + list(arguments), env=self.environment(plan, **options), cwd=self.start_folder,
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=group)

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
    watchdog = threading.Timer(limit, process.kill)
    watchdog.start()
    try:
        for line in iter(process.stderr.readline, b""):
            lines.append(text_of(line))
            if text in lines[-1]:
                break
    finally:
        watchdog.cancel()
    return "".join(lines)


def until_stopped(child, limit=60.0):
    """Wait until the process is stopped, which it says right before: continued by then, it would stop for good."""
    end = time.monotonic() + limit
    while time.monotonic() < end:
        state = subprocess.run(["ps", "-o", "stat=", "-p", str(child)], stdout=subprocess.PIPE, check=False).stdout
        if text_of(state).strip().startswith("T"):
            return
        time.sleep(0.02)
    check("the window's program stops", False)


class MacPackage(Install):
    """The macOS package's folder: the window's program is in DSD-neo.app, and a script beside dsd-neo starts it."""

    def __init__(self, folder, dsd_neo, stand_in, script):
        super().__init__(os.path.join(folder, "bin"), dsd_neo, None)
        self.app = os.path.join(folder, "DSD-neo.app")
        os.makedirs(os.path.join(self.app, "Contents", "MacOS"))
        shutil.copy2(stand_in, os.path.join(self.app, "Contents", "MacOS", "dsd-neo-gui"))
        shutil.copy2(script, os.path.join(self.folder, "dsd-neo-gui"))


def mac_package(install):
    """By the script as by the program itself; without the app it says so, and the start goes on in the terminal."""
    words(install)
    standard_streams_closed(install)
    signals(install)
    shutil.move(install.app, install.app + " elsewhere")
    got, _, err = install.run("open:3", *ASKED)
    check("the app moved away", got == 1 and "DSD-neo.app is not in " in err and "could not open" in err, "rc {} {}".format(got, err))


def words(install):
    """What each word of the window's makes of the start."""
    opened = 0 if WINDOWS else 3  # Windows does not wait for a window that is open
    for plan, code in (("open:3", opened), ("open:0", 0), ("raised:0", 0), ("busy:1", 1)):
        for arguments in ((), ASKED, ("--frontend=gui",)):
            got, _, err = install.run(plan, *arguments)
            check("{} {}".format(plan, arguments), got == code and install.ran(), "rc {} {}".format(got, err))
            check("{} {} never decodes".format(plan, arguments), FELL_BACK not in err)
    for plan in ("-:0", "-:5", "-:0:crash"):
        got, _, err = install.run(plan, *ASKED)
        check("asked, {}".format(plan), got == 1 and "the window could not open" in err, "rc {} {}".format(got, err))
        process = install.start(plan)
        err = until(process, FELL_BACK)
        process.kill()
        process.communicate()
        check("fall back, {}".format(plan), FELL_BACK in err, err)


def left_alone(install):
    """Starts that are the terminal's: the window's program is never started."""
    for arguments in (("-h",), (*ASKED, "-h"), ("-h", *ASKED)):
        got, _, err = install.run("open:3", *arguments)
        check("left alone {}".format(arguments), not install.ran(), err)
        if len(arguments) > 1:
            check("refused {}".format(arguments), got == 1 and "takes no other options" in err, "rc {} {}".format(got, err))
    for word in ("--gui", "--console"):
        got, _, err = install.run("open:3", word)
        check("no option {}".format(word), got == 1 and not install.ran() and "Unrecognized option" in err, "rc {} {}".format(got, err))
    for arguments, extra in ((("--frontend", "none"), {}), (("--interactive-setup",), {}), ((), {"DSD_NEO_NO_BOOTSTRAP": "1"}), ((), {"DSD_NEO_API_PORT": "x"}),
                             ((), {"DSD_NEO_CONFIG": os.path.join(install.folder, "none.ini")})):
        process = install.start("open:3", *arguments, extra=extra)
        time.sleep(1.0)
        process.kill()
        err = text_of(process.communicate()[1])
        check("terminal {} {}".format(arguments, extra), not install.ran() and FELL_BACK not in err, err)


def no_window(bare, install):
    """Without the program, or without a screen, --frontend gui says so and a start without arguments goes on in the terminal."""
    got, _, err = bare.run("open:3", *ASKED)
    check("no program", got == 1 and "has no window" in err, "rc {} {}".format(got, err))
    if not WINDOWS and sys.platform != "darwin":
        got, _, err = install.run("open:3", *ASKED, screen=False)
        check("no screen", got == 1 and "shows no windows" in err, "rc {} {}".format(got, err))
        got, _, err = install.run("open:4", *ASKED, screen=False, extra={"XDG_SESSION_TYPE": "wayland"})
        check("a Wayland session on its usual socket", got == 4, "rc {} {}".format(got, err))


def standard_streams_closed(install):
    """A caller without standard input and output: the pipe takes neither one's place."""
    got = subprocess.run(["/bin/sh", "-c", 'exec "$0" --frontend gui <&- >&-', install.program],
                         cwd=install.start_folder, env=install.environment("open:6"), stderr=subprocess.DEVNULL, timeout=60, check=False)
    check("standard streams closed", got.returncode == 6, "rc {}".format(got.returncode))
    got = subprocess.run([install.program, *ASKED], cwd=install.start_folder, env=install.environment("open:6"), stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60, check=False,
                         preexec_fn=lambda: signal.signal(signal.SIGCHLD, signal.SIG_IGN))
    check("SIGCHLD ignored by the caller", got.returncode == 6, "rc {}".format(got.returncode))


def signals(install):
    """What asks dsd-neo to end asks the window: once when it is sent to dsd-neo, and in one job on a terminal's Ctrl+C."""
    for number in (signal.SIGTERM, signal.SIGINT):
        process = install.start("open:7:wait")
        until(process, "stand-in: started")
        process.send_signal(number)
        err = text_of(process.communicate(timeout=60)[1])
        check("{} is passed on".format(number), process.returncode == 7 and "signals 1" in err,
              "rc {} {}".format(process.returncode, err))
    process = install.start("open:7:wait", group=True)
    until(process, "stand-in: started")
    os.killpg(process.pid, signal.SIGINT)
    err = text_of(process.communicate(timeout=60)[1])
    check("Ctrl+C", process.returncode == 7 and "stand-in: signals" in err, "rc {} {}".format(process.returncode, err))
    process = install.start("open:6:stop")
    child = int(until(process, "stand-in: stops").split()[-1])
    os.kill(child, signal.SIGHUP)
    with contextlib.suppress(ProcessLookupError):  # ended already, when it came before the stop
        os.kill(child, signal.SIGCONT)
    err = text_of(process.communicate(timeout=60)[1])
    check("the window's program ended by the user", process.returncode == 128 + signal.SIGHUP and FELL_BACK not in err,
          "rc {} {}".format(process.returncode, err))
    begun = time.monotonic()
    got, _, err = install.run("-:0:leave", *ASKED)
    check("a process left behind with the pipe", got == 1 and time.monotonic() - begun < 15, "rc {} {}".format(got, err))
    # Stopped for a while before its word: that is no end of it.
    process = install.start("open:6:stop", *ASKED)
    child = int(until(process, "stand-in: stops").split()[-1])
    until_stopped(child)
    time.sleep(0.5)  # long enough to be looked at a few times
    os.kill(child, signal.SIGCONT)
    err = text_of(process.communicate(timeout=60)[1])
    check("stopped and continued", process.returncode == 6 and "could not open" not in err,
          "rc {} {}".format(process.returncode, err))
    process = install.start("-:0:wait")
    until(process, "stand-in: started")
    process.send_signal(signal.SIGTERM)
    err = text_of(process.communicate(timeout=60)[1])
    check("cancelled before its word", process.returncode == 128 + signal.SIGTERM and FELL_BACK not in err,
          "rc {} {}".format(process.returncode, err))
    linked = os.path.join(install.folder, "elsewhere")
    os.symlink(install.program, linked)
    ended = subprocess.run([linked, *ASKED], cwd=install.start_folder, env=install.environment("open:5"), stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60, check=False)
    check("through a link", ended.returncode == 5, "rc {}".format(ended.returncode))


def main():
    dsd_neo, stand_in, mac_script = sys.argv[1:4]
    if not WINDOWS:
        signal.signal(signal.SIGHUP, signal.SIG_DFL)  # ignored under nohup, and inherited
    with tempfile.TemporaryDirectory() as folder:
        install = Install(os.path.join(folder, "a folder \u00fc \u65e5"), dsd_neo, stand_in)
        got, _, err = install.run("open:0", *ASKED)
        if got == 1 and "shows no windows" in err and (WINDOWS or sys.platform == "darwin"):
            print("this session shows no windows: only the starts without one are checked")
            check("not started without a screen", not install.ran())
            left_alone(install)
            return 1 if failures else 0
        words(install)
        left_alone(install)
        no_window(Install(os.path.join(folder, "bare"), dsd_neo, None), install)
        if not WINDOWS:
            standard_streams_closed(install)
            signals(install)
            mac_package(MacPackage(os.path.join(folder, "a package \u00fc"), dsd_neo, stand_in, mac_script))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
