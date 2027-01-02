#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""What somebody sees who starts dsd-neo on the shared library for the first time, with the files that they have.

Usage: test_cli_first_start.py <off> <on> <1 with the terminal's display> <1 with radios> <case>

The two programs are dsd-neo with DSD_APP_LIBRARY 0 and 1. All programs of a case have one set of folders, across all
their starts, and at its end nothing may be there that the case does not know. The files come from
tests/fixtures/first_start. For Linux, where the folders follow the environment.
"""

import os
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

from test_cli_library_start import Home
from test_cli_start_systems import LIMIT, QUIET, answers_to, check, failures

FIXTURES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fixtures", "first_start")
MADE = "3 saved systems were made of your imports.\n"
LEFT = "1 import could not become a saved system: it does not say how to receive the system.\n"
# The systems of the fixtures, and where their imports say that they are.
FREQUENCIES = {"County \u2014 West": "851.0125", "Harbor \u2014 2 repeaters": "453.1125",
               "Metro \u2014 North": "451.0125"}
SYSTEMS = list(FREQUENCIES)
STORES = ("saved_systems", "scan_lists", "decryption_profiles", "settings")
NEW = [("> ", "n")]  # "something new", after which the setup asks
FIRST_QUESTION = "Selection [1]: "  # the setup's, which a program waits at until it is ended
RTL_TCP = b"RTL0" + bytes((0, 0, 0, 5, 0, 0, 0, 29))  # how a receiver in the network begins
# What the library and a run on it may leave, below the folder of a case; a folder has '/' at its end.
KNOWN = (r"config/(dsd-neo/)?|data/|cache/|run/|a\.wav"
         r"|config/dsd-neo/library(\.lock|\.made|\.takeover\.lock|/(mark|(" + "|".join(STORES) + r")\.json)?)"
         r"|config/dsd-neo/library\.sessions/(\d+(\.lock|/(files)?))?"
         r"|data/dsd-neo/(DSD-neo/(shared-with(\.lock)?)?)?"
         r"|data/dsd-neo/DSD-neo/Call recordings/(tidy\.lock|[^/]+/(folder\.json|recordings\.(jsonl|lock))?)?")
# Where the programs would keep something if they did not go by the folders that they are told.
REAL = [os.path.expanduser(os.path.join("~", *path)) for path in
        ((".config", "dsd-neo"), (".local", "share", "dsd-neo"), (".cache", "dsd-neo"))]
if sys.platform == "win32":
    REAL += [os.path.join(os.environ[name], "dsd-neo") for name in ("APPDATA", "LOCALAPPDATA") if name in os.environ]
elif sys.platform == "darwin":
    REAL += [os.path.expanduser(os.path.join("~", "Library", *path)) for path in
             (("Application Support", "dsd-neo"), ("Caches", "dsd-neo"), ("Preferences", "com.dsd-neo.plist"),
              ("Preferences", "com.dsd-neo.DSD-neo.plist"))]
# Where Qt itself lies. All else that it reads from the environment can name a folder, or a file with its settings.
FINDS_QT = ("QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "QML_IMPORT_PATH", "QML2_IMPORT_PATH")


def below(top):
    """Each name below top, with '/' in it and at the end of a folder's, and the bytes of a file."""
    found = {}
    for folder, folders, names in os.walk(top):
        shown = os.path.relpath(folder, top).replace(os.sep, "/") + "/"
        shown = "" if shown == "./" else shown
        found.update({shown + name + "/": None for name in folders})
        for name in names:
            with open(os.path.join(folder, name), "rb") as file:
                found[shown + name] = file.read()
    return found


def real_ones():
    """Names and times alone, and only on a runner of GitHub: the folders of somebody who uses this computer are not
    looked at. A folder that is not there is told too."""
    if os.environ.get("GITHUB_ACTIONS") != "true":
        return None
    found = {}
    for top in REAL:
        found[top] = os.lstat(top).st_mtime_ns if os.path.lexists(top) else None
        for folder, folders, names in os.walk(top):
            paths = [os.path.join(folder, name) for name in folders + names]
            found.update({path: os.lstat(path).st_mtime_ns for path in paths})
    return found


def check_real_ones(before):
    """They are as they were when real_ones() gave before; else it says what of them is not, by its name alone."""
    now = real_ones()
    if now == before:
        return
    said = ["came: " + path for path in now if path not in before]
    said += ["went: " + path for path in before if path not in now]
    for path in before:
        if path in now and now[path] != before[path]:
            said.append(("came: " if before[path] is None else "went: " if now[path] is None else "changed: ") + path)
    check("the folders of the user who runs this are as they were", False, "\n".join(said))


