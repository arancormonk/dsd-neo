#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The first start on the shared library with both whole programs, one after the other and beside each other.

Usage: test_gui_first_start.py <case> <window> [<window off> <terminal off> <terminal on> <terminal that only joins>]

As tests/cli/test_cli_first_start.py, with the desktop window built to work on the library. first_start_eye.cpp in it
says what is on its screen and presses its buttons. first_start_hand.cpp in both programs holds one at a step of its
start, so that no case depends on how fast anything is.

The environment gives each case its folders on Linux. Elsewhere only the cases of the window alone run, in the folders
of Qt's test mode: no case reads or writes those of the user.
"""

import hashlib
import json
import os
import re
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import uuid

if os.name == "posix":
    import pty

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "cli"))

from test_cli_first_start import (FIRST_QUESTION, FIXTURES, KNOWN, LEFT, MADE, NEW, STORES, SYSTEMS, User,
                                  above_the_setup, below, page, real_ones, soon)
from test_cli_start_systems import LIMIT, QUIET, check, failures

CAPTURES = os.path.join(FIXTURES, "..", "iq")
# What the window writes at each start, and what it may make beside the library.
CHANGING = r"config/dsd-neo/(dsd-neo-app\.ini|DSD-neo\.(conf|ini))|data/dsd-neo/DSD-neo/call_history(_seen)?\.json"
BUNDLE = r"config/dsd-neo/imports/bundles/[0-9a-f-]{36}/group\.csv"  # the one import of the window's fixture
KNOWN_TOO = "|".join((
    KNOWN, CHANGING, r"(cache|run)/.*", r"config/dsd-neo/window\.(lock|socket)",
    r"config/dsd-neo/imports/(\.staging/|bundles/([0-9a-f-]{36}/)?)?", BUNDLE + r"(\.rr)?",
    r"data/dsd-neo/DSD-neo/diagnostics/(.*\.log)?"))


# Steps of a start that first_start_hand.cpp knows.
ALONE_LOOKED = "AloneLooked"  # it alone may make a library, and there is none
LISTS_READY = "Replace:/library"  # all of it is written, and is to be put in its place
MADE_IT = "Made"  # it is in place, and nothing else is done
DECIDED = "Decided"  # all is settled; what the program does next is its own


class Hand:
    """Holds a program at the step stop."""

    def __init__(self, stop):
        self.test = socket.create_server(("127.0.0.1", 0))
        self.test.settimeout(LIMIT)
        self.variables = {"DSD_TEST_HAND": str(self.test.getsockname()[1]), "DSD_TEST_STOP": stop}
        self.held = None
        self.process = 0

    def wait(self):
        self.held = self.test.accept()[0]
        self.held.settimeout(LIMIT)
        with self.held.makefile("r", encoding="ascii") as said:
            self.process = int(said.readline())

    def kill(self):
        os.kill(self.process, signal.SIGKILL)
        self.let_go()

    def let_go(self):
        self.held.close()
        self.test.close()


class Terminal:
    """A program on a terminal of its own, which lives until the case ends it, whatever happens."""

    def __init__(self, user, *line, extra=None):
        self.master, slave = pty.openpty()
        self.process = subprocess.Popen(line, env=user.environment(extra), stdin=slave, stdout=slave, stderr=slave,
                                        start_new_session=True)
        os.close(slave)
        self.said = b""
        self.reader = threading.Thread(target=self.read)
        self.reader.start()

    def read(self):
        """Takes what it says, so that it never waits for a reader."""
        while self.process.poll() is None:
            if select.select([self.master], [], [], 0.1)[0]:
                try:
                    self.said += os.read(self.master, 65536)
                except OSError:
                    return

    def says(self, text):
        """Whether that comes before it ends."""
        wanted = text.encode()
        return soon(lambda: wanted in self.said or self.process.poll() is not None) and wanted in self.said

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait(LIMIT)
        self.reader.join(LIMIT)
        os.close(self.master)


class Window:
    """The window as a process, and its eye."""

    def __init__(self, user, program, extra=None):
        self.eye = socket.create_server(("127.0.0.1", 0))
        self.eye.settimeout(LIMIT)
        variables = {"DSD_TEST_EYE": str(self.eye.getsockname()[1]), "QT_QPA_PLATFORM": "offscreen",
                     "QT_QUICK_BACKEND": "software", "QT_FORCE_STDERR_LOGGING": "1"}
        variables.update(extra or {})
        self.log = os.path.join(user.folder, "run", "window.log")
        with open(self.log, "ab") as log:
            self.process = subprocess.Popen([program], env=user.environment(variables), stdin=subprocess.DEVNULL,
                                            stdout=log, stderr=log)
        self.talk = self.lines = None
        try:
            self.talk = self.eye.accept()[0]
            self.talk.settimeout(LIMIT)
            self.lines = self.talk.makefile("r", encoding="utf-8")
        except OSError:
            self.__exit__()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait(LIMIT)
        for thing in (self.lines, self.talk, self.eye):
            if thing is not None:
                thing.close()

    def ask(self, line):
        self.talk.sendall(line.encode() + b"\n")
        return json.loads(self.lines.readline())

    def look(self):
        return self.ask("look")["items"]

    def texts(self, name=None):
        return [item["text"] for item in self.look() if item["text"] and name in (None, item["name"])]

    def comes_to(self, what, *wanted):
        """Waits until all of these names or texts are on the screen, and says what is there then."""
        end = time.monotonic() + LIMIT
        while True:
            there = {said for item in self.look() for said in item.values()}
            if there.issuperset(wanted):
                return there
            if time.monotonic() > end:
                check(what, False, "{} is not in {}".format(wanted, sorted(there)))
                return there
            time.sleep(0.05)

    def press(self, what):
        check("{} can be pressed".format(what), self.ask("press " + what)["pressed"])

    def press_until(self, what, wanted):
        """For a button that takes no press until it has stood still for a moment: the user presses it again."""
        def comes():
            if any(wanted in item.values() for item in self.look()):
                return True
            self.ask("press " + what)
            return False

        check("{} comes of {}".format(wanted, what), soon(comes), self.texts())

    def told(self):
        """All that the card says."""
        return self.texts("libraryNoticeText")

    def close(self):
        """As the user closes it. It has to end by itself."""
        self.ask("close")
        check("the window closes", self.process.wait(LIMIT) == 0, self.process.returncode)


def sealed(folder):
    """The sums of a restore that waits, whose files name the folder of this case now."""
    path = os.path.join(folder, "manifest.json")
    with open(path, encoding="utf-8") as text:
        manifest = json.load(text)
    for file in manifest["files"]:
        with open(os.path.join(folder, file["path"]), "rb") as content:
            content = content.read()
        file.update(sha256=hashlib.sha256(content).hexdigest(), size=len(content))
    said = json.dumps(manifest, separators=(",", ":"), sort_keys=True).encode()
    with open(path, "wb") as out:
        out.write(said)
    with open(os.path.join(folder, "COMMITTED"), "w", encoding="ascii") as out:
        out.write(hashlib.sha256(said).hexdigest())


class WindowUser(User):
    """Who has the window's data where the window says that it is."""

    def __init__(self, folder, window):
        super().__init__(folder)
        self.window = window
        folders = self.cleared()
        self.window_data = folders[0]
        self.is_told = folders == [os.path.join(self.data, "dsd-neo", "DSD-neo")]
        if not self.is_told and any(os.path.lexists(path) for path in folders):
            raise RuntimeError("no folders for a test: {}".format(folders))

    def cleared(self):
        """Has the window remove the folders that Qt's test mode gives this run alone, where it has some, and say which
        ones. Otherwise its data folder, as the environment has it."""
        asks = self.environment({"DSD_TEST_FOLDER": "1", "QT_QPA_PLATFORM": "offscreen"})
        said = subprocess.check_output([self.window], env=asks, stdin=subprocess.DEVNULL, timeout=LIMIT).decode()
        return [os.path.normpath(line) for line in said.splitlines()]

    def environment(self, extra):
        env = super().environment(extra)
        env.update(APPDATA=env["XDG_CONFIG_HOME"], DSD_TEST_SETTINGS=env["XDG_CONFIG_HOME"],
                   DSD_TEST_RUN=str(os.getpid()))
        if sys.platform == "darwin":
            env["HOME"] = os.environ["HOME"]  # Qt's test mode puts its folder in there, and looks for it by this name
        return env

    def put(self, name, text, top=None):
        """What the fixture has in the data folder goes to the one of the window."""
        data = "data/dsd-neo/DSD-neo/"
        if top == self.folder and name.startswith(data):
            name, top = name[len(data):], self.window_data
        if not self.is_told and name.endswith("DSD-neo.conf"):
            name = name[:-4] + "ini"  # as Qt calls it where it is no native file
        return super().put(name, text, top)

    def all(self):
        """Also of a data folder elsewhere, as if it were in its place."""
        found = super().all()
        if not self.is_told:
            found.update({"data/dsd-neo/DSD-neo/" + name: content for name, content in below(self.window_data).items()})
        return found

    def leave(self):
        if not self.is_told:
            for path in self.cleared():
                check("nothing is left in " + path, not os.path.lexists(path))


