// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #940: Record I/Q's one attempt at a time. Record reserves a folder and
// asks for the restart of the running saved system with a one-shot capture;
// Stop asks for it without one. Every way an attempt can end without a capture
// lets its folder go; a folder a session got is let go once that session is
// idle or failed; an attempt is bound to the session it was made for.
Item {
    id: root
    width: 100
    height: 100

    QtObject {
        id: fakeHost
        property int sessionState: 2
    }

    QtObject {
        id: fakeStore
        property int nextId: 0
        property var reserves: []
        property var released: []
        property int refreshes: 0
        signal reserveFinished(int id, var result)
        function reserve(maxMb) {
            nextId += 1;
            reserves = reserves.concat([{id: nextId, maxMb: maxMb}]);
            return nextId;
        }
        function release(id) {
            released = released.concat([id]);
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
        property var requests: []
        property string preflightAnswer: ""

        function init() {
            fakeHost.sessionState = 2;
            preflightAnswer = "";
            fakeStore.nextId = 0;
            fakeStore.reserves = [];
            fakeStore.released = [];
            fakeStore.refreshes = 0;
            requests = [];
            recorder = createTemporaryObject(recorderComponent, root, {
                store: fakeStore,
                host: fakeHost,
                maxMb: 512,
                sessionUid: "sys-1",
                sessionSerial: 11
            });
            var self = this;
            recorder.preflight = function () {
                return self.preflightAnswer;
            };
            recorder.replaceRequested.connect(function (request) {
                self.requests = self.requests.concat([request]);
            });
        }

        // A tap through to recording: reserve, replay with the capture and the
        // expectations read at the tap, start, then the snapshot names it on.
        function recordToRunning(folder) {
            verify(recorder.record(), "Record is taken");
            compare(recorder.phase, "reserving");
            fakeStore.answer(fakeStore.nextId, folder);
            compare(recorder.phase, "restarting");
            var request = requests[requests.length - 1];
            recorder.carried = true;
            recorder.sessionSerial = 12;
            recorder.noteStart(request.capture, {ok: true, started: true});
            recorder.carried = false;
            compare(recorder.phase, "starting", "started, the snapshot not yet naming it");
            recorder.snapshotPath = request.capture.path;
            recorder.snapshotActive = true;
            compare(recorder.phase, "recording");
            return request;
        }

        function test_record_and_stop() {
            var request = recordToRunning("f-1");
            compare(fakeStore.reserves[0].maxMb, 512, "reserved at the limit");
            compare(request.serial, 11, "for the session it was made for");
            compare(request.uid, "sys-1");
            compare(request.capture.maxMb, 512);
            compare(request.capture.id, "f-1");
            verify(recorder.canStop && !recorder.canRecord);
            verify(recorder.stop(), "Stop is taken");
            compare(recorder.phase, "ending");
            var stop = requests[requests.length - 1];
            verify(stop.capture === null, "Stop's replay carries no capture");
            compare(stop.serial, 12, "Stop restarts the session that records");
            compare(fakeStore.released.length, 0, "the folder stays while its session may write");
            fakeHost.sessionState = 0;
            compare(fakeStore.released, ["f-1"], "the ended session's folder goes");
            compare(recorder.phase, "idle");
            verify(fakeStore.refreshes > 0, "the list is read again");
            recorder.noteStart(stop.capture, {ok: true, started: true});
            compare(recorder.phase, "idle", "the restart without a capture ends nothing more");
        }

        // The limit shown is the one the capture was started with, not the preference changed since.
        function test_limit_is_the_attempts() {
            recordToRunning("f-9");
            compare(recorder.limitText, "512 MiB");
            recorder.maxMb = 256;
            compare(recorder.limitText, "512 MiB", "the running capture keeps its limit");
            fakeHost.sessionState = 0;
            compare(recorder.limitText, "256 MiB", "the next capture gets the preference");
        }

        function test_refused_space_says_why() {
            verify(recorder.record());
            fakeStore.reserveFinished(fakeStore.nextId, {ok: false, error: "space", neededBytes: 736870912, freeBytes: 500000000});
            compare(recorder.phase, "idle");
            compare(recorder.notice, "Not enough free storage: a capture of up to 512 MiB needs 737\u00a0MB free, and 500\u00a0MB is free.");
            compare(requests.length, 0, "nothing restarts");
            verify(recorder.record());
            fakeStore.reserveFinished(fakeStore.nextId, {ok: false, error: "unknownSpace"});
            compare(recorder.notice, "DSD-neo could not read how much storage is free, so it did not record.");
        }

        function test_session_changed_while_reserving_data() {
            return [
                {tag: "left running", change: function () { fakeHost.sessionState = 4; fakeHost.sessionState = 1; fakeHost.sessionState = 2; }},
                {tag: "another session", change: function (r) { r.sessionSerial = 13; }},
                {tag: "another system", change: function (r) { r.sessionUid = "sys-2"; }}
            ];
        }
        // An attempt is bound to its session: once that session failed and
        // another runs, a late reservation stops nothing and is let go.
        function test_session_changed_while_reserving(data) {
            verify(recorder.record());
            data.change(recorder);
            fakeStore.answer(fakeStore.nextId, "f-2");
            compare(fakeStore.released, ["f-2"], "the folder goes at once");
            compare(recorder.phase, "idle");
            verify(recorder.notice.length > 0);
            compare(requests.length, 0, "no session is stopped for it");
        }

        function test_late_answer_is_let_go() {
            verify(recorder.record());
            fakeStore.answer(99, "f-stale");
            compare(fakeStore.released, ["f-stale"], "an answer to no attempt of now is released");
            compare(recorder.phase, "reserving");
        }

        // Main gave the replay up (the stop not taken, a failure, another start).
        function test_abandoned_record_lets_its_folder_go() {
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-3");
            recorder.abandon(requests[0], "The session didn't stop, so nothing changed. Try again.");
            compare(fakeStore.released, ["f-3"]);
            compare(recorder.phase, "idle");
            compare(recorder.notice, "The session didn't stop, so nothing changed. Try again.");
            verify(recorder.canRecord, "retryable");
        }

        // A Stop whose session did not stop: the row is the running capture's again.
        function test_abandoned_stop_restores_recording() {
            recordToRunning("f-4");
            verify(recorder.stop());
            recorder.abandon(requests[requests.length - 1], "The session didn't stop, so nothing changed. Try again.");
            compare(recorder.phase, "recording");
            verify(recorder.canStop, "Stop is offered again");
            compare(fakeStore.released.length, 0, "the capture's folder stays");
        }

        function test_superseded_or_refused_start() {
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-5");
            recorder.noteStart(requests[0].capture, {ok: true, started: false, superseded: true});
            compare(fakeStore.released, ["f-5"]);
            compare(recorder.notice, "Listening was stopped, so the capture did not start.");
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-6");
            recorder.noteStart(requests[1].capture, {ok: false, errorText: "No room."});
            compare(fakeStore.released, ["f-5", "f-6"]);
            compare(recorder.notice, "No room.");
        }

        // A session that fails before or after its capture runs settles the attempt, like idle.
        function test_failed_session_settles_the_attempt() {
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-7");
            recorder.noteStart(requests[0].capture, {ok: true, started: true});
            fakeHost.sessionState = 1;
            fakeHost.sessionState = 4;
            compare(fakeStore.released, ["f-7"]);
            compare(recorder.phase, "idle");
            compare(recorder.notice, "Listening failed, so the capture did not run.");
            fakeHost.sessionState = 2;
            verify(recorder.canRecord, "a later session can record");
        }

        // The decoder's notice comes after the snapshot that turned the capture
        // off: the reason is read once that publication settles, and only a
        // capture notice counts.
        function test_decoder_ends_the_capture_early() {
            recordToRunning("f-8");
            recorder.decoderNotice = "Applied: gain 30 dB";
            recorder.snapshotActive = false;
            compare(recorder.phase, "ended");
            recorder.decoderNotice = "I/Q capture stopped: the device sample rate changed; what was recorded is kept";
            tryCompare(recorder, "endedReason", "I/Q capture stopped: the device sample rate changed; what was recorded is kept");
            compare(fakeStore.released.length, 0, "the sealed file is final only when its stream stops");
            verify(recorder.canRecord, "a new capture can start");
            fakeHost.sessionState = 0;
            compare(fakeStore.released, ["f-8"]);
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
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-11");
            recorder.noteStart(requests[0].capture, {ok: true, started: true});
            recorder.snapshotActive = false;
            recorder.snapshotPath = requests[0].capture.path;
            tryCompare(recorder, "phase", "ended", 1000, "never stuck starting");
            compare(fakeStore.released.length, 0, "the folder stays until the session ends");
        }

        function test_record_again_after_an_early_end() {
            recordToRunning("f-12");
            recorder.snapshotActive = false;
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-13");
            fakeHost.sessionState = 0; // the sealed session stops for the replacement
            compare(fakeStore.released, ["f-12"], "the earlier folder goes, the new one stays");
            compare(recorder.phase, "restarting");
        }

        function test_refusals() {
            recorder.routeRefusal = "A scan can't be recorded.";
            verify(!recorder.canRecord && !recorder.record(), "a route it cannot replay refuses");
            recorder.routeRefusal = "";
            preflightAnswer = "The decryption profile is for another protocol.";
            verify(!recorder.record(), "the restart's own check refuses before anything is reserved");
            compare(recorder.notice, "The decryption profile is for another protocol.");
            preflightAnswer = "";
            recorder.snapshotActive = true;
            recorder.snapshotPath = "/c/adopted/dsdneo_x.iq";
            verify(recorder.adoptedCapture && !recorder.canRecord,
                   "a capture no attempt of this window made is shown, never recorded over");
            verify(recorder.canStop, "and Stop restarts without it");
            verify(recorder.stop());
            verify(requests[requests.length - 1].capture === null);
            compare(fakeStore.reserves.length, 0);
        }

        // A restart Main dropped on its way (a cancel, another start, a
        // receiver change) ends the attempt once the turn that dropped it is over.
        function test_dropped_restart_ends_the_attempt() {
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-20");
            recorder.carried = true;
            recorder.carried = false;
            compare(recorder.phase, "restarting", "handed on within the turn: nothing ends yet");
            tryCompare(recorder, "phase", "idle");
            compare(fakeStore.released, ["f-20"]);
            compare(recorder.notice, "Record I/Q was cancelled before the capture started.");
        }

        // A notice an earlier session left goes with the next accepted session.
        function test_unrelated_start_clears_a_stale_notice() {
            verify(recorder.record());
            fakeStore.reserveFinished(fakeStore.nextId, {ok: false, error: "unknownSpace"});
            verify(recorder.notice.length > 0);
            recorder.sessionSerial = 20;
            compare(recorder.notice, "", "another accepted session clears it");
        }
    }
}