def soon(done):
    """Whether done() comes true before the time is up."""
    end = time.monotonic() + LIMIT
    while not done():
        if time.monotonic() > end:
            return False
        time.sleep(0.01)
    return True


class Session:
    """A program without a terminal that runs beside others. It is ended and waited for, whatever happens."""

    def __init__(self, user, *line, **more):
        self.log = os.path.join(user.folder, "run", "session.log")
        with open(self.log, "wb") as log:
            self.process = subprocess.Popen(line, env=user.environment(None), stdout=log, stderr=log, **more)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait(LIMIT)
        os.remove(self.log)

    def said(self):
        with open(self.log, encoding="utf-8", errors="replace") as log:
            return log.read()

    def plays(self, seconds):
        """Gives it that much sound on its input. Whether it takes all of it: a pipe alone holds less than a second."""
        pipe = self.process.stdin.fileno()
        os.set_blocking(pipe, False)
        left = int(seconds * 2 * 48000)
        end = time.monotonic() + LIMIT
        while left > 0 and time.monotonic() < end and self.process.poll() is None:
            if select.select([], [pipe], [], 0.1)[1]:
                left -= os.write(pipe, bytes(min(left, 4096)))
        return left == 0

    def ends(self):
        """What it exits with by itself; None when it does not."""
        return self.process.returncode if soon(lambda: self.process.poll() is not None) else None


class User(Home):
    """Somebody with the files of an older version, and a receiver in the network that config.ini names."""

    drops = Home.drops + ("XDG_", "QT_", "QML", "QSG_", "QV4_", "PULSE_")

    def __init__(self, folder):
        super().__init__(folder)
        self.receiver = socket.create_server(("127.0.0.1", 0))
        self.receiver.settimeout(LIMIT)
        self.old = {}
        for name in ("cache", "run"):
            os.mkdir(os.path.join(folder, name), 0o700)

    def environment(self, extra):
        env = super().environment(extra)
        del env["DSD_TEST_CONFIG_DIR"]
        env.update({name: os.environ[name] for name in FINDS_QT if name in os.environ})
        cache, run = (os.path.join(self.folder, name) for name in ("cache", "run"))
        env.update(XDG_CACHE_HOME=cache, LOCALAPPDATA=cache, XDG_RUNTIME_DIR=run, TMPDIR=run,
                   XDG_STATE_HOME=os.path.join(self.folder, "state"), XDG_CONFIG_DIRS=os.path.join(self.folder, "none"))
        return env

    def has(self, version, *names):
        """The files of that version, or those of names alone."""
        source = os.path.join(FIXTURES, version)
        for name in below(source):
            if not name.endswith("/") and (not names or name.startswith(names)):
                with open(os.path.join(source, name), encoding="utf-8") as text:
                    self.put(name, text.read().replace("192.0.2.10", "127.0.0.1").replace(
                        "rtltcp_port = 1234", "rtltcp_port = {}".format(self.receiver.getsockname()[1])))
        self.old = self.all()

    def all(self):
        """Each file that is the user's."""
        return below(self.folder)

    def asks(self, what, program, answers, *line, extra=None):
        """What a program says on a terminal up to the setup's first question. That has to come, and the program is
        ended while it waits there."""
        code, out, left = self.ask(program, answers, *line, extra=extra, until=FIRST_QUESTION)
        came = not left and out.rstrip("\n").endswith(FIRST_QUESTION) and code == -signal.SIGTERM
        check("{}: it comes to the setup's question".format(what), came, "{} {}\n{}".format(code, left, out))
        return out

    def look(self, known=KNOWN, changing="(?!)", going="(?!)"):
        """What was there is as it was, but for what changes at each start, which is there with something in it, and for
        what goes. What is new is known."""
        now = self.all()
        for name, content in self.old.items():
            is_same = name in now and now[name] == content
            is_changed = bool(now.get(name)) and re.fullmatch(changing, name)
            check("{} is as it was".format(name), is_same or is_changed or re.fullmatch(going, name))
        new = [name for name in now if name not in self.old and not re.fullmatch(known, name)]
        check("nothing else was made", not new, new)


def page(out):
    """The names in the numbered list, and what stands between its last line and the prompt."""
    listed = re.match(r"Your systems [^\n]*\n((?: +\d+ {2}[^\n]*\n)+)(.*?)> ", out, re.DOTALL)
    if not listed:
        return [], "no list"
    return [re.split(r" {2,}", row)[0] for row in re.findall(r"(?m)^ +\d+ {2}(.*)$", listed[1])], listed[2]


def above_the_setup(out):
    """What stands between the setup's introduction and its first question."""
    begins = re.search(r"\[brackets\]\.\n(.*?)\nChoose input source", out, re.DOTALL)
    return begins[1] if begins else "no setup"


