// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: the Radio sheet's Record I/Q row. It says what the capture does,
// or why it cannot record, turns Record and Stop into the recorder's calls,
// and links to the captures; a sheet with no recorder has no row.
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
        property real liveLimitBytes: 0
        property bool liveStalled: false
    }

    QtObject {
        id: fakeRecorder
        property var store: fakeStore
        property string phase: "idle"
        property bool recording: false
        property bool busy: false
        property bool adoptedCapture: false
        property bool canRecord: true
        property bool canStop: false
        property string routeRefusal: ""
        property string notice: ""
        property string endedReason: ""
        property string limitText: "1 GiB"
        property int sessionSerial: 3
        property int records: 0
        property int stops: 0
        function record() {
            records += 1;
            return true;
        }
        function stop() {
            stops += 1;
            return true;
        }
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
            fakeRecorder.busy = false;
            fakeRecorder.adoptedCapture = false;
            fakeRecorder.canRecord = true;
            fakeRecorder.canStop = false;
            fakeRecorder.routeRefusal = "";
            fakeRecorder.notice = "";
            fakeRecorder.endedReason = "";
            fakeRecorder.records = 0;
            fakeRecorder.stops = 0;
            fakeStore.liveBytes = -1;
            fakeStore.liveElapsedMs = 0;
            fakeStore.liveLimitBytes = 0;
            fakeStore.liveStalled = false;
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

        function row() {
            var found = findChild(sheet, "radioIqRecord");
            verify(found !== null, "the Record I/Q row is there");
            return found;
        }

        function test_no_recorder_no_row() {
            sheet.iqRecorder = null;
            verify(!findChild(sheet, "radioIqSection").visible, "a sheet nothing records from has no row");
        }

        function test_idle_says_what_it_does_and_records() {
            var r = row();
            verify(r.visible && r.enabled && !r.checked);
            compare(r.subtitle, "Saves this receiver's raw signal, up to 1 GiB, to replay later. Turning it on or off restarts the system with its current settings.");
            compare(r.Accessible.role, Accessible.Switch);
            compare(r.Accessible.name, "Record I/Q");
            r.activate();
            compare(fakeRecorder.records, 1, "on asks the recorder to record");
            compare(fakeRecorder.stops, 0);
        }

        function test_refusal_disables_with_its_reason() {
            fakeRecorder.canRecord = false;
            fakeRecorder.routeRefusal = "A scan can't be recorded: the restart that starts a capture would lose its place.";
            var r = row();
            verify(!r.enabled, "disabled");
            compare(r.subtitle, fakeRecorder.routeRefusal);
            r.activate();
            compare(fakeRecorder.records, 0, "a disabled row asks nothing");
        }

        function test_recording_shows_time_size_and_limit_then_stops() {
            fakeRecorder.phase = "recording";
            fakeRecorder.recording = true;
            fakeRecorder.canRecord = false;
            fakeRecorder.canStop = true;
            fakeStore.liveBytes = 45600000;
            fakeStore.liveElapsedMs = 83000;
            fakeStore.liveLimitBytes = 1073741824;
            var r = row();
            verify(r.checked && r.enabled);
            compare(r.subtitle, "Recording · 1:23 · 46 MB of 1 GiB");
            r.activate();
            compare(fakeRecorder.stops, 1, "off asks the recorder to stop");
            fakeStore.liveBytes = 1073741824;
            compare(r.subtitle, "Limit reached (1 GiB). Listening goes on; turn this off to finish the file.");
        }

        // A recording the sheet cannot stop (a talkgroup hold taken since) says
        // why beside its progress, and never tells the user to turn off a
        // disabled switch.
        function test_recording_that_cannot_stop_says_why() {
            fakeRecorder.phase = "recording";
            fakeRecorder.recording = true;
            fakeRecorder.canRecord = false;
            fakeRecorder.canStop = false;
            fakeRecorder.routeRefusal = "Release the held or hand-tuned channel first: the restart that starts a capture would lose it.";
            fakeStore.liveBytes = 2000000;
            fakeStore.liveElapsedMs = 5000;
            fakeStore.liveLimitBytes = 1073741824;
            var r = row();
            verify(r.checked && !r.enabled);
            compare(r.subtitle, "Recording · 0:05 · 2 MB of 1 GiB Release the held or hand-tuned channel first: the restart that starts a capture would lose it.");
            compare(r.Accessible.description.indexOf("Release the held"), r.subtitle.indexOf("Release the held"), "read out too");
            fakeStore.liveBytes = 1073741824;
            compare(r.subtitle, "Limit reached (1 GiB). Listening goes on. Release the held or hand-tuned channel first: the restart that starts a capture would lose it.");
        }

        function test_busy_and_ended_states() {
            fakeRecorder.phase = "restarting";
            fakeRecorder.busy = true;
            fakeRecorder.canRecord = false;
            var r = row();
            verify(r.checked && !r.enabled, "starting reads on, and waits");
            compare(r.subtitle, "Starting the capture. The session restarts.");
            fakeRecorder.phase = "ending";
            verify(!r.checked);
            compare(r.subtitle, "Stopping the capture. The session restarts.");
            fakeRecorder.phase = "ended";
            fakeRecorder.busy = false;
            fakeRecorder.canRecord = true;
            fakeRecorder.endedReason = "I/Q capture stopped: the device rate changed.";
            compare(r.note, "The capture stopped early: I/Q capture stopped: the device rate changed.");
            fakeRecorder.endedReason = "";
            compare(r.note, "The decoder stopped the capture early. The file is kept.");
            fakeRecorder.phase = "idle";
            fakeRecorder.notice = "Not enough free storage.";
            compare(r.note, "Not enough free storage.");
        }

        // A capture this window did not start shows its progress, and Stop restarts without it.
        function test_adopted_capture_shows_progress_and_stops() {
            fakeRecorder.adoptedCapture = true;
            fakeRecorder.canRecord = false;
            fakeRecorder.canStop = true;
            fakeStore.liveBytes = 2000000;
            fakeStore.liveElapsedMs = 5000;
            fakeStore.liveLimitBytes = 536870912;
            var r = row();
            verify(r.checked && r.enabled);
            compare(r.subtitle, "Recording · 0:05 · 2 MB of 537 MB");
            r.activate();
            compare(fakeRecorder.stops, 1);
        }

        // A file that stopped growing is said to save nothing, aloud too.
        function test_stalled_capture_says_no_samples_are_saved() {
            fakeRecorder.phase = "recording";
            fakeRecorder.recording = true;
            fakeRecorder.canRecord = false;
            fakeRecorder.canStop = true;
            fakeStore.liveBytes = 2000000;
            fakeStore.liveLimitBytes = 1073741824;
            fakeStore.liveStalled = true;
            var r = row();
            compare(r.subtitle, "No samples are being saved: the file has stopped growing. Turn this off, then check the device's storage.");
            verify(r.Accessible.description.indexOf("No samples are being saved") === 0);
        }

        // A Stop press the capture's own end overtakes (the row turns into
        // Record before the release) is dropped, never turned into Record.
        function test_overtaken_press_is_dropped() {
            fakeRecorder.phase = "recording";
            fakeRecorder.recording = true;
            fakeRecorder.canRecord = false;
            fakeRecorder.canStop = true;
            var r = row();
            var flick = findChild(sheet, "radioSheetPanel");
            if (flick && flick.contentY !== undefined)
                flick.contentY = Math.max(0, r.mapToItem(flick.contentItem, 0, 0).y - 10);
            wait(0);
            mousePress(r, r.width / 2, r.height / 2);
            fakeRecorder.phase = "ended";
            fakeRecorder.recording = false;
            fakeRecorder.canRecord = true;
            fakeRecorder.canStop = false;
            mouseRelease(r, r.width / 2, r.height / 2);
            compare(fakeRecorder.records, 0, "no Record from a Stop press");
            compare(fakeRecorder.stops, 0);
            // Past the double-click interval, so the next press is a tap of its own.
            wait(Qt.styleHints.mouseDoubleClickInterval + 50);
            mouseClick(r, r.width / 2, r.height / 2);
            compare(fakeRecorder.records, 1, "a press on Record records");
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