def brings_window(user, restore=False):
    """The lists and settings of somebody who uses the window, with a recorded file as long as the journal says. With
    restore one that was confirmed waits for the next start."""
    source = os.path.join(FIXTURES, "window")
    for name in below(source):
        path = os.path.join(source, name)
        if os.path.isfile(path) and (restore or "restore-pending" not in name):
            with open(path, encoding="utf-8") as text:
                said = text.read().replace("@HOME@/data/dsd-neo/DSD-neo", user.window_data.replace(os.sep, "/"))
            said = said.replace("@CAPTURES@", CAPTURES.replace(os.sep, "/"))
            written = user.put(name, said, user.folder)
            if name.endswith("recordings.jsonl"):
                record = json.loads(said)
                user.recorded = os.path.join(os.path.dirname(written), record["file"])
                with open(user.recorded, "wb") as audio:
                    audio.write(bytes(44 + 2 * 8 * record["duration_ms"]))
    if restore:
        sealed(os.path.join(user.window_data, "restore-pending"))
    user.old = user.all()


def with_the_rest(user):
    user.has("v2.14.1")
    brings_window(user)


class Case:
    """The programs, and what the cases do with them again and again."""

    def __init__(self, user, window, *others):
        self.user, self.window = user, window
        self.old_window, self.off, self.on, self.joins = others or (None,) * 4
        self.changes = self.makes = self.removes = "(?!)"  # what this case does beside what every start may do

    def look(self):
        self.user.look(KNOWN_TOO + "|" + self.makes, CHANGING + "|" + self.changes, self.removes)

    def terminal(self, what, program=None, extra=None, has_list=True):
        """The names that the terminal lists, and all that it tells above its first question. Without a list its setup
        asks."""
        out = self.user.asks(what, program or self.on, NEW if has_list else [], "--systems", extra=extra)
        return page(out) if has_list else ([], out.split("NOTICE: ")[0] + above_the_setup(out))

    def refused(self, what, why, program=None):
        """Without a list `--systems` says why, and that is all."""
        code, out, _ = self.user.ask(program or self.on, [], "--systems")
        is_right = code == 1 and re.fullmatch(why, out)
        check("{}: it says why, and ends".format(what), is_right, "{}\n{}".format(code, out))

    def opened(self, what, *wanted, systems=None, told=(), extra=None, dismisses=False):
        """Opens the window, waits for wanted, looks whether its cards are those of systems, in this order, and its
        notice says told, and closes it. What was seen for three seconds does not come again: a case that opens it once
        more dismisses it, to be sure."""
        with Window(self.user, self.window, extra) as window:
            there = window.comes_to(what, *wanted, *(systems or ()))
            self.shows(what, window, systems or [], told)
            if dismisses:
                window.press("libraryNoticeDismiss")
                check("{}: dismissed".format(what), soon(lambda: not window.told()), window.told())
            window.close()
        return there

    @staticmethod
    def shows(what, window, systems, told):
        """Nothing more, nothing less, and nothing twice."""
        cards = window.texts("savedSystemTitle")
        check("{}: its systems".format(what), cards == list(systems), cards)
        said = window.told()
        check("{}: what is told".format(what), said == list(told), said)

    def has_each_once(self, what, *names):
        said = sorted(row["name"] for row in self.user.saved("saved_systems"))
        check("{}: every system once".format(what), said == sorted(names), said)

    def has_what_the_window_had(self, what):
        """Its systems, scan lists and profile, each in the place and with all that it had, and the one import, which is
        a file of the library now, with its record."""
        there = self.user.all()
        bundles = [name for name in there if re.fullmatch(BUNDLE, name)]
        check("{}: the import is there once".format(what), len(bundles) == 1
              and there[bundles[0]] == self.user.old["data/dsd-neo/DSD-neo/imports/group.csv"], bundles)
        folder = bundles[0].split("/")[-2] if bundles else ""
        record = (there.get(bundles[0] + ".rr") or b"").decode().splitlines() if bundles else []
        check("{}: and its record".format(what), {"kind = group", "bundle = " + folder} <= set(record), record)
        for store in ("saved_systems", "scan_lists", "decryption_profiles"):
            was = json.loads(self.user.old["data/dsd-neo/DSD-neo/" + store + ".json"])
            now = self.user.saved(store)[:len(was)]  # those of the terminal come after them
            for row in was + now:
                if row.get("groupCsvPath"):
                    row["groupCsvPath"] = os.path.exists(row["groupCsvPath"]) and os.path.basename(row["groupCsvPath"])
            check("{}: the same {}".format(what, store), now == was, now)
        for row in self.user.saved("saved_systems"):
            if row["name"] == "Lakeside":
                path = os.path.join(self.user.folder, *bundles[0].split("/")) if bundles else ""
                is_it = os.path.exists(path) and os.path.samefile(row["groupCsvPath"], path)
                check("{}: it is the library's".format(what), is_it, row["groupCsvPath"])