def starts(user, program, name):
    """The system comes to the receiver of config.ini on the frequency of its import, is received, and ends as asked."""
    def heard():
        return [row.get("lastHeard", 0) for row in user.saved("saved_systems") if row["name"] == name][0] > 0

    check("{} was not heard yet".format(name), not heard())
    with Session(user, program, "--system", name, *QUIET, stdin=subprocess.DEVNULL) as session:
        with user.receiver.accept()[0] as radio:
            radio.settimeout(0.02)
            radio.sendall(RTL_TCP)

            def opened():
                try:
                    radio.sendall(bytes(960))
                except OSError:
                    pass  # it takes no more just now, or has ended
                return heard() or session.process.poll() is not None

            goes_on = soon(opened) and session.process.poll() is None
            check("{} is received".format(name), goes_on and heard(), session.said())
            session.process.send_signal(signal.SIGINT)
            code = session.ends()  # before the radio goes: the session would come again, and the next one wait for it
        said = session.said()
    check("{} ends as asked".format(name), code == 0, "{}\n{}".format(code, said))
    check("{} is on its frequency".format(name), ":{}M:30:2:24:".format(FREQUENCIES[name]) in said, said)


def terminal_user(user, _, on, __, has_radio):
    """Imports of v2.14.1 and a config.ini: a list of them at the first start, told once, and each on its receiver."""
    user.has("v2.14.1")
    out = user.asks("first", on, NEW)
    listed = SYSTEMS + ["config.ini"]
    check("first: the imports, then config.ini, and what became of them", page(out) == (listed, MADE + LEFT), out)
    user.look()
    out = user.asks("second", on, NEW, "--systems")
    check("second: the same list, and nothing is told", page(out) == (listed, ""), out)
    check("second: on the receiver of config.ini", out.split("> ")[0].count("  RTL-TCP") == 4, out)
    if has_radio:  # a build without one refuses the receiver
        for name in SYSTEMS:
            starts(user, on, name)
    user.look()


def nobody(user, _, on, has_display, __):
    """Nothing is there: the setup asks, nothing is told, and what it came to is there the next time."""
    shutil.rmtree(user.config)
    user.old = {}
    whole = answers_to("4", [("Selection [1]: ", "4"), ("Path to WAV", user.audio), ("Sample rate", "")],
                       [("Name for your list [", "First")], has_display)
    code, out, left = user.ask(on, whole)
    check("first: the setup, to its end", code == 0 and not left and "Saved in your list as \"First\"." in out, out)
    check("first: no list, and nothing is told", "Your systems" not in out and above_the_setup(out) == "", out)
    user.look()
    out = user.asks("second", on, NEW)
    check("second: it is there, and nothing is told", page(out) == (["First"], ""), out)
    user.look()


def left_out(user, _, on, __, ___):
    """An import from before the record said how to receive one: it is told, and stays a file."""
    user.has("v2.14.1", "config.ini", "imports/Valley")
    out = user.asks("first", on, NEW)
    check("first: config.ini alone, and why", page(out) == (["config.ini"], LEFT), out)
    out = user.asks("second", on, NEW)
    check("second: nothing is told", page(out) == (["config.ini"], ""), out)
    user.look()


def old_version_runs(user, off, on, _, __):
    """A program that knows nothing of the library plays while it is made, and is used again afterwards."""
    user.has("v2.14.1")
    folder = os.path.join(user.config, "library")
    with Session(user, off, "-i", "-", "-fs", *QUIET, stdin=subprocess.PIPE) as old:
        check("the old version plays", old.plays(3), old.said())
        out = user.asks("beside it", on, NEW)
        check("beside it: the list is made", page(out) == (SYSTEMS + ["config.ini"], MADE + LEFT), out)
        check("beside it: the old version plays on", old.plays(3), old.said())
        library = below(folder)
        check("beside it: the library is there", {store + ".json" for store in STORES} < set(library), sorted(library))
        old.process.stdin.close()
        check("the old version ends with its input", old.ends() == 0 and "Exiting." in old.said(), old.said())
    check("its end leaves the library", below(folder) == library)
    out = user.asks("the old version again", off, [])
    check("the old version has no list", "Your systems" not in out and above_the_setup(out) == "", out)
    check("the old version leaves the library", below(folder) == library)
    user.look()


CASES = {"terminal_user": terminal_user, "nobody": nobody, "left_out": left_out, "old_version_runs": old_version_runs}


def main():
    off, on = (os.path.abspath(path) for path in sys.argv[1:3])
    real = real_ones()
    with tempfile.TemporaryDirectory() as folder:
        os.chdir(folder)
        user = User(folder)
        with user.receiver:
            CASES[sys.argv[5]](user, off, on, sys.argv[3] == "1", sys.argv[4] == "1")
        os.chdir("/")
    check_real_ones(real)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
