// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #940: a capture belongs to one start. "Start and record I/Q" reserves
// a folder and asks for the saved system's ordinary start with the capture on
// its request; the capture ends with listening, at its limit, or when the
// decoder ends it. Every way an attempt can end without a capture lets its
// folder go; a folder a session got is let go once that session is idle or
// failed.
Item {
    id: root
    width: 100
    height: 100

    QtObject {
        id: fakeHost
        property int sessionState: 0
    }

    QtObject {
        id: fakeStore
        property int nextId: 0
        property var reserves: []
        property var released: []
        property var recorded: []
        property int refreshes: 0
        property real liveLimitBytes: 0
        signal reserveFinished(int id, var result)
        function reserve(maxMb) {
            nextId += 1;
            reserves = reserves.concat([{id: nextId, maxMb: maxMb}]);
            return nextId;
        }
        function release(id) {
            released = released.concat([id]);
        }
        function markRecorded(id) {
            recorded = recorded.concat([id]);
        }
        function refresh() {
            refreshes += 1;
        }
        function answer(id, folder) {
            reserveFinished(id, {ok: true, id: folder, path: "/c/" + folder + "/dsdneo_x.iq"});
        }
    }

    Component {
        id: recorderComponent
        Ui.IqRecorder {}
    }

    TestCase {
        name: "IqRecorder"

        property var recorder: null
        property var starts: []
        property var refusals: []
        // What the fake Main does with a start request: "start" (accepted), "wait" (USB), "refuse", "nothing".
        property string onStart: "start"

        function init() {
            fakeHost.sessionState = 0;
            fakeStore.nextId = 0;
            fakeStore.reserves = [];
            fakeStore.released = [];
            fakeStore.recorded = [];
            fakeStore.refreshes = 0;
            fakeStore.liveLimitBytes = 0;
            starts = [];
            refusals = [];
            onStart = "start";
            recorder = createTemporaryObject(recorderComponent, root, {
                store: fakeStore,
                host: fakeHost,
                maxMb: 512,
                sessionSerial: 11
            });
            var self = this;
            recorder.startRequested.connect(function (uid, capture) {
                self.starts = self.starts.concat([{uid: uid, capture: capture}]);
                if (self.onStart === "start") {
                    fakeHost.sessionState = 1;
                    recorder.sessionSerial += 1;
                    recorder.noteStart(capture, {ok: true, started: true});
                } else if (self.onStart === "wait") {
                    recorder.carried = true;
                } else if (self.onStart === "refuse") {
                    recorder.noteStart(capture, {ok: false, errorText: "The decryption profile is for another protocol."});
                }
            });
            recorder.refused.connect(function (uid, text) {
                self.refusals = self.refusals.concat([{uid: uid, text: text}]);
            });
        }

        // Through to recording: reserve, the start with the capture, then the snapshot names it on.
        function recordToRunning(folder) {
            verify(recorder.recordStart("sys-1"), "taken");
            compare(recorder.phase, "reserving");
            fakeStore.answer(fakeStore.nextId, folder);
            compare(recorder.phase, "starting", "started, the snapshot not yet naming it");
            fakeHost.sessionState = 2;
            var start = starts[starts.length - 1];
            recorder.snapshotPath = start.capture.path;
            recorder.snapshotActive = true;
            compare(recorder.phase, "recording");
            return start;
        }

        function test_record_at_start_and_stop_listening() {
            var start = recordToRunning("f-1");
            compare(fakeStore.reserves[0].maxMb, 512, "reserved at the limit");
            compare(start.uid, "sys-1", "the system asked for");
            compare(start.capture.maxMb, 512);
            compare(start.capture.id, "f-1");
            compare(fakeStore.recorded, ["f-1"], "the store's row is no longer pending");
            compare(fakeStore.released.length, 0, "the folder stays while its session may write");
            fakeHost.sessionState = 3;
            fakeHost.sessionState = 0;
            compare(fakeStore.released, ["f-1"], "listening stopped: the ended session's folder goes");
            compare(recorder.phase, "idle");
            verify(fakeStore.refreshes > 0, "the list is read again");
            compare(starts.length, 1, "nothing restarts");
        }

        // The limit shown is the snapshot's live one; without it, the attempt's, never the preference changed since.
        function test_limit_text() {
            recordToRunning("f-9");
            compare(recorder.limitText, "512 MiB");
            recorder.maxMb = 256;
            compare(recorder.limitText, "512 MiB", "the running capture keeps its limit");
            fakeStore.liveLimitBytes = 1024 * 1048576;
            compare(recorder.limitText, "1 GiB", "the decoder's own limit");
            recorder.snapshotActive = false;
            fakeStore.liveLimitBytes = 0;
            compare(recorder.phase, "ended");
            compare(recorder.limitText, "1 GiB", "kept once the decoder ended it");
            fakeHost.sessionState = 0;
            compare(recorder.limitText, "256 MiB", "the next capture gets the preference");
        }

        function test_refused_space_says_why() {
            verify(recorder.recordStart("sys-1"));
            fakeStore.reserveFinished(fakeStore.nextId, {ok: false, error: "space", neededBytes: 736870912, freeBytes: 500000000});
            compare(recorder.phase, "idle");
            compare(recorder.notice, "Not enough free storage: a capture of up to 512 MiB needs 737\u00a0MB free, and 500\u00a0MB is free.");
            compare(starts.length, 0, "nothing starts");
            compare(refusals.length, 1, "Main shows it as the start's refusal");
            compare(refusals[0].uid, "sys-1");
            compare(refusals[0].text, recorder.notice);
            verify(recorder.recordStart("sys-1"));
            fakeStore.reserveFinished(fakeStore.nextId, {ok: false, error: "unknownSpace"});
            compare(recorder.notice, "DSD-neo could not read how much storage is free, so it did not record.");
        }

        function test_overtaken_while_reserving_data() {
            return [
                {tag: "a session starts", change: function () { fakeHost.sessionState = 1; }},
                {tag: "another accepted start", change: function (r) { r.sessionSerial = 13; }}
            ];
        }
        // Another start that came first: a late reservation starts nothing and is let go.
        function test_overtaken_while_reserving(data) {
            verify(recorder.recordStart("sys-1"));
            data.change(recorder);
            compare(recorder.phase, "idle");
            verify(recorder.notice.length > 0);
            fakeStore.answer(fakeStore.nextId, "f-2");
            compare(fakeStore.released, ["f-2"], "the folder goes at once");
            compare(starts.length, 0, "nothing starts for it");
        }

        function test_late_answer_is_let_go() {
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(99, "f-stale");
            compare(fakeStore.released, ["f-stale"], "an answer to no attempt of now is released");
            compare(recorder.phase, "reserving");
            verify(!recorder.recordStart("sys-2"), "one attempt at a time");
        }

        function test_superseded_or_refused_start() {
            onStart = "nothing";
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(fakeStore.nextId, "f-5");
            recorder.noteStart(starts[0].capture, {ok: true, started: false, superseded: true});
            compare(fakeStore.released, ["f-5"]);
            compare(recorder.notice, "Listening was stopped, so the capture did not start.");
            onStart = "refuse";
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(fakeStore.nextId, "f-6");
            compare(fakeStore.released, ["f-5", "f-6"]);
            compare(recorder.notice, "The decryption profile is for another protocol.");
            compare(recorder.phase, "idle");
        }

        // A start that neither began, nor was refused, nor waits carried nothing: the folder goes.
        function test_start_that_never_came() {
            onStart = "nothing";
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(fakeStore.nextId, "f-30");
            compare(recorder.phase, "starting");
            tryCompare(recorder, "phase", "idle");
            compare(fakeStore.released, ["f-30"]);
        }

        // A start waiting for USB access carries the capture; one that drops it
        // (a cancel, another start, a refusal of access) ends the attempt once
        // the turn that dropped it is over, and the folder goes.
        function test_dropped_wait_ends_the_attempt() {
            onStart = "wait";
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(fakeStore.nextId, "f-20");
            wait(0);
            compare(recorder.phase, "starting", "waiting for USB access");
            fakeHost.sessionState = 4;
            fakeHost.sessionState = 0;
            compare(recorder.phase, "starting", "an idle host while it waits ends nothing");
            compare(fakeStore.released.length, 0);
            recorder.carried = false;
            compare(recorder.phase, "starting", "handed on within the turn: nothing ends yet");
            tryCompare(recorder, "phase", "idle");
            compare(fakeStore.released, ["f-20"]);
            compare(recorder.notice, "The start was cancelled, so the capture did not start.");
        }

        // The grant resumes the start with the capture.
        function test_granted_wait_records() {
            onStart = "wait";
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(fakeStore.nextId, "f-21");
            var capture = starts[0].capture;
            recorder.carried = false;
            fakeHost.sessionState = 1;
            recorder.noteStart(capture, {ok: true, started: true});
            wait(0);
            compare(recorder.phase, "starting");
            fakeHost.sessionState = 2;
            recorder.snapshotPath = capture.path;
            recorder.snapshotActive = true;
            compare(recorder.phase, "recording");
        }

        // A session that fails before or after its capture runs settles the attempt, like idle.
        function test_failed_session_settles_the_attempt() {
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(fakeStore.nextId, "f-7");
            fakeHost.sessionState = 4;
            compare(fakeStore.released, ["f-7"]);
            compare(recorder.phase, "idle");
            compare(recorder.notice, "Listening failed, so the capture did not run.");
        }

        // The decoder's notice comes after the snapshot that turned the capture
        // off: the reason is read once that publication settles, and only a
        // capture notice counts. The latest one is the reason.
        function test_decoder_ends_the_capture_early() {
            recordToRunning("f-8");
            recorder.decoderNotice = "Applied: gain 30 dB";
            recorder.snapshotActive = false;
            compare(recorder.phase, "ended");
            recorder.decoderNotice = "I/Q capture stopped: the device sample rate changed; what was recorded is kept";
            tryCompare(recorder, "endedReason", "I/Q capture stopped: the device sample rate changed; what was recorded is kept");
            recorder.decoderNotice = "I/Q capture stopped: a write failed; what was recorded is kept";
            compare(recorder.endedReason, "I/Q capture stopped: a write failed; what was recorded is kept", "the new reason");
            compare(fakeStore.released.length, 0, "the sealed file is final only when its stream stops");
            fakeHost.sessionState = 0;
            compare(fakeStore.released, ["f-8"]);
            compare(recorder.endedReason, "");
        }

        function test_unrelated_notice_is_no_reason() {
            recordToRunning("f-10");
            recorder.decoderNotice = "Applied: gain 30 dB";
            recorder.snapshotActive = false;
            wait(0);
            compare(recorder.endedReason, "", "an earlier unrelated notice is not why");
        }

        // A capture the decoder ended before any snapshot showed it on: its
        // session's snapshot names the path, off.
        function test_capture_ending_before_its_first_snapshot() {
            verify(recorder.recordStart("sys-1"));
            fakeStore.answer(fakeStore.nextId, "f-11");
            recorder.snapshotActive = false;
            recorder.snapshotPath = starts[0].capture.path;
            tryCompare(recorder, "phase", "ended", 1000, "never stuck starting");
            compare(fakeStore.released.length, 0, "the folder stays until the session ends");
        }

        // A capture the snapshot shows that this window did not start (the
        // Activity was recreated) is shown, keeps its early end and reason
        // through the snapshot's on-to-off, and ends with its session.
        function test_adopted_capture() {
            fakeHost.sessionState = 2;
            fakeStore.liveLimitBytes = 2048 * 1048576;
            recorder.snapshotPath = "/c/adopted/dsdneo_x.iq";
            recorder.snapshotActive = true;
            compare(recorder.phase, "recording");
            verify(recorder.adopted);
            compare(recorder.limitText, "2 GiB", "the snapshot's live limit");
            recorder.snapshotActive = false;
            fakeStore.liveLimitBytes = 0;
            compare(recorder.phase, "ended", "its early end is kept");
            recorder.decoderNotice = "I/Q capture stopped: the limit was reached";
            tryCompare(recorder, "endedReason", "I/Q capture stopped: the limit was reached");
            compare(recorder.limitText, "2 GiB", "the limit it ran under");
            compare(fakeStore.reserves.length, 0, "nothing reserved for it");
            fakeHost.sessionState = 0;
            compare(recorder.phase, "idle");
        }
    }
}
