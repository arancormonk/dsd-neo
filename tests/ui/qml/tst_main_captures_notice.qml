// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: a capture save or share that ends while Captures is closed, in
// the real Main. Its result shows on Settings' Manage I/Q captures row, and
// once Captures opens again it shows there and is read out after the screen's
// navigation layer is active, a modal over it included.
Item {
    width: 420
    height: 900

    Loader {
        id: loader
        source: uiDir + "/Main.qml"
    }

    TestCase {
        name: "MainCapturesNotice"
        when: windowShown

        readonly property var app: loader.item
        property bool originalOnboarding: false

        function screen() {
            var found = findChild(app, "capturesScreen");
            verify(found !== null, "Main has its Captures screen");
            return found;
        }
        function manageRow() {
            var settings = findChild(app, "idleSettingsScreen");
            verify(settings !== null);
            return findChild(settings, "manageCapturesRow");
        }

        function init() {
            verify(app !== null);
            originalOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            app.capturesOpen = false;
            screen().unseen = [];
            screen().saveSelection = 0;
            screen().shareSelection = 0;
        }
        function cleanup() {
            app.capturesOpen = false;
            screen().unseen = [];
            screen().notice = "";
            prefs.onboardingDone = originalOnboarding;
        }

        function test_save_ended_away_is_read_out_on_return() {
            var captures = screen();
            // A save this screen began, ending while it is closed.
            captures.saveSelection = 7;
            captures.saveFinished(7, 6);
            var text = "The capture changed while it was saved, so nothing was kept. Save it again.";
            compare(captures.unseenNotice, text, "kept while Captures is closed");
            compare(manageRow().subtitle, text, "and said on Settings' Manage I/Q captures row");
            var said = captures.announcements;
            app.openCaptures();
            tryCompare(findChild(captures, "capturesNotice"), "text", text, 2000, "shown when Captures opens");
            tryVerify(function () { return captures.announcements > said; }, 2000, "read out once its layer is active");
            compare(captures.announced, text);
            compare(captures.unseenNotice, "", "no longer waiting");
            verify(manageRow().subtitle !== text, "and Settings says the usage again");
        }

        function test_share_failed_away_is_kept() {
            var captures = screen();
            captures.shareSelection = 9;
            captures.shareFinished(9, false);
            var text = "The capture couldn't be shared. Try again, or save it as a ZIP.";
            compare(captures.unseenNotice, text, "a late share failure is kept too");
            compare(manageRow().subtitle, text);
            var said = captures.announcements;
            app.openCaptures();
            tryVerify(function () { return captures.announcements > said; }, 2000, "read out once Captures is open");
            compare(captures.announced, text);
        }

        // A share's failure and a save's end both kept while Captures was
        // closed: Settings shows the latest, and Captures says both.
        function test_results_kept_away_are_all_said() {
            var captures = screen();
            captures.shareSelection = 9;
            captures.shareFinished(9, false);
            captures.saveSelection = 7;
            captures.saveFinished(7, 0);
            compare(manageRow().subtitle, "Capture saved.", "Settings shows the latest");
            app.openCaptures();
            tryVerify(function () { return findChild(captures, "capturesNotice").text.length > 0; }, 2000);
            var text = findChild(captures, "capturesNotice").text;
            verify(text.indexOf("The capture couldn't be shared. Try again, or save it as a ZIP.") === 0, text);
            verify(text.indexOf("Capture saved.") > 0, "and the save after it: " + text);
            verify(captures.noticeProblem, "said as a problem, one being one");
        }

        // A notice that could not be read out under a modal is read out once
        // the modal closes.
        function test_announcement_waits_for_a_modal() {
            var captures = screen();
            app.openCaptures();
            tryVerify(function () { return captures.noticeReachable; }, 2000);
            var menu = findChild(captures, "capturesRowMenu");
            menu.open();
            tryVerify(function () { return !captures.noticeReachable; }, 2000, "the menu covers the notice");
            var said = captures.announcements;
            captures.say("The capture couldn't be saved. Try another location.", true);
            compare(captures.announcements, said, "not read out under the menu");
            verify(captures.announcePending);
            menu.cancel();
            tryVerify(function () { return captures.announcements > said; }, 2000, "read out once the menu closed");
            verify(!captures.announcePending);
        }
    }
}
