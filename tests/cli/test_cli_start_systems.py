#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""dsd-neo starts what is saved in the shared library: by number, by name, by id.

Usage: test_cli_start_systems.py <dsd-neo> <dsd-neo on a library> <case>

The second program is dsd-neo that works on a library. The first does not: it knows neither the list nor its options.
For Linux, where the folder of the recordings follows the environment.
"""

import json
import os
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import wave

if os.name == "posix":
    import pty

A = "0a0b0c0d-0000-4000-8000-00000000000a"
B = "0a0b0c0d-0000-4000-8000-00000000000b"
C = "0a0b0c0d-0000-4000-8000-00000000000c"
SCAN = "0a0b0c0d-0000-4000-8000-00000000000d"
QUIET = ("--frontend", "none", "-o", "null")
LIMIT = 60
LISTS_CHANGED = "Scan lists are changed in the desktop window (dsd-neo --frontend gui)."
CHANGED = "in the desktop window (dsd-neo --frontend gui), or with \"Systems...\" in the menu of a running session."
failures = []


def check(what, ok, detail=""):
    if not ok:
        failures.append(what)
        print("FAIL: {}\n{}".format(what, detail), file=sys.stderr)


class Place:
    """A home of its own, with a config folder and a recording to play."""

    drops = ("DSD_", "LC_", "LANG")  # of the environment of who runs this

    def __init__(self, folder):
        self.folder = folder
        self.config = os.path.join(folder, "config", "dsd-neo")
        self.data = os.path.join(folder, "data")
        os.makedirs(self.config)
        self.audio = os.path.join(folder, "a.wav")
        with wave.open(self.audio, "wb") as audio:
            audio.setnchannels(1)
            audio.setsampwidth(2)
            audio.setframerate(48000)
            audio.writeframes(bytes(2 * 48000))

    def environment(self, extra):
        env = {name: value for name, value in os.environ.items() if not name.startswith(self.drops)}
        for name in ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XDG_SESSION_TYPE"):
            env.pop(name, None)
        env.update(LC_ALL="C.UTF-8", HOME=self.folder, XDG_CONFIG_HOME=os.path.dirname(self.config), XDG_DATA_HOME=self.data,
                   DSD_TEST_CONFIG_DIR=self.config, PULSE_SERVER="unix:" + os.path.join(self.folder, "none"))
        env.update(extra or {})
        return env

    def run(self, program, *arguments, extra=None):
        """Without a terminal."""
        done = subprocess.run([program] + list(arguments), env=self.environment(extra), stdin=subprocess.DEVNULL,
                              capture_output=True, timeout=LIMIT, check=False)
        return done.returncode, done.stdout.decode(), done.stderr.decode()

    def run_until(self, program, text, *arguments):
        """Without a terminal and without an input, which goes on for ever where no sound comes: it ends once it has said
        text."""
        with subprocess.Popen([program] + list(arguments), env=self.environment(None), stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as process:
            seen = ""
            for line in process.stdout:
                seen += line.decode("utf-8", "replace")
                if text in seen:
                    process.terminate()
        return seen

    def ask(self, program, answers, *arguments, extra=None, until=None):
        """On a terminal: each of answers, or what it gives, is typed once the text before it is there, as the last
        question, and at once after no text. None is the end of the input. Once all are typed, a program that has said
        until is ended: without that one with the default input goes on for ever where no sound comes."""
        master, slave = pty.openpty()
        process = subprocess.Popen([program] + list(arguments), env=self.environment(extra), stdin=slave, stdout=slave,
                                   stderr=slave, start_new_session=True)
        os.close(slave)
        seen = b""
        waiting = list(answers)
        new = 0
        end = time.monotonic() + LIMIT
        while time.monotonic() < end:
            if until and not waiting and until.encode() in seen:
                process.terminate()
                until = None
            if waiting and (not waiting[0][0] or (waiting[0][0].encode() in seen[new:] and seen.endswith((b": ", b"> ")))):
                new = len(seen)
                text = waiting[0][1]() if callable(waiting[0][1]) else waiting[0][1]
                os.write(master, b"\x04" if text is None else text.encode() + b"\n")
                waiting.pop(0)
            if select.select([master], [], [], 0.1)[0]:
                try:
                    some = os.read(master, 65536)
                except OSError:
                    some = b""
                if not some:
                    break
                seen += some
            elif process.poll() is not None:
                break
        if process.poll() is None and time.monotonic() >= end:
            process.kill()
        os.close(master)
        return process.wait(), seen.decode("utf-8", "replace").replace("\r\n", "\n"), waiting

    def store(self, name):
        return os.path.join(self.config, "library", name + ".json")

    def save(self, name, records):
        with open(self.store(name), "w", encoding="utf-8") as out:
            json.dump(records, out)

    def saved(self, name):
        with open(self.store(name), encoding="utf-8") as text:
            return json.load(text)

    def system(self, uid, name, **more):
        return dict({"uid": uid, "name": name, "sourceType": "file", "filePath": self.audio, "decodeFlag": "-fs"}, **more)

    def recordings(self):
        """Without the note of whose lists the folder is used with."""
        return [os.path.join(folder, name) for folder, _, names in os.walk(self.data) for name in names
                if not name.startswith("shared-with")]


def without_a_library(place, program):
    for options in (("--systems",), ("--list-systems",), ("--system", "County")):
        code, _, err = place.run(program, *options)
        check("old lists: {} is unknown".format(options[0]), code == 1 and "Unrecognized option (argument 1)" in err, err)
    _, out, _ = place.ask(program, [("Choose input source", None)], until="Starting interactive setup")
    check("old lists: the setup asks", "Starting interactive setup" in out and "Your systems" not in out, out)


def an_empty_one(place, program):
    code, out, err = place.run(program, "--list-systems")
    check("empty: prints nothing", code == 0 and out == "", err)
    _, out, _ = place.ask(program, [("Choose input source", None)], until="Starting interactive setup")
    check("empty: the setup asks at once", "Your systems" not in out and "Starting interactive setup" in out, out)


def by_option(place, program):
    place.run(program, "--list-systems")
    place.save("saved_systems", [place.system(A, "County", lastHeard=5), place.system(B, "Two"), place.system(C, "two\n\tb"),
                                 place.system("0a0b0c0d-0000-4000-8000-00000000000e", "Two"),
                                 {"uid": "0a0b0c0d-0000-4000-8000-00000000000f", "name": "Town", "sourceType": "usb"},
                                 place.system("0a0b0c0d-0000-4000-8000-000000000010", "Far", rrSid=1, rrSiteId=2, avoidSite=True),
                                 place.system("0a0b0c0d-0000-4000-8000-000000000011", "Odd", extraArgs="--print-config"),
                                 {"uid": "0a0b0c0d-0000-4000-8000-000000000012", "name": "--api-token=x", "sourceType": "usb"},
                                 place.system("0a0b0c0d-0000-4000-8000-000000000013", "--api-token=y"),
                                 place.system("0a0b0c0d-0000-4000-8000-000000000014", "--api-token=y")])
    place.save("scan_lists", [{"uid": SCAN, "name": "Night", "sourceType": "usb"}])
    code, out, err = place.run(program, "--list-systems")
    lines = out.split("\n")
    check("printed", code == 0 and lines[0] == "system\t" + A + "\tCounty" and "scan\t" + SCAN + "\tNight" in lines
          and "system\t" + C + "\ttwo\\n\\tb" in lines and len(lines) == 12, out + err)

    for options, words in ((("--system", "two"), ("Several are called \"two\"", "system:" + B)),
                           (("--system", "no\x1b[2J"), ("Nothing in your list has that name.",)),
                           (("--system", "--api-token=secret"), ("Nothing in your list has that name.",)),
                           (("--system", "--API-token=x"), ("It cannot start here: ",)),
                           (("--system", "--api-token=Y"), ("Several have that name. Ask for one by its id:",)),
                           (("--system", "nobody"), ("Nothing in your list is called \"nobody\".",)),
                           (("--system", "Town"), ("cannot start here: no frequency", CHANGED)),
                           (("--system", "Far"), ("cannot start here: avoided in its site list", CHANGED)),
                           (("--system", "Odd"), ("The program sets the display", CHANGED)),
                           (("--system", "night"), ("cannot start here: ", LISTS_CHANGED)),
                           (("--system", "County", "-fs"), ("Beside --system",)),
                           (("--system", "County", "-o", "nowhere"), ("-o",)),
                           (("--systems",), ("takes a terminal",))):
        code, out, err = place.run(program, *options)
        check("refused: {}".format(options), code == 1 and all(word in err for word in words) and "\x1b" not in err and "secret" not in err and "oken=" not in err, err)
    check("refused: nothing was made", place.recordings() == [])

    systems = place.saved("saved_systems")
    place.save("saved_systems", [place.system(A, "Two"), place.system(B, "Two", addedBy="terminal")])
    code, _, err = place.run(program, "--system", "two")
    check("refused: two of one name", code == 1 and "system:" + A + "\n" in err
          and "system:" + B + "  (from the terminal)\n" in err, err)
    place.save("saved_systems", [place.system(A, "Two", filePath=" //me:secret@192.0.2.1"), place.system(B, "TWO"),
                                 place.system(C, "Two", sourceType="tcp", host="me:secret@192.0.2.1", port=1)])
    code, out, err = place.run(program, "--system", "tWo")
    _, page, _ = place.ask(program, [("> ", None)])
    check("refused: a password is not shown", code == 1 and "system:" + A + "  (not known)\n" in err
          and "system:" + B + "  (a.wav)\n" in err and "      a.wav\n" in page and "      not known\n" in page
          and "secret" not in out + err + page, err + page)
    place.save("saved_systems", systems)

    place.save("scan_lists", [{"uid": A, "name": "Night", "sourceType": "usb"}])
    _, out, _ = place.run(program, "--list-systems")
    check("printed: an id that two have", "system\tsystem:" + A + "\tCounty" in out and "scan\tscan:" + A + "\tNight" in out
          and "system\t" + B + "\t" in out, out)
    with open(place.store("scan_lists"), "w", encoding="utf-8") as out:
        out.write("[")
    code, _, err = place.run(program, "--system", "night")
    check("not all of it can be read", code == 1 and "may be one of them" in err and "Nothing in your list" not in err, err)
    for name in ("county", "County"):  # which the list that cannot be read may have too, and that as it is written
        code, _, err = place.run(program, "--system", name, *QUIET)
        check("not by a name: " + name, code == 1 and "may be one of them. --list-systems prints the id of each one" in err
              and "Decoding only" not in err, err)
    for name in ("system:" + A, A):
        code, _, err = place.run(program, "--system", name, *QUIET)
        check("by its id: " + name, code == 0, err)
    with open(place.store("saved_systems"), encoding="utf-8") as text:
        systems = json.load(text)
    place.save("saved_systems", systems + [None])  # its own list is damaged: then it does not start by its id either
    code, _, err = place.run(program, "--system", "County", *QUIET)
    check("no start is promised", code == 1 and "--list-systems prints the id of each one" in err and "starts" not in err, err)
    code, _, err = place.run(program, "--system", A, *QUIET)
    check("nor is there one", code == 1 and "Decoding only" not in err, err)
    place.save("saved_systems", systems)
    place.save("scan_lists", [{"uid": SCAN, "name": "Night", "sourceType": "usb"}])

    began = int(time.time())
    for asked in ("county", A, "system:" + A):
        code, out, err = place.run(program, "--system", asked, *QUIET)
        check("started: " + asked, code == 0, err)
    heard = {row["uid"]: row.get("lastHeard", 0) for row in place.saved("saved_systems")}
    settings = place.saved("settings")
    check("started: noted", heard[A] >= began and heard[B] == 0 and settings["listen/lastStartedUid"] == A
          and settings["listen/lastStartedKind"] == "saved", str(heard) + str(settings))
    names = [os.path.basename(path) for path in place.recordings()]
    check("started: one recording folder, and the limit was looked at", names.count("folder.json") == 1 and "tidy.lock" in names,
          str(names))
    check("started: nothing of it is left", os.listdir(os.path.join(place.config, "library.sessions", "01")) in ([], ["files"]),
          str(os.listdir(os.path.join(place.config, "library.sessions"))))

    place.save("settings", {"recording/recordCalls": True})
    code, _, err = place.run(program, "--system", A, *QUIET, extra={"XDG_DATA_HOME": "/" + "x" * 5000})
    check("started: without a folder to record to", code == 0 and "Your calls are not recorded in this session" in err, err)


def by_number(place, program):
    code, out, left = place.ask(program, [("> ", "zzz"), ("> ", "night"), ("> ", ""), ("> ", "1")], "--systems", *QUIET)
    check("asked", code == 0 and not left and "   1  County  " in out and "Nothing has \"zzz\" in its name." in out
          and "With \"night\" in the name" in out and "cannot start here: " in out, out)
    code, out, left = place.ask(program, [("> ", None)])
    check("asked: the end of the input", code == 0 and not left and "Starting interactive setup" not in out, out)
    _, out, left = place.ask(program, [("> ", "n"), ("Choose input source", None)], until="Starting interactive setup")
    check("asked: something new", not left and "Starting interactive setup" in out, out)
    _, out, left = place.ask(program, [("> ", "n"), ("Choose input source", None)], "--systems", *QUIET,
                             until="Starting interactive setup")
    check("asked with the option: something new", not left and "Starting interactive setup" in out, out)
    for options, extra in (((), {"DSD_NEO_NO_BOOTSTRAP": "1"}), (("-i", place.audio, "-fs") + QUIET, None)):
        _, out, _ = place.ask(program, [], *options, extra=extra, until="Audio In")
        check("not asked: {} {}".format(options, extra), "Your systems" not in out and "interactive setup" not in out, out)
    code, out, _ = place.ask(program, [], "--systems", extra={"DSD_NEO_NO_BOOTSTRAP": "1"})
    check("not asked: the option", code == 1 and "forbids every question" in out, out)
    out = place.run_until(program, "Audio In")
    check("not asked: no terminal", "Your systems" not in out and "interactive setup" not in out, out)


def answers_to(mode, source, name, has_terminal_ui):
    """What is typed in the setup for the input source and the mode, and then for the name."""
    follows = [("Is this a trunked system?", "n")] if source[0][1] == "3" and mode == "16" else []
    front_end = [("Enable terminal frontend", "n")] if has_terminal_ui else []  # a build without one does not ask for it
    return (source + [("Selection [1]: ", mode)] + follows
            + [("Use PulseAudio for output?", "n"), ("Mute audio output", "y")] + front_end + name)


def of_the_setup(place, program, has_terminal_ui):
    def answers_of(mode, source, name):
        return answers_to(mode, source, name, has_terminal_ui)

    def file(rate=""):
        return [("Selection [1]: ", "4"), ("Path to WAV", place.audio), ("Sample rate", rate)]

    def name(text):
        return [("Name for your list [", text)]

    def systems():
        return {row["name"]: row for row in place.saved("saved_systems")}

    place.run(program, "--list-systems")
    names = []
    for mode in range(1, 15):
        place.save("saved_systems", [])  # without one the setup asks at once
        _, out, left = place.ask(program, answers_of(str(mode), file(), [] if mode == 7 else name(None)))
        check("setup: mode {}".format(mode), not left and ("Not in your list: X2-TDMA cannot be kept there." in out) == (mode == 7)
              and ("Saved in your list as" in out) == (mode != 7), out)
        names += systems()
    check("setup: saved with the proposed names", len(names) == 13 and "DMR a.wav" in names, str(names))

    place.save("saved_systems", [])
    place.ask(program, answers_of("4", file(), name("")))
    row = systems().get("DMR a.wav", {})
    check("setup: what was set", row.get("filePath") == place.audio and row.get("decodeFlag") == "-fs", str(row))
    something_new = [("> ", "n")]
    code, out, left = place.ask(program, something_new + answers_of("4", file(), []))
    check("setup: it is there already", code == 0 and not left and "Name for your list" not in out
          and "aved in your list" not in out and len(systems()) == 1, out)

    def taken_away():
        place.save("saved_systems", [])
        return "y"

    typed = answers_of("4", file(), [])
    _, out, left = place.ask(program, something_new + [(text, taken_away if "Mute" in text else answer) for text, answer in typed])
    check("setup: it was there before the questions", not left and "Name for your list" not in out
          and "Saved in your list as" in out and len(systems()) == 1, out)
    place.save("saved_systems", [])
    code, out, left = place.ask(program, answers_of("4", file(), name("")), "--interactive-setup")
    check("setup: asked for by its option", code == 0 and not left and "Your systems" not in out
          and "Saved in your list as" in out and list(systems()) == ["DMR a.wav"], out)
    _, out, left = place.ask(program, answers_of("5", file(), name("B")), "--interactive-setup", "--enc-lockout",
                             extra={"DSD_NEO_NO_BOOTSTRAP": "1"})
    check("setup: its option beside another one", not left and "B" in systems(), out)
    code, out, _ = place.ask(program, [], "-i", place.audio, "-fs", "-o", "null", "--wav-journal", "--interactive-setup")
    check("setup: the option as a value asks nothing", "interactive setup" not in out and "our list" not in out, out)
    place.save("saved_systems", [place.system(A, "DMR a.wav", decodeFlag="-fy")])
    _, out, left = place.ask(program, something_new + answers_of("4", file(), name("")), "--systems", "-o", "null")
    check("setup: a name that is taken", not left and "[DMR a.wav 2]: " in out and "DMR a.wav 2" in systems(), out)
    _, out, left = place.ask(program, something_new + answers_of("5", file(), name("  My\u00a0own\x01 ")))
    check("setup: a name of one's own", not left and "My\u00a0own" in systems(), out + str(list(systems())))
    _, out, left = place.ask(program, something_new + answers_of("6", file("96000"), []))
    check("setup: another rate", not left and "a sample rate other than 48000 cannot be kept there." in out, out)

    taken = socket.socket()
    taken.bind(("127.0.0.1", 0))
    radio = [("Selection [1]: ", "3"), ("rtl_tcp host", ""), ("rtl_tcp port", str(taken.getsockname()[1])),
             ("Center frequency", "450.5M"), ("RTL gain", ""), ("PPM", ""), ("DSP bandwidth", ""), ("Squelch", ""),
             ("Monitor gain", "")]
    before = systems()
    for mode, proposed in (("15", "AM 450.5 MHz"), ("16", "TETRA 450.5 MHz")):
        code, out, left = place.ask(program, something_new + answers_of(mode, radio, name("")))
        check("setup: an input that does not open is not saved", code != 0 and not left and "[" + proposed + "]: " in out
              and "aved in your list" not in out and systems() == before, out)
    taken.close()

    damaged = '[{{"uid":"{}","name":"A"}},null]'.format(A)
    saved = before
    with open(place.store("saved_systems"), "w", encoding="utf-8") as store:
        store.write(damaged)
    code, out, left = place.ask(program, something_new + answers_of("8", file(), []))
    with open(place.store("saved_systems"), encoding="utf-8") as store:
        check("setup: a damaged list stays as it is", code == 0 and not left and store.read() == damaged
              and "Not saved in your list: it cannot be read whole now." in out and "Name for your list" not in out, out)
    place.save("saved_systems", list(saved.values()))
    note = os.path.join(place.config, "library", "incomplete")
    with open(note, "w", encoding="utf-8") as store:
        store.write('{"id":"1","lost":[{"id":"2","store":"systems","why":"gone"}]}')
    code, out, left = place.ask(program, something_new + answers_of("8", file(), []))
    check("setup: nothing is added while systems are lost", code == 0 and not left and systems() == before
          and "Not saved in your list: it cannot be read whole now." in out and "Name for your list" not in out, out)
    os.remove(note)

    def other_library():
        with open(os.path.join(place.config, "library", "mark"), encoding="utf-8") as mark:
            text = mark.read()
        with open(os.path.join(place.config, "library", "mark"), "w", encoding="utf-8") as mark:
            mark.write(text.translate(str.maketrans("0123456789", "1234567890")))
        return ""

    def other_receiver():
        place.save("settings", {"receiver/choice": json.dumps({"kind": "usb", "rtlSerial": "0042"})})
        return ""

    place.save("settings", {})
    code, out, left = place.ask(program, something_new + answers_of("9", file(), [("Name for your list [", other_receiver)]))
    check("setup: compared with other settings", code == 0 and not left and systems() == before
          and "Not saved in your list. Your lists have changed meanwhile." in out, out)
    place.save("settings", {})
    code, out, left = place.ask(program, something_new + answers_of("9", file(), [("Name for your list [", other_library)]))
    check("setup: one that cannot be saved", code == 0 and not left and "Not saved in your list. " in out
          and systems() == before, out)


def of_a_config(place, program):
    config = os.path.join(place.config, "config.ini")
    text = ("[input]\nsource = \"file\"\nfile_path = \"{0}/a.wav\"\n[mode]\ndecode = \"dmr\"\n"
            "[profile.car]\ninput.file_path = \"{0}/car.wav\"\n")
    shutil.copy(place.audio, os.path.join(place.folder, "car.wav"))
    with open(config, "w", encoding="utf-8") as out:
        out.write(text.format(place.folder))
    before = os.stat(config)
    for asked, played in (("config.ini", "a.wav"), ("config.ini:car", "car.wav")):
        code, _, err = place.run(program, "--system", asked, *QUIET)
        check("config: " + asked, code == 0 and "Audio In Device: {}/{}\n".format(place.folder, played) in err, err)
    with open(config, encoding="utf-8") as now:
        check("config: as it was", now.read() == text.format(place.folder))
    after = os.stat(config)
    check("config: not written", (before.st_mtime_ns, before.st_ino) == (after.st_mtime_ns, after.st_ino))
    code, out, _ = place.ask(program, [("> ", lambda: (os.remove(config), "1")[1])], "--systems", *QUIET)
    check("config: gone after it was chosen", code == 1 and not os.path.exists(config), out)


class Listening:
    """A session of the system or the scan list A on a source of sound, or on a radio, that goes on until the session
    ends."""

    def __init__(self, place, program, settings=None, extra=None, scan=False, **more):
        self.place = place
        self.source = socket.create_server(("127.0.0.1", 0))
        self.source.settimeout(LIMIT)
        place.run(program, "--list-systems")
        store = "scan_lists" if scan else "saved_systems"
        place.save(store, [place.system(A, "County", sourceType="rtltcp" if scan else "tcp", host="127.0.0.1",
                                        port=self.source.getsockname()[1], **more)])
        place.save("settings", settings or {})
        self.process = subprocess.Popen([program, "--system", A] + list(QUIET), env=place.environment(extra),
                                        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.peer = self.source.accept()[0]
        self.peer.settimeout(0.02)
        if scan:
            self.peer.sendall(b"RTL0" + bytes((0, 0, 0, 5, 0, 0, 0, 29)))
        check("listening: noted", self.wait(lambda: place.saved(store)[0].get("lastHeard", 0) > 0))

    def wait(self, done):
        """Plays on until done() or the time is up."""
        end = time.monotonic() + LIMIT
        while time.monotonic() < end and self.process.poll() is None:
            if done():
                return True
            try:
                self.peer.sendall(bytes(960))
            except OSError:
                time.sleep(0.01)
        return bool(done())

    def stop(self, number=signal.SIGINT):
        """What it exits with, and what it said."""
        began = time.monotonic()
        self.process.send_signal(number)
        self.peer.close()
        try:
            _, err = self.process.communicate(timeout=LIMIT)
        except subprocess.TimeoutExpired:
            self.process.kill()
            _, err = self.process.communicate()
        self.source.close()
        return self.process.returncode, err.decode("utf-8", "replace"), time.monotonic() - began


def check_given_back(what, place):
    """No file made for a start is left, and no other program has to wait for anything."""
    slot = os.path.join(place.config, "library.sessions", "01")
    left = [name for name in os.listdir(slot) if name != "files"]
    with open(os.path.join(slot, "files"), "rb") as lease:
        used = lease.read()
    check(what + ": given back", left == [] and used == b"terminal program\0\0", "{} {}".format(left, used))


def without_an_engine(place, program, has_terminal_ui):
    """The setup holds a file of the library by then, and a front end that this build does not have ends it."""
    place.run(program, "--list-systems")
    imports = os.path.join(place.config, "imports")
    os.makedirs(imports, exist_ok=True)
    channels = os.path.join(imports, "map.csv")
    with open(channels, "w", encoding="utf-8") as out:
        out.write("ch,freq\n1,451000000\n")
    answers = [("> ", "n"), ("Selection [1]: ", "5"), ("TCP host", ""), ("TCP port", ""), ("Selection [1]: ", "4"),
               ("Is this a trunked system?", "y"), ("Channel map", channels), ("Group list", ""),
               ("Use PulseAudio for output?", "n"), ("Mute audio output", "y")]
    if has_terminal_ui:  # a build without one does not ask for it
        answers.append(("Enable terminal frontend", "n"))
    code, out, left = place.ask(program, answers, "--systems", "--api", "8080")
    check("no engine: refused", code == 1 and not left and "Imported channel map" in out and "API" in out, out)
    check_given_back("no engine", place)


def ended_by_a_signal(place, program):
    for number in (signal.SIGINT, signal.SIGTERM):
        session = Listening(place, program, dmrChannels=[{"lpcn": 1, "hz": 451000000}])
        made = os.path.join(place.config, "library.sessions", "01", "1")
        check("signal: its channels were there", os.path.isdir(made))
        code, err, _ = session.stop(number)
        check("signal: {}".format(number), code == 0, "{}\n{}".format(code, err))
        check_given_back("signal: {}".format(number), place)


def of_a_scan_list(place, program):
    target = {"uid": "a", "kind": "freq", "protocol": "dmr", "freqMhz": "450.5"}
    session = Listening(place, program, scan=True, entries=[target])
    made = os.path.join(place.config, "library.sessions", "01", "1")
    check("scan: its targets were there", os.path.isdir(made) and os.listdir(made) == ["County.csv"])
    code, err, _ = session.stop()
    check("scan: it ends", code == 0, "{}\n{}".format(code, err))
    settings = place.saved("settings")
    check("scan: noted", settings["listen/lastStartedUid"] == A and settings["listen/lastStartedKind"] == "scan", str(settings))
    names = [os.path.basename(path) for path in place.recordings()]
    check("scan: one recording folder, and the limit was looked at", names.count("folder.json") == 1 and "tidy.lock" in names,
          str(names))
    check_given_back("scan", place)
    place.save("scan_lists", [place.system(A, "County", sourceType="rtltcp", host="127.0.0.1", port=1, entries=[])])
    code, _, err = place.run(program, "--system", A, *QUIET)
    check("scan: nothing in it", code == 1 and "cannot start here: " in err and LISTS_CHANGED in err, err)


def refused(place, program):
    place.run(program, "--list-systems")
    taken = socket.socket()  # which nobody else gets, and where nobody listens
    taken.bind(("127.0.0.1", 0))
    port = taken.getsockname()[1]
    channels = [{"lpcn": 1, "hz": 451000000}]
    for what, system in (("by the bootstrap", place.system(A, "County", chanCsvPath="/no/such/map.csv", dmrChannels=channels)),
                         ("by its input", place.system(A, "County", sourceType="tcp", host="127.0.0.1", port=port,
                                                       dmrChannels=channels))):
        place.save("saved_systems", [system])
        code, _, err = place.run(program, "--system", A, *QUIET)
        check("refused " + what, code == 1, "{}\n{}".format(code, err))
        check("refused {}: not noted".format(what), "lastHeard" not in place.saved("saved_systems")[0])
        check("refused {}: no look at the limit".format(what), not any(path.endswith("tidy.lock") for path in place.recordings()))
        check_given_back("refused " + what, place)
    taken.close()


def recorder(place):
    """What makes a recording in the folder of the system A, each older than the limit allows beside another one."""
    folder = os.path.join(place.data, "dsd-neo", "DSD-neo", "Call recordings", "County (0a0b0c0d)")
    os.makedirs(folder)
    with open(os.path.join(folder, "folder.json"), "w", encoding="utf-8") as out:
        json.dump({"kind": "saved", "name": "County", "uid": A}, out)

    def record(name, start=1):
        with open(os.path.join(folder, name), "wb") as audio:
            audio.truncate(300000000)  # which takes no room
        with open(os.path.join(folder, "recordings.jsonl"), "a", encoding="utf-8") as journal:
            journal.write(json.dumps({"v": 1, "type": "publish", "t": 1, "id": name, "file": name, "start": start}) + "\n")
        return os.path.join(folder, name)

    return record


def the_last_pass(place, program):
    record = recorder(place)

    first = record("1.wav")
    session = Listening(place, program, {"recording/limitMb": 250})
    check("last pass: the first one", session.wait(lambda: not os.path.exists(first)))
    with open(os.path.join(place.data, "dsd-neo", "DSD-neo", "shared-with"), encoding="utf-8") as text:
        check("last pass: it is noted whose they are", json.load(text) == {"folders": [os.path.realpath(place.config)]})
    second = record("2.wav")
    code, err, _ = session.stop()
    check("last pass: after the session", code == 0 and not os.path.exists(second), "{}\n{}".format(code, err))
    check_given_back("last pass", place)


def switched_to_a_recording(place, program):
    """Once the session plays something else than at its start, no recording goes any more, whichever it plays."""
    record = recorder(place)
    played = record("1.wav", 1)
    other = record("2.wav", 2)
    session = Listening(place, program, extra={"DSD_TEST_SWITCH_TO": played})
    files = "/proc/{}/fd".format(session.process.pid)

    def plays_it():
        try:
            return played in [os.path.realpath(os.path.join(files, name)) for name in os.listdir(files)]
        except OSError:
            return False

    check("switched: it plays", session.wait(plays_it))
    place.save("settings", {"recording/limitMb": 250})
    code, err, _ = session.stop()
    check("switched: both stay", code == 0 and os.path.exists(played) and os.path.exists(other), "{}\n{}".format(code, err))


def a_disk_that_does_not_answer(place, program):
    sign = os.path.join(place.folder, "looks")
    session = Listening(place, program, extra={"DSD_TEST_DISK_HANGS": sign})
    check("no answer: it was asked", session.wait(lambda: os.path.exists(sign)))
    code, err, seconds = session.stop()
    check("no answer: it ends", code == 0 and seconds < 20, "{} {}\n{}".format(code, seconds, err))
    check_given_back("no answer", place)


def main():
    dsd_neo, on_a_library = (os.path.abspath(path) for path in sys.argv[1:3])
    cases = {
        "listed": lambda place: (without_a_library(place, dsd_neo), an_empty_one(place, on_a_library),
                                 by_option(place, on_a_library)),
        "asked": lambda place: (by_option(place, on_a_library), by_number(place, on_a_library)),
        "setup": lambda place: of_the_setup(place, on_a_library, sys.argv[4] == "1"),
        "config": lambda place: of_a_config(place, on_a_library),
        "scan": lambda place: of_a_scan_list(place, on_a_library),
        "signal": lambda place: ended_by_a_signal(place, on_a_library),
        "refused": lambda place: (refused(place, on_a_library), without_an_engine(place, on_a_library, sys.argv[4] == "1")),
        "last_pass": lambda place: the_last_pass(place, on_a_library),
        "switched": lambda place: switched_to_a_recording(place, on_a_library),
        "no_answer": lambda place: a_disk_that_does_not_answer(place, on_a_library),
    }
    with tempfile.TemporaryDirectory() as folder:
        cases[sys.argv[3]](Place(folder))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
