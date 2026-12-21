// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #940: Record I/Q's one attempt at a time. Record reserves a folder and
// asks for the guarded replacement with the one-shot capture; Stop asks for it
// without one; every way an attempt can end without a capture lets its folder
// go, and a folder a session wrote into is let go only once that session ended.
Item {
    id: root
    width: 100
    height: 100

    QtObject {
        id: fakeHost
        property int sessionState: 2
        property int generation: 7
        property int epoch: 3
        function userStopGeneration() {
            return generation;
        }
        function foregroundEpoch() {
            return epoch;
        }
        function setState(state) {
            sessionState = state;
        }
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

        function init() {
            fakeHost.sessionState = 2;
            fakeHost.generation = 7;
            fakeHost.epoch = 3;
            fakeStore.nextId = 0;
            fakeStore.reserves = [];
            fakeStore.released = [];
            fakeStore.refreshes = 0;
            requests = [];
            recorder = createTemporaryObject(recorderComponent, root, {
                store: fakeStore,
                host: fakeHost,
                maxMb: 512,
                sessionUid: "sys-1"
            });
            var self = this;
            recorder.replaceRequested.connect(function (request) {
                self.requests = self.requests.concat([request]);
            });
        }

        // A tap through to recording: reserve, replace with the capture and the
        // expectations read at the tap, start, then the snapshot names it.
        function recordToRunning(folder) {
            verify(recorder.record(), "Record is taken");
            compare(recorder.phase, "reserving");
            fakeStore.answer(fakeStore.nextId, folder);
            compare(recorder.phase, "restarting");
            var request = requests[requests.length - 1];
            recorder.carried = true;
            recorder.carried = false;
            recorder.noteStart(request.replace, {ok: true, started: true});
            compare(recorder.phase, "starting", "started, the snapshot not yet naming it");
            recorder.snapshotPath = request.replace.capture.path;
            recorder.snapshotActive = true;
            compare(recorder.phase, "recording");
            return request;
        }

        function test_record_and_stop() {
            var request = recordToRunning("f-1");
            compare(fakeStore.reserves[0].maxMb, 512, "reserved at the limit");
            compare(request.uid, "sys-1");
            compare(request.replace.expectedStopGeneration, 7);
            compare(request.replace.expectedForegroundEpoch, 3);
            compare(request.replace.capture.maxMb, 512);
            compare(request.replace.capture.id, "f-1");
            verify(recorder.canStop && !recorder.canRecord);
            verify(recorder.stop(), "Stop is taken");
            compare(recorder.phase, "ending");
            var stop = requests[requests.length - 1];
            verify(stop.replace.capture === undefined, "Stop's replacement carries no capture");
            compare(stop.replace.expectedStopGeneration, 7);
            compare(fakeStore.released.length, 0, "the folder stays while its session may write");
            fakeHost.setState(0);
            compare(fakeStore.released, ["f-1"], "the ended session's folder goes");
            compare(recorder.phase, "idle");
            verify(fakeStore.refreshes > 0, "the list is read again");
            recorder.noteStart(stop.replace, {ok: true, started: true});
            compare(recorder.phase, "idle", "the restart without a capture ends nothing more");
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

        function test_session_changed_while_reserving() {
            verify(recorder.record());
            fakeHost.generation = 8; // the user stopped meanwhile
            fakeStore.answer(fakeStore.nextId, "f-2");
            compare(fakeStore.released, ["f-2"], "the folder goes at once");
            compare(recorder.phase, "idle");
            verify(recorder.notice.length > 0);
            compare(requests.length, 0);
        }

        function test_late_answer_is_let_go() {
            verify(recorder.record());
            fakeStore.answer(99, "f-stale");
            compare(fakeStore.released, ["f-stale"], "an answer to no attempt of now is released");
            compare(recorder.phase, "reserving");
        }

        function test_dropped_request_ends_the_attempt() {
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-3");
            recorder.carried = true;
            recorder.carried = false;
            // Handed on within the turn: nothing ends yet.
            compare(recorder.phase, "restarting");
            tryCompare(recorder, "phase", "idle");
            compare(fakeStore.released, ["f-3"]);
            compare(recorder.notice, "Record I/Q was cancelled before the capture started.");
        }

        function test_superseded_or_refused_start() {
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-4");
            recorder.noteStart(requests[0].replace, {ok: true, started: false, superseded: true});
            compare(fakeStore.released, ["f-4"]);
            compare(recorder.notice, "Listening was stopped, so the capture did not start.");
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-5");
            recorder.noteStart(requests[1].replace, {ok: false, errorText: "No room."});
            compare(fakeStore.released, ["f-4", "f-5"]);
            compare(recorder.notice, "No room.");
        }

        function test_decoder_ends_the_capture_early() {
            recordToRunning("f-6");
            recorder.decoderNotice = "I/Q capture stopped: the device rate changed.";
            recorder.snapshotActive = false;
            compare(recorder.phase, "ended");
            compare(recorder.endedReason, "I/Q capture stopped: the device rate changed.");
            compare(fakeStore.released.length, 0, "the sealed file is final only when its stream stops");
            verify(recorder.canRecord, "a new capture can start");
            fakeHost.setState(0);
            compare(fakeStore.released, ["f-6"]);
        }

        function test_record_again_after_an_early_end() {
            recordToRunning("f-7");
            recorder.snapshotActive = false;
            recorder.snapshotPath = "";
            verify(recorder.record());
            fakeStore.answer(fakeStore.nextId, "f-8");
            fakeHost.setState(0); // the sealed session stops for the replacement
            compare(fakeStore.released, ["f-7"], "the earlier folder goes, the new one stays");
            compare(recorder.phase, "restarting");
        }

        function test_refusals() {
            recorder.routeRefusal = "A scan can't be recorded.";
            verify(!recorder.canRecord && !recorder.record(), "a route it cannot rebuild refuses");
            recorder.routeRefusal = "";
            fakeHost.generation = -1;
            verify(!recorder.record(), "an unreadable stop generation refuses");
            verify(recorder.notice.length > 0);
            fakeHost.generation = 7;
            recorder.snapshotActive = true;
            recorder.snapshotPath = "/c/adopted/dsdneo_x.iq";
            verify(recorder.adoptedCapture && !recorder.canRecord && !recorder.canStop,
                   "a capture no attempt of this window made is shown, never stopped from here");
            compare(fakeStore.reserves.length, 0);
        }
    }
}