WINDOWS = ["Lakeside", "Depot", "Recording"]
LISTS = ["Patrol", "Someday"]
IMPORTS = ["County", "Harbor \u2014 2 repeaters", "Metro"]  # as the window's cards call them
ALL = WINDOWS + IMPORTS
# In the order of the terminal's list: what was heard last, the other systems, the scan lists, and config.ini.
OF_WINDOW = ["Recording", "Lakeside", "Depot"] + LISTS
EVERYTHING = ["Recording", "Lakeside", "Depot"] + SYSTEMS + LISTS + ["config.ini"]
BROUGHT = "3 saved systems came from the terminal."
SHARED = "Both programs use the same lists and settings now."
LEFT_OUT = LEFT.strip()
WINDOW_FIRST = (r"The desktop window has to bring your saved data here first\. Close every DSD-neo terminal and open "
                r"the window once\.\n")
WELCOME = "onboardingScreen"
UNAVAILABLE = "Saved lists are unavailable."
OTHERS_RUN = ("Another DSD-neo was using your lists. Close it, then open this window again to share them. Until then "
              "each program keeps its own lists.")
RESTORED = (r"data/dsd-neo/DSD-neo/(decryption/.*|backup-restore-result\.json|signal-search-ranges\.json"
            r"|signal-search-history\.v1\.avoids\.json)|config/dsd-neo/library/decryption/(.*)?")
