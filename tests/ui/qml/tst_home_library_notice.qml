// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// The card at the top of Listen with what is said once about the lists that the
// programs share, and the sheet with what was left out. Over a list of the
// test's own: what the real one says is UI_QT_LIBRARY_NOTICES.
Item {
    id: root
    width: 360
    height: 800

    Ui.HomeScreen {
        id: home
        anchors.fill: parent
        localDeviceRelevant: false
    }
    QtObject {
        id: said
        property var notices: []
        property bool leadsToLeftOut: false
        property var lost: []
        property var leftOut: []
        property var question: []
        property string paused: ""
        property string refusal: ""
        property string next: ""
        property int asked: 1
        property var agreedTo: []
        property int seenTimes: 0
        function seen() { seenTimes++; }
        function dismiss() { notices = []; }
        function forgetRefusal() { refusal = ""; }
        function goOn(shown) {
            agreedTo.push(shown);
            refusal = next;
            if (refusal.length > 0)
                return false;
            question = [];
            paused = "";
            lost = [];
            return true;
        }
    }
    // A sheet over Home, as any of Main's would be.
    Ui.ModalSheet {
        id: cover
        anchors.fill: parent
    }

    TestCase {
        name: "HomeLibraryNotice"
        when: windowShown

        readonly property var card: findChild(home, "libraryNoticeCard")
        readonly property var sheet: findChild(home, "leftOutSheet")
        property int usual: 0

        function initTestCase() {
            usual = sheet.settlesAfter;
        }

        function init() {
            said.seenTimes = 0;
            said.refusal = "";
            said.next = "";
            said.agreedTo = [];
            sheet.settlesAfter = 1;
            said.leadsToLeftOut = true;
            said.lost = ["Scan lists: could not be read"];
            said.leftOut = ["Metro: config.ini names the receiver by its number"];
            said.question = ["Old recordings will be cleaned up again."];
            said.paused = "Nothing is cleaned up until you have seen what was lost.";
            said.notices = [];
            card.source = said;
            sheet.source = said;
            root.height = 800;
            findChild(home, "dongleScrollBody").contentY = 0;
        }
        function cleanup() {
            sheet.visible = false;
            cover.visible = false;
            said.notices = [];
        }
        function texts(parent, name) {
            var out = [];
            (function look(item) {
                for (var child of item.children) {
                    if (child.objectName === name && child.visible)
                        out.push(child.text);
                    look(child);
                }
            })(parent);
            return out;
        }
        function press(parent, name) {
            var button = findChild(parent, name);
            verify(button && button.visible, name);
            waitForRendering(button);
            mouseClick(button);
        }

        function test_nothing_to_say() {
            verify(!card.visible);
            compare(card.height, 0);
        }

        function test_it_is_said_once() {
            var before = card.announcements;
            said.notices = ["2 saved systems came from the terminal.", "Both programs use the same lists and settings now."];
            verify(card.visible);
            compare(texts(card, "libraryNoticeText"), said.notices);
            compare(card.Accessible.role, Accessible.AlertMessage);
            tryCompare(card, "announcements", before + 1);
            compare(said.seenTimes, 0);
            tryCompare(said, "seenTimes", 1, 6000);
            verify(card.visible, "it stays until it is put away");
            press(card, "libraryNoticeDismiss");
            verify(!card.visible);
        }

        function test_under_a_sheet_nobody_sees_it() {
            cover.visible = true;
            var before = card.announcements;
            said.notices = ["1 import could not become a saved system."];
            wait(3300);
            compare(said.seenTimes, 0);
            compare(card.announcements, before);
            cover.visible = false;
            tryCompare(card, "announcements", before + 1);
            tryCompare(said, "seenTimes", 1, 6000);
        }

        function test_nothing_leads_to_the_sheet() {
            said.leadsToLeftOut = false;
            said.notices = ["Both programs use the same lists and settings now."];
            verify(!findChild(card, "libraryNoticeLeftOut").visible);
        }

        function test_going_on() {
            said.notices = ["Some of your scan lists could not be read. The file is kept."];
            press(card, "libraryNoticeLeftOut");
            verify(sheet.visible);
            compare(texts(sheet, "leftOutLost"), said.lost);
            compare(texts(sheet, "leftOutRow"), said.leftOut);
            compare(texts(sheet, "leftOutPaused"), [said.paused]);
            compare(texts(sheet, "leftOutQuestion"), said.question);
            verify(!findChild(sheet, "leftOutNothing").visible);
            verify(findChild(sheet, "leftOutDone").activeFocus, "the focus is on what changes nothing");
            said.next = "Something else was lost by now.";
            goOn();
            compare(texts(sheet, "leftOutRefusal"), [said.next]);
            verify(findChild(sheet, "leftOutDone").activeFocus);
            asked_right_above();
            said.next = "";
            goOn();
            compare(texts(sheet, "leftOutLost"), []);
            compare(texts(sheet, "leftOutRow"), said.leftOut);
            verify(!findChild(sheet, "leftOutGoOn").visible);
            verify(findChild(sheet, "leftOutDone").activeFocus);
            press(sheet, "leftOutDone");
            verify(!sheet.visible);
        }

        function goOn() {
            tryCompare(sheet, "settled", true);
            press(sheet, "leftOutGoOn");
        }

        // The lists were read again while the sheet is open, and something else was lost by now: a press that began on
        // the question before counts for nothing, and the new one is shown from its top before it can be agreed to.
        function test_another_question_while_it_is_open() {
            said.leftOut = Array.from({length: 40}, function (_, at) { return "/files/" + at + ".csv"; });
            sheet.show();
            tryCompare(sheet, "settled", true);
            var button = findChild(sheet, "leftOutGoOn");
            var scroll = findChild(sheet, "modalSheetScroll");
            button.forceActiveFocus();
            tryVerify(function () { return scroll.contentY > 0; });
            tryCompare(sheet, "settled", true);
            waitForRendering(button);
            mousePress(button);
            sheet.settlesAfter = 600000;
            var before = said.asked;
            said.lost = ["Settings: could not be read"];
            said.refusal = "Your lists have changed meanwhile.";
            said.asked++;
            mouseRelease(button);
            compare(said.agreedTo, []);
            verify(!sheet.settled);
            verify(findChild(sheet, "leftOutDone").activeFocus);
            tryCompare(scroll, "contentY", 0);
            compare(texts(sheet, "leftOutRefusal"), [said.refusal]);
            tryCompare(sheet, "announced", said.refusal);
            button.forceActiveFocus();
            tryVerify(function () { return scroll.contentY > 0; });
            waitForRendering(button);
            mouseClick(button);
            keyClick(Qt.Key_Space);
            compare(said.agreedTo, [], "it has not stood for long enough");
            sheet.settlesAfter = 1;
            said.asked++;
            button.forceActiveFocus();
            tryVerify(function () { return scroll.contentY > 0; });
            goOn();
            compare(said.agreedTo, [before + 2]);
        }
        // Half a second, and never less than a double click may take here.
        function test_how_long_it_stands() {
            compare(usual, Math.max(500, Application.styleHints.mouseDoubleClickInterval + 100));
        }

        // What going on means is right above its button, with nothing between them.
        function asked_right_above() {
            var goOn = findChild(sheet, "leftOutGoOn");
            var lines = goOn.parent.children;
            var last = null;
            for (var line of lines) {
                if (line.visible && line.height > 0 && line.y < goOn.y && (!last || line.y > last.y))
                    last = line;
            }
            compare(last.objectName, "leftOutQuestion");
            verify(goOn.y - last.y - last.height <= 12);
        }
        function test_the_question_is_at_its_button_data() {
            return [{tag: "360", width: 360}, {tag: "1100", width: 1100}];
        }
        function test_the_question_is_at_its_button(data) {
            root.width = data.width;
            said.refusal = "";
            sheet.show();
            waitForRendering(sheet);
            asked_right_above();
            root.width = 360;
        }

        // However much was left out, what was lost is all there, above it: that is what the button accepts.
        function test_very_many() {
            said.leftOut = Array.from({length: 60}, function (_, at) { return "/files/" + at + ".csv"; });
            said.lost = ["Saved systems", "Scan lists", "Decryption profiles", "Settings"];
            sheet.show();
            waitForRendering(sheet);
            compare(texts(sheet, "leftOutLost"), said.lost);
            compare(texts(sheet, "leftOutRow").length, 50);
            compare(findChild(sheet, "leftOutMore").text, "And 10 more.");
            var top = findChild(sheet, "leftOutLost");
            verify(top.mapToItem(sheet, 0, 0).y < findChild(sheet, "leftOutRow").mapToItem(sheet, 0, 0).y);
            // The keys bring all of it into view while the focus is on a button.
            var scroll = findChild(sheet, "modalSheetScroll");
            verify(findChild(sheet, "leftOutDone").activeFocus);
            compare(scroll.contentY, 0);
            keyClick(Qt.Key_PageDown);
            verify(scroll.contentY > 0 && scroll.contentY < scroll.height);
            keyClick(Qt.Key_End);
            compare(Math.round(scroll.contentY), Math.round(scroll.contentHeight - scroll.height));
            keyClick(Qt.Key_Home);
            compare(scroll.contentY, 0);
            said.leftOut = [];
            said.lost = [];
            said.question = [];
            verify(findChild(sheet, "leftOutNothing").visible);
        }

        // A sentence that comes once the others were seen has its own three seconds.
        function test_a_sentence_comes_later() {
            said.notices = ["Both programs use the same lists and settings now."];
            tryCompare(said, "seenTimes", 1, 6000);
            wait(500);
            compare(said.seenTimes, 1);
            said.notices = said.notices.concat(["Some of your scan lists could not be read. The file is kept."]);
            wait(1500);
            compare(said.seenTimes, 1);
            tryCompare(said, "seenTimes", 2, 6000);
        }

        // On a window that is too low for all of it, it counts once its end is in view.
        function test_what_is_not_in_view_is_not_seen() {
            said.notices = Array.from({length: 12}, function (_, at) { return "Sentence " + at + " of what there is to say about the lists that both programs have."; });
            root.height = 420;
            waitForRendering(card);
            var body = findChild(home, "dongleScrollBody");
            verify(card.height > body.height, "it is higher than what is shown of it");
            wait(3300);
            compare(said.seenTimes, 0);
            body.contentY = card.mapToItem(body.contentItem, 0, card.height).y - body.height;
            tryCompare(said, "seenTimes", 1, 6000);
        }

        // The words fit, however narrow it is.
        function test_it_fits_data() {
            return [{tag: "320", width: 320}, {tag: "360", width: 360}, {tag: "1100", width: 1100}];
        }
        function test_it_fits(data) {
            root.width = data.width;
            said.notices = ["These are the lists in /home/somebody/.config/dsd-neo. Those in /home/somebody/a/very/long/folder/that/has/no/end/dsd-neo were left as they are."];
            waitForRendering(card);
            var text = findChild(card, "libraryNoticeText");
            verify(text.contentWidth <= text.width + 1);
            verify(card.width <= data.width);
            root.width = 360;
        }
    }
}
