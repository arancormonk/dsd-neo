// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: the Radio sheet's Record I/Q status. A capture belongs to a
// start, so the sheet never turns one on or off: idle says how a capture is
// started, a capture under way shows its progress and that stopping listening
// finishes it, an early end says why; a sheet with no recorder has no row.
Item {
    width: 420
    height: 1400

    Loader {
        id: loader
        anchors.fill: parent
        source: uiDir + "/RadioSheet.qml"
    }

    QtObject {
        id: fakeStore
        property real liveBytes: -1
        property real liveElapsedMs: 0
        property bool liveStalled: false
        property bool liveLimitReached: false
    }

    QtObject {
        id: fakeRecorder
        property var store: fakeStore
        property string phase: "idle"
        property bool recording: false
        property string notice: ""
        property string endedReason: ""
        property real limitBytes: 1073741824
        property string limitText: "1 GiB"
        property bool limitHit: false
    }

    TestCase {
        name: "RadioIqRecord"
        when: windowShown

        readonly property var sheet: loader.item

        function init() {
            verify(sheet !== null, "RadioSheet must load");
            testContext.setHostRunning(true);
            fakeRecorder.phase = "idle";
            fakeRecorder.recording = false;
            fakeRecorder.notice = "";
            fakeRecorder.endedReason = "";
            fakeRecorder.limitBytes = 1073741824;
            fakeRecorder.limitText = "1 GiB";
            fakeRecorder.limitHit = false;
            fakeStore.liveBytes = -1;
            fakeStore.liveElapsedMs = 0;
            fakeStore.liveStalled = false;
            fakeStore.liveLimitReached = false;
            sheet.iqRecorder = fakeRecorder;
            sheet.open();
        }

        function cleanup() {
            if (sheet) {
                sheet.visible = false;
                sheet.iqRecorder = null;
            }
            testContext.setHostRunning(false);
        }

        function status() {
            var found = findChild(sheet, "radioIqStatus");
            verify(found !== null && found.visible, "the Record I/Q status is there");
            return found;
        }
        function note() {
            return findChild(sheet, "radioIqNote");
        }

        function test_no_recorder_no_row() {
            sheet.iqRecorder = null;
            verify(!findChild(sheet, "radioIqSection").visible, "a sheet nothing records from has no row");
        }

        // Nothing here turns a capture on: idle names the action and where it is.
        function test_idle_says_how_to_start_a_capture() {
            compare(status().text, "To record a saved system's raw signal, stop listening, then choose Start and record I/Q in its More menu on Listen.");
            verify(!note().visible);
            verify(findChild(sheet, "radioIqRecord") === null, "no Record switch");
            compare(status().Accessible.role, Accessible.StaticText);
        }

        function test_recording_shows_time_size_limit_and_how_it_ends() {
            fakeRecorder.phase = "recording";
            fakeRecorder.recording = true;
            fakeStore.liveBytes = 45600000;
            fakeStore.liveElapsedMs = 83000;
            compare(status().text, "Recording · 1:23 · 43 MiB of 1 GiB");
            fakeStore.liveBytes = -1;
            compare(status().text, "Recording · 1:23 · limit 1 GiB", "an unreadable size is none, never 0 KiB");
            fakeStore.liveBytes = 45600000;
            verify(note().visible);
            compare(note().text, "Stop listening to finish the capture.");
            fakeStore.liveBytes = 1073741824;
            fakeStore.liveElapsedMs = 600000;
            fakeStore.liveLimitReached = true;
            compare(status().text, "Limit reached · 1 GiB", "no length guessed from a clock");
            compare(note().text, "The capture reached its 1 GiB limit and saves no more. Listening goes on; stop listening to finish the file.");
            // A limit once reached stays reached when the size can no longer be read.
            fakeRecorder.limitHit = true;
            fakeStore.liveLimitReached = false;
            fakeStore.liveBytes = -1;
            compare(status().text, "Limit reached · 1 GiB", "never back to Recording with a running time");
        }

        // The limit is the recorder's (the snapshot's live one), whatever capture it is.
        function test_limit_is_the_recorders() {
            fakeRecorder.phase = "recording";
            fakeRecorder.recording = true;
            fakeRecorder.limitBytes = 2147483648;
            fakeRecorder.limitText = "2 GiB";
            fakeStore.liveBytes = 2000000;
            fakeStore.liveElapsedMs = 5000;
            compare(status().text, "Recording · 0:05 · 1.9 MiB of 2 GiB");
            fakeStore.liveElapsedMs = -1;
            compare(status().text, "Recording · 1.9 MiB of 2 GiB", "an adopted capture's unknown start: no time");
            fakeStore.liveBytes = 1073741824;
            verify(note().text.indexOf("limit") < 0, "below the live limit (the store's own test)");
        }

        function test_starting_and_ended_states() {
            fakeRecorder.phase = "starting";
            compare(status().text, "Starting the capture.");
            fakeRecorder.phase = "ended";
            fakeRecorder.endedReason = "I/Q capture stopped: the device rate changed.";
            compare(status().text, "The capture stopped early: I/Q capture stopped: the device rate changed.");
            fakeRecorder.endedReason = "";
            compare(status().text, "Ended early. The file is kept, and finished when listening stops.", "no reason invented");
            verify(!note().visible);
            // Seen at its limit, a later end (a stream restart) is not why it holds no more.
            fakeRecorder.phase = "ended";
            fakeRecorder.limitHit = true;
            fakeRecorder.endedReason = "I/Q capture stopped: the stream restarted";
            compare(status().text, "Limit reached (1 GiB). The file is kept, and finished when listening stops.");
            fakeRecorder.limitHit = false;
            fakeRecorder.phase = "idle";
            fakeRecorder.notice = "Not enough free storage.";
            compare(note().text, "Not enough free storage.");
        }

        // A file that stopped growing is said to save nothing.
        function test_stalled_capture_says_no_samples_are_saved() {
            fakeRecorder.phase = "recording";
            fakeRecorder.recording = true;
            fakeStore.liveBytes = 2000000;
            fakeStore.liveStalled = true;
            compare(note().text, "No samples are being saved: the file has stopped growing. Stop listening, then check the device's storage.");
        }

        function test_view_captures_link() {
            var asked = 0;
            var count = function () {
                asked += 1;
            };
            sheet.capturesRequested.connect(count);
            var link = findChild(sheet, "radioIqCaptures");
            verify(link !== null && link.visible);
            link.clicked();
            compare(asked, 1);
            sheet.capturesRequested.disconnect(count);
        }
    }
}