LOST = "Some of your saved systems could not be read. The file is kept."


def window_user(case):
    """Somebody who has used the window alone sees what was there, and nothing is said."""
    brings_window(case.user)
    for start in ("first", "second"):
        there = case.opened(start, systems=WINDOWS)
        check("{}: no welcome".format(start), WELCOME not in there, there)
    case.has_each_once("window alone", *WINDOWS)
    case.has_what_the_window_had("window alone")


def both_window_first(case):
    with_the_rest(case.user)
    case.opened("first", "configEntry", systems=ALL, told=(BROUGHT, SHARED, LEFT_OUT), dismisses=True)
    case.opened("second", systems=ALL)
    told = case.terminal("the terminal")
    check("the terminal has all, and is told too", told == (EVERYTHING, SHARED + "\n" + LEFT), told)
    told = case.terminal("the terminal again")
    check("the terminal tells it once", told == (EVERYTHING, ""), told)


def both_terminal_first(case):
    with_the_rest(case.user)
    case.refused("first the terminal", WINDOW_FIRST)
    check("and makes none", not case.user.has_library())
    case.opened("then the window", systems=ALL, told=(BROUGHT, SHARED, LEFT_OUT))
    told = case.terminal("then the terminal")
    check("then the terminal has all", told == (EVERYTHING, SHARED + "\n" + LEFT), told)


