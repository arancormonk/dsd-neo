#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""When dsd-neo starts the library that the programs of a user share, and when it leaves everything as it was.

Usage: test_cli_library_start.py <off> <on> <makes no first one> <1 with the terminal's display> <case>

The three programs are dsd-neo with each value of DSD_APP_LIBRARY. For Linux, where the folders follow the environment.
"""

import os
import shutil
import sys
import tempfile

from test_cli_start_systems import A, QUIET, Place, answers_to, check, failures

WHY_NONE = "There is no shared list of saved systems yet."
WINDOW_FIRST = "The desktop window has to bring your saved data here first."
BEGINS = "\"dsd-neo --systems\" begins one."
NO_SESSION = ("-i", "missing.wav")  # a session that is over at once: its input is not there


class Home(Place):
    """A place with the folders as they were after an installation, and what came to them."""

    def anew(self):
        for folder in (os.path.dirname(self.config), self.data):
            shutil.rmtree(folder, ignore_errors=True)
        os.makedirs(self.config)

    def files(self):
        return {os.path.join(folder, name): os.stat(os.path.join(folder, name)).st_mtime_ns
                for top in (os.path.dirname(self.config), self.data)
                for folder, folders, names in os.walk(top) for name in folders + names}

    def has_library(self):
        return os.path.exists(os.path.join(self.config, "library", "mark"))

    def put(self, name, text, top=None):
        path = os.path.join(top or self.config, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as out:
            out.write(text)
        return path

    def put_import(self):
        self.put("config.ini", "[input]\nsource = \"rtl\"\nrtl_serial = \"TEST0001\"\n")
        self.put("imports/Metro - North group.csv", "1,D,One\n")
        self.put("imports/Metro - North group.csv.rr",
                 "kind = group\nsid = 7\nsite_ids = 41\npartial_enc_as_de = 1\nsystem_name = Metro\nsite_label = North\n"
                 "protocol = p25\ntune_hz = 851012500\ntrunking = 1\nscan_list = 0\nsimulcast = 0\nesk = 0\n")


def leaves_all(home, what, program, *line, extra=None, asked=None):
    before = home.files()
    answer = home.run(program, *line, extra=extra) if asked is None else home.ask(program, asked, *line, extra=extra)
    check("{}: nothing is made or changed".format(what), home.files() == before, str(home.files()) + str(answer))
    return answer


def ends_by_itself(home, on):
    """A line of which no session comes leaves everything as it is, though it asks for a screen: with no library, and
    beside one that it would leave word of."""
    _ends_by_itself(home, on)
    home.anew()
    home.ask(on, [("Choose input source", None)], until="Starting interactive setup")
    check("there is a library", home.has_library())
    home.save("saved_systems", [home.system(A, "County")])
    os.remove(os.path.join(home.config, "library.made"))
    _ends_by_itself(home, on)


def _ends_by_itself(home, on):
    config = home.put("some.ini", "version = 1\n[output]\nfrontend = \"terminal\"\n", home.folder)
    lists = home.put("some.csv", "851012500\n851025000\n", home.folder)
    for line in (("-h",), ("-O",), ("--rtl-list",), ("--airspy-list",), ("--print-config",), ("--dump-config-template",),
                 ("--validate-config", config), ("--list-profiles", "--config", config), ("--iq-info", "missing.iq.json"),
                 ("--calc-lcn", lists)):
        leaves_all(home, " ".join(line[:1]), on, "-N", *line)
    calculator = {"DSD_NEO_DMR_T3_CALC_CSV": lists}
    leaves_all(home, "the calculator by its variable", on, "-N", extra=calculator)
    for line in ((), ("--systems",), ("--system", "County")):
        code, out, _ = leaves_all(home, "the calculator before {}".format(line[:1]), on, *line, extra=calculator, asked=[])
        check("the calculator before {} runs".format(line[:1]), code == 0 and "2,851025000" in out and "Your" not in out, out)
    for line in (("--no-such-option",), ("stray",), ("-s", "fast"), ("--list-systems", "--systems"), ("--system", ""),
                 ("--systems", "-i", "rtl")):
        code, _, _ = leaves_all(home, "refused: " + " ".join(line), on, "-N", *line)
        check("refused: {} ends with 1".format(" ".join(line)), code == 1)
    leaves_all(home, "refused beside --system", on, "--system", "County", "-o", "nowhere", asked=[])
    leaves_all(home, "no question is allowed", on, "--systems", extra={"DSD_NEO_NO_BOOTSTRAP": "1"}, asked=[])
    _, out, _ = leaves_all(home, "help", on, "-h")
    check("help names the options", all(text in out for text in ("--systems  ", "--system <name>", "--list-systems")), out)


def with_a_screen(home, on, no_first, has_display):
    """Few lines make the first library, where somebody is there, and only the program that may. All others make none."""
    setup = ([("Choose input source", None)], "Starting interactive setup")
    begins = ([], "Digital Speech Decoder")
    shown = home.put("shown.ini", "version = 1\n[output]\nfrontend = \"terminal\"\n", home.folder)
    for line, (answers, until), makes in (
            ((), setup, True), (("--systems",), setup, True), (("--interactive-setup",), setup, True),
            (("-N",), begins, has_display), (("--frontend", "terminal"), begins, has_display),
            (("-N", "--interactive-setup"), setup if has_display else begins, has_display)):
        home.anew()
        _, out, _ = home.ask(on, answers, *line, until=until)
        check("{}: a library".format(line), home.has_library() == makes, out)
        home.anew()
        home.ask(no_first, [], *line, until=until)
        check("{}: none with the value 2".format(line), not home.has_library())
        if line:
            home.anew()
            home.run_until(on, "Digital Speech Decoder", *line)
            check("{}: none with nobody there".format(line), not home.has_library())
    # What can turn out wrong later in the start, and what names more than a screen.
    for line, extra in ((("-N", *NO_SESSION), None), (("-N", "-f3"), None), (("-N", "--config", shown), None),
                        (("--config", shown, *NO_SESSION), None), ((shown,), None), (("--frontend", "typo", "-N"), None),
                        (("-N", "--api", "1"), None), (("-N",), {"DSD_NEO_API_PORT": "1"}),
                        (("-N",), {"DSD_NEO_CONFIG": shown}), ((), {"DSD_NEO_CONFIG": "missing.ini"}),
                        ((), {"DSD_NEO_NO_BOOTSTRAP": "1"}), (("--system", "County"), None),
                        (("--systems", "-o", "null"), None), (("--list-systems",), None)):
        home.anew()
        home.ask(on, [], *line, extra=extra, until="Digital Speech Decoder")
        check("{} {}: none".format(line, extra), not home.has_library())
    # An option of the list says what is missing, and what begins one.
    for program, line, hint in ((on, ("--system", "County"), True), (on, ("--list-systems",), True),
                                (no_first, ("--systems",), False), (no_first, ("--system", "County"), False)):
        home.anew()
        code, out, _ = home.ask(program, [], *line)
        check("{} says why".format(line), code == 1 and WHY_NONE in out and (BEGINS in out) == hint, out)
    # The library reads config.ini too: what is wrong with it is not said for that.
    home.anew()
    home.put("config.ini", "version = 1\n[analog]\nnfm_bandwidth_hz = \"wide\"\n")
    _, out, _ = home.ask(on, *setup[:1], "--systems", until=setup[1])
    check("a complaint about the config", "nfm_bandwidth_hz" not in out and home.has_library(), out)
    # What another option has for its value asks for no setup.
    code, out, _ = home.ask(on, [], "-i", home.audio, "-fs", "-o", "null", "--api-token", "--interactive-setup")
    check("the option of the setup as a value", code == 0 and "our list" not in out and "setup" not in out, out)


def without_a_screen(home, on, no_first):
    """It uses a library that is there, and makes none."""
    hidden = home.put("hidden.ini", "version = 1\n[output]\nfrontend = \"none\"\n", home.folder)
    for line in ((), ("--frontend", "none"), ("--config", hidden)):
        leaves_all(home, "no screen {}".format(line[:1]), on, *line, *NO_SESSION)
    code, out, err = leaves_all(home, "--list-systems", on, "--list-systems")
    check("--list-systems without a library", code == 1 and out == "" and WHY_NONE in err, out + err)
    home.ask(on, [("Choose input source", None)], until="Starting interactive setup")
    home.save("saved_systems", [home.system(A, "County")])
    made = os.path.join(home.config, "library.made")
    for program in (on, no_first):
        os.remove(made)  # who works on a library leaves word of it
        home.run(program, *NO_SESSION)
        check("a run without a screen works on the library", os.path.exists(made))
        code, out, err = home.run(program, "--list-systems")
        check("--list-systems", (code, out) == (0, "system\t{}\tCounty\n".format(A)), out + err)


def without_lists(home, off, on):
    """Why there is no list is said to who asks for it. What was typed runs all the same."""
    home.put("dsd-neo/DSD-neo/saved_systems.json", "[]", home.data)
    code, out, err = leaves_all(home, "beside the window's lists", on, "--list-systems")
    check("beside the window's lists: --list-systems", code == 1 and out == "" and WHY_NONE in err, err)
    _, _, err = home.run(on, "-N", *NO_SESSION)
    check("beside the window's lists: no library", not home.has_library(), err)
    _, out, _ = home.ask(on, [], "--systems")
    check("beside the window's lists: --systems", WINDOW_FIRST in out and BEGINS not in out, out)
    home.anew()
    home.put("library.made", "")
    session = ("-i", home.audio, "-fs", "-o", "null")
    plain = home.run(off, *session)
    code, _, err = home.run(on, *session)
    check("the lists were removed: it runs, and says so once",
          (code, plain[0]) == (0, 0) and err.count("were removed") == 1 and "there is or was" not in err, err)
    check("the lists were removed: all else is the same", "Exiting." in err and "Exiting." in plain[2], err)
    check("the lists were removed: what else is said", "were removed" not in plain[2], plain[2])
    code, out, err = home.run(on, "--list-systems")
    check("the lists were removed: --list-systems", code == 1 and out == "" and "were removed" in err, err)
    check("the lists were removed: no library", not home.has_library())


def notices(home, on, has_display):
    """What the library has to tell stands above the first question, until somebody has answered it."""
    told = "1 saved system was made of your import."
    home.put_import()
    _, out, _ = home.ask(on, [("> ", None)])
    check("a notice above the prompt", told + "\n> " in out and "Your systems" in out, out)
    # Typed where nobody can see what the program says.
    home.ask("/bin/sh", [("", "1")], "-c", "exec \"$0\" \"$@\" 2>/dev/null", on, "--systems", *QUIET)
    _, out, _ = home.ask(on, [("> ", "nobody"), ("> ", "n"), ("Choose input source", None)], until="Starting interactive")
    check("once more, as nobody had answered", out.count(told) == 1 and out.index(told) < out.index("> "), out)
    _, out, _ = home.ask(on, [("> ", None)])
    check("and never again", told not in out and "Your systems" in out, out)
    # With nothing to choose from it stands above the setup's questions, until they were answered.
    left = "could not become a saved system"
    last = "[brackets].\n"

    def begin():
        home.anew()
        home.put("imports/old.csv", "1,D,One\n")
        home.put("imports/old.csv.rr", "kind = group\nsid = 7\n")

    # Nobody answers: the end of the input is taken for every default.
    begin()
    for line in ((), ("--interactive-setup",), ("--systems",)):
        _, out, _ = home.ask(on, [("Selection [1]: ", None)], *line, until="Interactive setup complete")
        check("nobody answered {}".format(line), left in out and "setup complete" in out, out)
    # Somebody does, in the setup that was asked for.
    _, out, _ = home.ask(on, [("Selection [1]: ", "4"), ("Path to WAV", None)], "--interactive-setup",
                         until="Interactive setup complete")
    check("above the setup that was asked for", left in out, out)
    _, out, _ = home.ask(on, [("Selection [1]: ", None)], "--interactive-setup", until="Choose input source")
    check("told there", left not in out, out)
    begin()
    whole = answers_to("4", [("Selection [1]: ", "4"), ("Path to WAV", home.audio), ("Sample rate", "")],
                       [("Name for your list [", "")], has_display)
    for answers, until in (([], "Choose input source"), (whole, None)):
        _, out, _ = home.ask(on, answers, until=until)
        above = out[out.index(last) + len(last):out.index("\nChoose input source")]
        check("a notice right above the setup", left in above and above.count("\n") == 1, out)
    _, out, _ = home.ask(on, [("> ", None)])
    check("which is told once", left not in out and "Your systems" in out, out)


def switched_off(home, off):
    """Nothing of the library, whatever is there."""
    for line in (("-N",), (), ("--frontend", "terminal")):
        leaves_all(home, "off {}".format(line[:1]), off, *line, *NO_SESSION)
    _, out, _ = leaves_all(home, "off, help", off, "-h")
    check("off: help does not name the options", "--systems" not in out and "--system " not in out, out)
    home.put("library.made", "")
    code, _, err = leaves_all(home, "off, an option", off, "--list-systems")
    check("off: the option is unknown", code == 1 and "Unrecognized option (argument 1)" in err, err)


def main():
    off, on, no_first = (os.path.abspath(path) for path in sys.argv[1:4])
    has_display = sys.argv[4] == "1"
    cases = {
        "ends": lambda home: ends_by_itself(home, on),
        "screen": lambda home: with_a_screen(home, on, no_first, has_display),
        "no_screen": lambda home: without_a_screen(home, on, no_first),
        "no_lists": lambda home: without_lists(home, off, on),
        "notices": lambda home: notices(home, on, has_display),
        "off": lambda home: switched_off(home, off),
    }
    with tempfile.TemporaryDirectory() as folder:
        os.chdir(folder)
        cases[sys.argv[5]](Home(folder))
        os.chdir("/")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
