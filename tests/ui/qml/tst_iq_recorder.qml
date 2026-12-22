// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui
import "../../../src/ui/qt/qml/Util.js" as Util

// Issue #940: a capture belongs to one start. "Start and record I/Q" reserves
// a folder at once and hands the capture to the saved system's ordinary start
// in the same turn; the capture ends with listening, at its limit, or when the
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
        property bool liveLimitReached: false
        property var limitPaths: []
        signal capturesChanged()
        function limitReachedFor(path) {
            return limitPaths.indexOf(path) >= 0;
        }
        property string refuse: ""
        function reserve(maxMb) {
            reserves = reserves.concat([maxMb]);
            if (refuse.length > 0)
                return {ok: false, error: refuse};
            nextId += 1;
            var folder = "f-" + nextId;
            return {ok: true, id: folder, path: "/c/" + folder + "/dsdneo_x.iq", maxMb: maxMb};
        }
        function release(id) {
            released = released.concat([id]);
        }
        property var endNotes: []
        function noteEndReason(path, reason) {
            endNotes = endNotes.concat([{path: path, reason: reason}]);
        }
        function markRecorded(id) {
            recorded = recorded.concat([id]);
        }
        function refresh() {
            refreshes += 1;
        }
    }

    Component {
        id: recorderComponent
        Ui.IqRecorder {}
    }

    TestCase {
        name: "IqRecorder"

        property var recorder: null

        function init() {
            fakeHost.sessionState = 0;
            fakeStore.nextId = 0;
            fakeStore.reserves = [];
            fakeStore.released = [];
            fakeStore.recorded = [];
            fakeStore.refreshes = 0;
            fakeStore.liveLimitBytes = 0;
            fakeStore.liveLimitReached = false;
            fakeStore.limitPaths = [];
            fakeStore.refuse = "";
            fakeStore.endNotes = [];
            recorder = createTemporaryObject(recorderComponent, root, {
                store: fakeStore,
                host: fakeHost,
                maxMb: 512,
                sessionSerial: 11
            });
        }

        // As Main does in one turn: reserve, the start accepted, the start call over.
        function startAccepted(uid) {
            var capture = recorder.recordStart(uid || "sys-1");
            verify(capture !== null, "reserved at once");
            compare(recorder.phase, "starting");
            fakeHost.sessionState = 1;
            recorder.sessionSerial += 1;
            recorder.noteStart(capture, {ok: true, started: true});
            recorder.startReturned();
            return capture;
        }
        function recordToRunning() {
            var capture = startAccepted();
            fakeHost.sessionState = 2;
            recorder.snapshotPath = capture.path;
            recorder.snapshotActive = true;
            compare(recorder.phase, "recording");
            return capture;
        }

        function test_record_at_start_and_stop_listening() {
            var capture = recordToRunning();
            compare(fakeStore.reserves, [512], "reserved at the limit");
            compare(capture.maxMb, 512);
            compare(capture.id, "f-1");
            compare(fakeStore.recorded, ["f-1"], "the store's row is no longer pending");
            compare(fakeStore.released.length, 0, "the folder stays while its session may write");
            fakeHost.sessionState = 3;
            fakeHost.sessionState = 0;
            compare(fakeStore.released, ["f-1"], "listening stopped: the ended session's folder goes");
            compare(recorder.phase, "idle");
            verify(fakeStore.refreshes > 0, "the list is read again");
        }

        // The limit shown is the snapshot's live one; without it, the attempt's, never the preference changed since.
        function test_limit_text() {
            recordToRunning();
            compare(recorder.limitText, "512 MiB");
            recorder.maxMb = 256;
            compare(recorder.limitText, "512 MiB", "the running capture keeps its limit");
            fakeStore.liveLimitBytes = 1024 * 1048576;
            compare(recorder.limitText, "1 GiB", "the decoder's own limit");
            recorder.snapshotActive = false;
            fakeStore.liveLimitBytes = 0;
            tryCompare(recorder, "phase", "ended");
            compare(recorder.limitText, "1 GiB", "kept once the decoder ended it");
            fakeHost.sessionState = 0;
            compare(recorder.limitText, "256 MiB", "the next capture gets the preference");
        }

        function test_refused_reservation_says_why() {
            fakeStore.refuse = "counter";
            compare(recorder.recordStart("sys-1"), null, "nothing to start with");
            compare(recorder.phase, "idle");
            compare(recorder.notice, "DSD-neo could not read its capture counter, so it did not record. Check the device's storage, then try again.");
            fakeStore.refuse = "exhausted";
            compare(recorder.recordStart("sys-1"), null);
            compare(recorder.notice, "DSD-neo has no capture numbers left to give, so it did not record.");
            fakeStore.refuse = "notReady";
            compare(recorder.recordStart("sys-1"), null);
            compare(recorder.notice, "DSD-neo is still counting the captures it has. Try again in a moment.", "not a storage failure");
            fakeStore.refuse = "storage";
            compare(recorder.recordStart("sys-1"), null);
            compare(recorder.notice, "DSD-neo could not make a folder for the capture. Check the device's storage, then try again.");
            compare(fakeStore.released.length, 0, "no folder was made");
        }

        function test_one_attempt_at_a_time() {
            verify(recorder.recordStart("sys-1") !== null);
            compare(recorder.recordStart("sys-2"), null, "busy");
            compare(fakeStore.reserves.length, 1);
        }

        function test_superseded_or_refused_start() {
            var capture = recorder.recordStart("sys-1");
            recorder.noteStart(capture, {ok: true, started: false, superseded: true});
            compare(fakeStore.released, ["f-1"]);
            compare(recorder.notice, "Listening was stopped, so the capture did not start.");
            capture = recorder.recordStart("sys-1");
            recorder.noteStart(capture, {ok: false, errorText: "The decryption profile is for another protocol."});
            recorder.startReturned();
            compare(fakeStore.released, ["f-1", "f-2"]);
            compare(recorder.notice, "The decryption profile is for another protocol.");
            compare(recorder.phase, "idle");
        }

        // A start call that returned without a word of its start carried nothing: the folder goes at once.
        function test_start_that_never_came() {
            verify(recorder.recordStart("sys-1") !== null);
            recorder.startReturned();
            compare(recorder.phase, "idle");
            compare(fakeStore.released, ["f-1"]);
            compare(recorder.notice, "The capture did not start.");
        }

        // A session that fails before or after its capture runs settles the attempt, like idle.
        function test_failed_session_settles_the_attempt() {
            startAccepted();
            fakeHost.sessionState = 4;
            compare(fakeStore.released, ["f-1"]);
            compare(recorder.phase, "idle");
            compare(recorder.notice, "Listening failed, so the capture did not run.");
        }

        // A failed attempt's notice goes with the next accepted session, whatever it is.
        function test_next_session_clears_the_notice() {
            fakeStore.refuse = "storage";
            recorder.recordStart("sys-1");
            verify(recorder.notice.length > 0);
            recorder.sessionSerial = 20;
            compare(recorder.notice, "", "another accepted session clears it");
        }

        // The decoder's notice comes after the snapshot that turned the capture
        // off: the reason is read once that publication settles, and only a
        // capture notice counts. The latest one is the reason.
        function test_decoder_ends_the_capture_early() {
            recordToRunning();
            recorder.decoderNotice = "Applied: gain 30 dB";
            recorder.snapshotActive = false;
            tryCompare(recorder, "phase", "ended");
            compare(fakeStore.endNotes[0].path, "/c/f-1/dsdneo_x.iq", "the early end is kept with no reason yet");
            compare(fakeStore.endNotes[0].reason, "");
            recorder.decoderNotice = "I/Q capture stopped: the device sample rate changed; what was recorded is kept";
            tryCompare(recorder, "endedReason", "I/Q capture stopped: the device sample rate changed; what was recorded is kept");
            recorder.decoderNotice = "I/Q capture stopped: a write failed; what was recorded is kept";
            compare(recorder.endedReason, "I/Q capture stopped: a write failed; what was recorded is kept", "the new reason");
            compare(fakeStore.endNotes[fakeStore.endNotes.length - 1].path, "/c/f-1/dsdneo_x.iq", "kept against the capture");
            compare(fakeStore.endNotes[fakeStore.endNotes.length - 1].reason,
                    "I/Q capture stopped: a write failed; what was recorded is kept");
            compare(fakeStore.released.length, 0, "the sealed file is final only when its stream stops");
            fakeHost.sessionState = 0;
            compare(fakeStore.released, ["f-1"]);
            compare(recorder.endedReason, "");
        }

        // An ordinary stop clears the snapshot while the host stops: no early end is marked, and the
        // session's settling ends the attempt.
        function test_ordinary_stop_is_no_early_end() {
            recordToRunning();
            fakeHost.sessionState = 3;
            recorder.snapshotActive = false;
            recorder.snapshotPath = "";
            wait(0);
            fakeHost.sessionState = 0;
            wait(0);
            compare(recorder.phase, "idle");
            compare(fakeStore.endNotes.length, 0, "nothing marked: a plain finish");
        }

        // A capture seen at its limit keeps that as why it holds no more, over a later restart's end.
        function test_limit_seen_wins() {
            recordToRunning();
            fakeStore.liveLimitReached = true;
            verify(recorder.limitHit);
            recorder.snapshotActive = false;
            recorder.decoderNotice = "I/Q capture stopped: the stream restarted";
            tryCompare(recorder, "phase", "ended");
            verify(recorder.limitHit, "kept through the end");
            fakeHost.sessionState = 0;
            verify(!recorder.limitHit, "the next capture starts clear");
        }

        // Not watched as it filled: the store's one measure as it ended says it held its limit.
        function test_limit_measured_at_the_end() {
            var capture = recordToRunning();
            recorder.snapshotActive = false;
            tryCompare(recorder, "phase", "ended");
            verify(!recorder.limitHit);
            fakeStore.limitPaths = [capture.path];
            fakeStore.capturesChanged();
            verify(recorder.limitHit, "learned from the store's measure");
        }

        function test_unrelated_notice_is_no_reason() {
            recordToRunning();
            recorder.decoderNotice = "Applied: gain 30 dB";
            recorder.snapshotActive = false;
            wait(0);
            compare(recorder.endedReason, "", "an earlier unrelated notice is not why");
        }

        // A capture the decoder ended before any snapshot showed it on: its
        // session's snapshot names the path, off.
        function test_capture_ending_before_its_first_snapshot() {
            var capture = startAccepted();
            fakeHost.sessionState = 2;
            recorder.snapshotActive = false;
            recorder.snapshotPath = capture.path;
            tryCompare(recorder, "phase", "ended", 1000, "never stuck starting");
            compare(fakeStore.released.length, 0, "the folder stays until the session ends");
        }

        // A capture the snapshot shows on a session this window did not start
        // (the Activity was recreated) is shown, keeps its early end and reason
        // through the snapshot's on-to-off, and ends with its session.
        function test_adopted_capture() {
            fakeHost.sessionState = 2;
            fakeStore.liveLimitBytes = 2048 * 1048576;
            recorder.adoptable = true;
            recorder.snapshotPath = "/c/adopted/dsdneo_x.iq";
            recorder.snapshotActive = true;
            tryCompare(recorder, "phase", "recording");
            verify(recorder.adopted);
            compare(recorder.limitText, "2 GiB", "the snapshot's live limit");
            recorder.snapshotActive = false;
            fakeStore.liveLimitBytes = 0;
            tryCompare(recorder, "phase", "ended", 1000, "its early end is kept");
            recorder.decoderNotice = "I/Q capture stopped: the limit was reached";
            tryCompare(recorder, "endedReason", "I/Q capture stopped: the limit was reached");
            compare(recorder.limitText, "2 GiB", "the limit it ran under");
            compare(fakeStore.reserves.length, 0, "nothing reserved for it");
            fakeHost.sessionState = 0;
            compare(recorder.phase, "idle");
        }

        // One the decoder ended before the window came back: the snapshot keeps the path, off. Adopted as ended.
        function test_adopted_capture_already_ended() {
            fakeHost.sessionState = 2;
            fakeStore.liveLimitBytes = 1024 * 1048576;
            recorder.decoderNotice = "I/Q capture stopped: the device sample rate changed; what was recorded is kept";
            recorder.adoptable = true;
            recorder.snapshotPath = "/c/adopted/dsdneo_x.iq";
            tryCompare(recorder, "phase", "ended");
            tryCompare(recorder, "endedReason", "I/Q capture stopped: the device sample rate changed; what was recorded is kept");
            compare(fakeStore.endNotes[0].reason, "", "an adopted early end is marked before any notice");
            compare(recorder.limitText, "1 GiB");
        }

        // A session this window started (with no capture) adopts nothing, whatever an earlier snapshot left.
        function test_own_session_adopts_nothing() {
            fakeHost.sessionState = 2;
            recorder.adoptable = false;
            recorder.snapshotPath = "/c/earlier/dsdneo_x.iq";
            recorder.snapshotActive = true;
            wait(0);
            compare(recorder.phase, "idle");
        }
    }

    // A capture's size reads in the binary units its limit is set in, so "of 1 GiB"
    // never follows a decimal size.
    TestCase {
        name: "IqSizeText"

        function test_iq_size_text_data() {
            return [
                { tag: "zero", bytes: 0, text: "0 KiB" },
                { tag: "one byte", bytes: 1, text: "1 KiB" },
                { tag: "kibibytes", bytes: 820 * 1024, text: "820 KiB" },
                { tag: "one decimal below ten", bytes: 4.2 * 1048576, text: "4.2 MiB" },
                { tag: "whole below ten", bytes: 4 * 1048576, text: "4 MiB" },
                { tag: "mebibytes", bytes: 312 * 1048576, text: "312 MiB" },
                { tag: "just under a gibibyte", bytes: 1073741823, text: "1024 MiB" },
                { tag: "the 1 GiB limit", bytes: 1073741824, text: "1 GiB" },
                { tag: "gibibytes", bytes: 1.4 * 1073741824, text: "1.4 GiB" },
                { tag: "not a number", bytes: "x", text: "0 KiB" }
            ]
        }

        function test_iq_size_text(data) {
            compare(Util.iqSizeText(data.bytes), data.text)
        }

        function test_limit_bytes_use_the_same_units() {
            compare(Util.iqLimitBytesText(1073741824), "1 GiB")
            compare(Util.iqLimitBytesText(1500000000), "1.4 GiB")
        }
    }
}