def nobody_window_first(case):
    case.opened("the window", WELCOME)
    check("a library is there", case.user.has_library())
    if case.on is not None:
        told = case.terminal("the terminal", has_list=False)
        check("nothing is told", told == ([], ""), told)


def nobody_terminal_first(case):
    told = case.terminal("the terminal", has_list=False)
    check("nothing is told", told == ([], ""), told)
    check("the terminal makes one", case.user.has_library())
    case.opened("the window", WELCOME)


def config_alone(case):
    case.user.has("v2.14.1", "config.ini")
    there = case.opened("the window", "configEntry", "config.ini")
    check("no welcome", WELCOME not in there, there)
    told = case.terminal("the terminal")
    check("the terminal has the same", told == (["config.ini"], ""), told)


def import_left_alone(case):
    """An import without a recipe and nothing else: the welcome page comes first, and what was left out after it."""
    case.user.has("v2.14.1", "imports/Valley")
    with Window(case.user, case.window) as window:
        there = window.comes_to("first", WELCOME, "Get started")
        check("the page is alone", "libraryNoticeCard" not in there, there)
        window.press("Get started")
        window.comes_to("after it", "listenHeaderTitle", "libraryNoticeLeftOut")
        case.shows("after it", window, [], [LEFT_OUT])
        window.close()


def not_ready(case):
    """An import without a recipe and a draft: seen in both, and started by none."""
    case.user.has("v2.14.1", "imports/Valley")
    brings_window(case.user)
    with Window(case.user, case.window) as window:
        window.comes_to("the card", "libraryNoticeLeftOut", *WINDOWS)
        case.shows("the card", window, WINDOWS, [LEFT_OUT])
        window.press("libraryNoticeLeftOut")
        window.comes_to("the sheet", "leftOutTitle", "leftOutRow")
        check("what was left out", len(window.texts("leftOutRow")) == 1 and "Valley" in window.texts("leftOutRow")[0],
              window.texts("leftOutRow"))
        window.press("leftOutDone")
        window.press("listenTab_scanLists")
        window.comes_to("the draft in the window", "Someday", "Not ready \u00b7 draft")
        window.close()
    out = case.user.asks("the terminal", case.on, NEW, "--systems")
    check("the whole page of the terminal", page(out) == (OF_WINDOW, SHARED + "\n" + LEFT), out)
    check("a draft in the terminal", re.search(r"\n +\d+ {2}Someday +scan list +draft\n", out), out)
    code, out, err = case.user.run(case.on, "--system", "Someday", *QUIET)
    check("it does not start", code == 1 and "\"Someday\" cannot start here: draft." in err, out + err)


def window_held(case):
    """The window is making the library, and has all of it ready: the terminal beside it works on no other lists. The
    window is ended at several steps, and the next one has every record once."""
    with_the_rest(case.user)
    hand = Hand(LISTS_READY)
    with Window(case.user, case.window, hand.variables):
        hand.wait()
        none = r"Library: this run works on no lists \(.*\)\n" + UNAVAILABLE + r" Try again\.\n"
        case.refused("the terminal beside it", none)
        check("and makes none", not case.user.has_library())
        hand.kill()
    told = killed_window(case, MADE_IT, case.terminal)
    check("the terminal beside it then", told == (EVERYTHING, SHARED + "\n" + LEFT), told)
    told = killed_window(case, DECIDED, case.terminal)
    check("the terminal beside the next one", told == (EVERYTHING, ""), told)
    case.opened("afterwards", systems=ALL, told=(BROUGHT, SHARED, LEFT_OUT))
    case.has_each_once("afterwards", *WINDOWS, *SYSTEMS)
    case.has_what_the_window_had("afterwards")


def killed_window(case, stop, beside=None):
    """Ends the window at the step stop, where a library is in its place, or is not yet. What came of beside there."""
    hand = Hand(stop)
    with Window(case.user, case.window, hand.variables):
        hand.wait()
        check("{}: whether a library is there".format(stop), case.user.has_library() == (stop != LISTS_READY))
        told = beside("beside the window at " + stop) if beside else None
        hand.kill()
    return told


def killed_terminal(case, stop, beside=None):
    """The same with the terminal."""
    hand = Hand(stop)
    with Terminal(case.user, case.on, "--systems", extra=hand.variables):
        hand.wait()
        check("{}: whether a library is there".format(stop), case.user.has_library() == (stop != LISTS_READY))
        if beside:
            beside()
        hand.kill()


def terminal_held(case):
    """The terminal is making the library, and has all of it ready: the window beside it says that there are no lists
    now, and tries again."""
    case.user.has("v2.14.1")
    hand = Hand(LISTS_READY)
    with Terminal(case.user, case.on, "--systems", extra=hand.variables) as terminal:
        hand.wait()
        with Window(case.user, case.window) as window:
            there = window.comes_to("the window beside it", UNAVAILABLE, "Try again")
            check("no list is shown", "listenHeaderTitle" not in there and not case.user.has_library(), there)
            check("the terminal is still at it", terminal.process.poll() is None)
            hand.kill()
            terminal.process.wait(LIMIT)
            window.press("Try again")
            window.comes_to("then", *IMPORTS)
            case.shows("then", window, IMPORTS, [BROUGHT, SHARED, LEFT_OUT])
            window.close()
    case.has_each_once("then", *SYSTEMS)


def terminal_made(case):
    """The terminal has put the library in its place and is ended there: the window beside it works on that already.
    What was made of the imports is the terminal's to tell, and the next one does."""
    case.user.has("v2.14.1")
    killed_terminal(case, MADE_IT, lambda: case.opened("the window beside it", systems=IMPORTS,
                                                       told=(SHARED, LEFT_OUT), dismisses=True))
    told = case.terminal("the next terminal")
    check("the next terminal has each, and tells it", told == (SYSTEMS + ["config.ini"], MADE + LEFT), told)
    case.has_each_once("the next terminal", *SYSTEMS)


def both_killed(case):
    """Each is ended in turn, before and after the library is in its place, the other beside it in the end."""
    case.user.has("v2.14.1")
    killed_terminal(case, LISTS_READY)
    killed_window(case, LISTS_READY)
    case.refused("once a window began the terminal leaves it to that", WINDOW_FIRST)
    killed_window(case, MADE_IT)
    killed_terminal(case, DECIDED, lambda: case.opened("the window beside it", systems=IMPORTS,
                                                       told=(BROUGHT, SHARED, LEFT_OUT), dismisses=True))
    killed_window(case, DECIDED)
    case.opened("the next", systems=IMPORTS)
    told = case.terminal("the terminal")
    check("the terminal has each, and is told what waited", told == (SYSTEMS + ["config.ini"], LEFT), told)
    case.has_each_once("the next", *SYSTEMS)


def damaged(case):
    """A store is broken: whatever may be of a record in it stays, until the user has seen what was lost and goes on.
    There is one thing for each of those that clean up."""
    user = case.user
    brings_window(user)
    case.removes = r".*/recordings\.jsonl"  # with the one recording
    case.makes = (r"config/dsd-neo/library/(saved_systems\.json\.unreadable-1|incomplete|decryption/(keys/)?)"
                  r"|data/dsd-neo/DSD-neo/(replays/|replay_copies\.json|heard_talkgroups\.json)")
    case.opened("as it was", systems=WINDOWS)
    os.truncate(user.recorded, 300 << 20)  # over the limit of 250 MB
    user.old = {name: content for name, content in user.old.items() if not name.endswith(".wav")}
    replay = user.put("replays/left.wav", "sound", user.window_data)
    user.put("replay_copies.json", json.dumps([{"path": replay, "state": "pending"}]), user.window_data)
    heard = {"v": 1, "owner": str(uuid.uuid4()), "variant": 1, "id": 77, "first": 1, "last": 2}
    talkgroups = user.put("heard_talkgroups.json", json.dumps([heard]), user.window_data)
    key = user.put("library/decryption/keys/{}.hex.csv".format(uuid.uuid4()), "keyid,value0\n")
    os.utime(key, (1, 1))  # one that was just made is left alone

    def left():
        with open(talkgroups, encoding="utf-8") as text:
            has_heard = heard["owner"] in text.read()
        there = {"recording": os.path.exists(user.recorded), "replay copy": os.path.exists(replay),
                 "talkgroup": has_heard, "key file": os.path.exists(key)}
        return [what for what, is_there in there.items() if is_there]

    every = ["recording", "replay copy", "talkgroup", "key file"]
    user.put("library/saved_systems.json", "{broken")
    limit = os.path.join(user.window_data, "Call recordings", "tidy.lock")
    os.remove(limit)  # who looks at the storage limit makes it
    with Window(user, case.window) as window:
        window.comes_to("it is said", "libraryNoticeLeftOut")
        check("all that is said", window.told() == [LOST], window.told())
        window.press("libraryNoticeLeftOut")
        window.comes_to("with what it means", "Nothing is cleaned up until you have seen what was lost.")
        check("the limit was looked at", soon(lambda: os.path.exists(limit)))
        window.close()  # with what was begun there
    check("all of it is still there", left() == every, left())
    with Window(user, case.window) as window:  # whether the card comes again is a matter of how long it was seen
        window.comes_to("once more", "listenHeaderTitle")
        window.press("Settings")
        window.comes_to("the row", "settingsLeftOutRow")
        window.press("settingsLeftOutRow")
        window.comes_to("the button", "leftOutGoOn")
        check("nothing went before it is pressed", left() == every, left())
        window.press_until("leftOutGoOn", "leftOutNothing")
        window.close()
    with Window(user, case.window) as window:
        check("then all of it goes", soon(lambda: not left()), left())
        window.close()
    with open(user.store("saved_systems") + ".unreadable-1", "rb") as kept:
        check("the broken store is kept as it was", kept.read() == b"{broken")


def two_folders(case):
    """A shell with a config folder of its own: lists of its own, and each says so. None of the window's are in them."""
    user = case.user
    brings_window(user)
    case.opened("the window", systems=WINDOWS)
    other = os.path.join(user.folder, "other")
    case.makes = KNOWN.replace("config/", "other/")
    told = case.terminal("the terminal of the shell", extra={"XDG_CONFIG_HOME": other}, has_list=False)
    # A terminal cuts a long path in its middle.
    both = r"These are the lists in [^\n]*{}/dsd-neo\. Those in [^\n]*{}/dsd-neo were left as they are\.\n"
    check("it says so", re.fullmatch(both.format("ther", "nfig"), told[1]), told)
    said = "These are the lists in {}. Those in {} were left as they are."
    case.opened("the window again", systems=WINDOWS, told=(said.format(user.config, os.path.join(other, "dsd-neo")),))
    told = case.terminal("the terminal of the desktop")
    is_right = told[0] == OF_WINDOW and re.fullmatch(both.format("nfig", "ther"), told[1])
    check("it has the window's, and says so", is_right, told)


def restore_waits(case):
    """A restore that was confirmed before the update is applied first, and the library is made of what it brought."""
    brings_window(case.user, restore=True)
    data = "data/dsd-neo/DSD-neo/"
    stores = r"(saved_systems|decryption_profiles|imported_files|scan_lists)\.json"
    case.changes = data + stores
    case.removes = data + "(restore-pending|decryption)/.*"  # what was waiting, and the key files that it replaces
    case.makes = RESTORED
    case.opened("the window", "Backup restored", systems=WINDOWS + ["From the backup"])
    case.has_each_once("restored", "From the backup", *WINDOWS)
    check("the restore is through", not os.path.exists(os.path.join(case.user.window_data, "restore-pending")))
    told = case.terminal("the terminal")
    restored = ["Recording", "Lakeside", "Depot", "From the backup"] + LISTS
    check("the terminal has it", told == (restored, SHARED + "\n"), told)


def config_variable(case):
    """DSD_NEO_CONFIG names the config: the window says once that saved systems go by what it shows."""
    user = case.user
    user.has("v2.14.1", "config.ini")
    brings_window(user)
    mine = os.path.join(user.folder, "mine.ini")
    os.rename(os.path.join(user.config, "config.ini"), mine)
    user.old = user.all()
    extra = {"DSD_NEO_CONFIG": mine}
    said = "Saved systems use the settings shown here now. Check recording and upload before listening."
    case.opened("the window", "mine.ini", systems=WINDOWS, told=(said,), extra=extra, dismisses=True)
    case.opened("again", "mine.ini", systems=WINDOWS, extra=extra)
    settings = user.saved("settings")
    of_window = (settings["recording/recordCalls"], settings["recording/limitMb"])
    check("the window's recording settings count, not those of the config", of_window == ("true", "250"), settings)
    told = case.terminal("the terminal", extra=extra)
    check("the terminal", told == (OF_WINDOW + ["mine.ini"], SHARED + "\n"), told)


def old_lists_in_use(case):
    """A terminal that began without the library asks its questions: the window makes none until that is closed."""
    with_the_rest(case.user)
    with Terminal(case.user, case.on) as terminal:
        check("the terminal asks", terminal.says(FIRST_QUESTION), terminal.said)
        with Window(case.user, case.window) as window:
            there = window.comes_to("the window beside it", "libraryNoticeDismiss", *WINDOWS)
            check("it says why", window.told() == [OTHERS_RUN], window.told())
            check("it shows its own lists", window.texts("savedSystemTitle") == WINDOWS, there)
            check("and makes no library", not case.user.has_library())
            window.close()
        check("the terminal is still there", terminal.process.poll() is None)
    case.opened("afterwards", systems=ALL, told=(BROUGHT, SHARED, LEFT_OUT))
    case.has_each_once("afterwards", *WINDOWS, *SYSTEMS)


def old_version_again(case):
    """Older programs after the switch have the lists of that day, and leave the library alone."""
    with_the_rest(case.user)
    folder = os.path.join(case.user.config, "library")
    case.opened("the switch", systems=ALL, told=(BROUGHT, SHARED, LEFT_OUT), dismisses=True)
    library = below(folder)
    check("the library is there", {store + ".json" for store in STORES} < set(library), sorted(library))
    with Window(case.user, case.old_window) as window:
        window.comes_to("the old window", *WINDOWS)
        check("it has its own lists", window.texts("savedSystemTitle") == WINDOWS and not window.told(), window.texts())
        window.close()
    told = case.user.asks("the old terminal", case.off, [])
    check("the old terminal has no list", "Your systems" not in told and above_the_setup(told) == "", told)
    check("the library is as it was", below(folder) == library)
    case.opened("the new window", systems=ALL)


def joins_only(case):
    """The program that makes no first library (value 2) beside the one that does."""
    with_the_rest(case.user)
    case.refused("first", r"There is no shared list of saved systems yet\.\n", case.joins)
    check("first it makes none", not case.user.has_library())
    case.opened("the window", systems=ALL, told=(BROUGHT, SHARED, LEFT_OUT))
    told = case.terminal("then", case.joins)
    check("then it has the same", told == (EVERYTHING, SHARED + "\n" + LEFT), told)


OF_THE_WINDOW = (window_user, nobody_window_first)
CASES = {case.__name__: case for case in (
    *OF_THE_WINDOW, both_window_first, both_terminal_first, nobody_terminal_first, config_alone, import_left_alone,
    not_ready, window_held, terminal_held, terminal_made, both_killed, damaged, two_folders, restore_waits,
    config_variable, old_lists_in_use, old_version_again, joins_only)}


def main():
    programs = [os.path.abspath(path) for path in sys.argv[2:]]
    real = real_ones()
    here = os.getcwd()
    with tempfile.TemporaryDirectory() as folder:
        folder = os.path.realpath(folder)
        os.chdir(folder)
        user = None
        try:
            user = WindowUser(folder, programs[0])
            case = Case(user, *programs)
            CASES[sys.argv[1]](case)
            case.look()
        finally:
            if user is not None:
                user.receiver.close()
                user.leave()
            os.chdir(here)
    check("the folders of the user who runs this are as they were", real_ones() == real)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
