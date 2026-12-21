// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// Record I/Q (issue #940): a capture belongs to one start.
//
// "Start and record I/Q" on a saved system (Main.startRecordingByUid())
// reserves a capture folder (recordStart()), then asks Main for that system's
// ordinary start with the capture on its request (startRequested()). Nothing
// restarts for a capture: it runs until listening stops, its limit, or the
// decoder ends it. Main says what came of the start (noteStart()); a start
// waiting for USB access carries the capture (carried), and one that drops
// it without a start (cancelled, replaced, refused) ends the attempt.
//
// What the panel says comes from the options snapshot (snapshotActive,
// snapshotPath, the path the session was started with) and the decoder's own
// notice, never from guesses: file growth is only the size. A folder handed
// to a session stays this window's attempt until the host is idle or failed
// again, since the decoder finalizes the file only at its stream's stop. A
// capture the snapshot shows that this window did not start (the Activity was
// recreated) is shown the same way (adopted).
QtObject {
    id: recorder

    // ---- Wiring (Main) ----
    property var store: null
    property var host: null
    // The limit the next capture gets (the preference).
    property int maxMb: 1024
    // Which accepted session runs (Main's sessionSerial): another start
    // accepted while a folder is reserved overtakes the attempt.
    property int sessionSerial: 0
    // Whether a start waiting for USB access carries this attempt's capture.
    property bool carried: false
    property bool snapshotActive: false
    property string snapshotPath: ""
    // The decoder's latest notice (metrics.uiMessage): why a capture ended.
    property string decoderNotice: ""
    // Main starts saved system @p uid, its request carrying @p capture ({id, path, maxMb}).
    signal startRequested(string uid, var capture)
    // An attempt ended before any start was asked for (no folder): Main shows @p text as the start's refusal.
    signal refused(string uid, string text)

    // ---- State ----
    // idle | reserving | starting | recording | ended
    property string phase: "idle"
    // {uid, maxMb, request, id, path, adopted}
    property var attempt: null
    // Why the last attempt did not start, or empty.
    property string notice: ""
    // Why the capture shown ended before listening stopped, or empty.
    property string endedReason: ""
    // Folders handed to a session that may still write into them, released
    // once the host is idle or failed.
    property var held: []
    property bool seenCarried: false
    // The live limit last seen for the capture shown, kept once the decoder ends it.
    property real shownLimitBytes: 0

    readonly property bool busy: phase === "reserving" || phase === "starting"
    readonly property bool recording: phase === "recording"
    readonly property bool adopted: attempt !== null && attempt.adopted === true
    readonly property real liveLimitBytes: store && store.liveLimitBytes > 0 ? store.liveLimitBytes : 0
    // The limit of the capture shown: the snapshot's live one, else the last
    // one seen, else the attempt's, else the next capture's.
    readonly property real limitBytes: phase === "recording" && liveLimitBytes > 0 ? liveLimitBytes
        : shownLimitBytes > 0 ? shownLimitBytes
        : attempt !== null && attempt.maxMb > 0 ? attempt.maxMb * 1048576 : maxMb * 1048576
    readonly property string limitText: Util.iqLimitBytesText(limitBytes)
    onLiveLimitBytesChanged: {
        if (phase === "recording" && liveLimitBytes > 0)
            shownLimitBytes = liveLimitBytes;
    }

    // Main: "Start and record I/Q" on saved system @p uid, its checks passed.
    function recordStart(uid) {
        if (busy || !store)
            return false;
        notice = "";
        endedReason = "";
        shownLimitBytes = 0;
        seenCarried = false;
        attempt = {
            uid: uid,
            serial: sessionSerial,
            maxMb: maxMb,
            request: -1,
            id: "",
            path: "",
            adopted: false
        };
        phase = "reserving";
        attempt.request = store.reserve(maxMb);
        return true;
    }

    function spaceText(result) {
        if (result.error === "space")
            return Util.fill(qsTr("Not enough free storage: a capture of up to %1 needs %2 free, and %3 is free."),
                             [Util.iqLimitText(attempt ? attempt.maxMb : maxMb), Util.keptWhole(Util.sizeText(result.neededBytes)),
                              Util.keptWhole(Util.sizeText(result.freeBytes))]);
        if (result.error === "unknownSpace")
            return qsTr("DSD-neo could not read how much storage is free, so it did not record.");
        return qsTr("DSD-neo could not make a folder for the capture. Check the device's storage, then try again.");
    }

    function reserved(id, result) {
        if (!attempt || attempt.request !== id || phase !== "reserving") {
            if (result.ok && store)
                store.release(result.id);
            return;
        }
        if (!result.ok) {
            var uid = attempt.uid;
            fail(spaceText(result));
            refused(uid, notice);
            return;
        }
        attempt = Object.assign({}, attempt, {id: result.id, path: result.path});
        phase = "starting";
        startRequested(attempt.uid, {id: attempt.id, path: attempt.path, maxMb: attempt.maxMb});
        // A start that neither began, nor was refused, nor waits for USB access carried nothing.
        Qt.callLater(recorder.checkCarried);
    }

    // The attempt ends without a capture: an unstarted folder goes, and why is said.
    function fail(why) {
        if (attempt && attempt.id.length > 0 && store && held.indexOf(attempt.id) < 0)
            store.release(attempt.id);
        attempt = null;
        phase = "idle";
        notice = why;
    }

    // Main: what the start the capture @p capture rode did (the start's result).
    function noteStart(capture, built) {
        if (!capture || !attempt || attempt.id !== capture.id || phase !== "starting")
            return;
        if (built && built.ok && built.started) {
            held = held.concat([attempt.id]);
            followSnapshot();
            // A session that ended inside its own start.
            if (host && (host.sessionState === 0 || host.sessionState === 4))
                hostSettled(host.sessionState === 4);
            return;
        }
        if (built && built.superseded === true)
            fail(qsTr("Listening was stopped, so the capture did not start."));
        else
            fail(built && built.errorText ? built.errorText : qsTr("The capture did not start."));
    }

    // The session that may have written a capture ended (idle, or failed):
    // what it wrote is final, and this window holds nothing of it any more.
    // An attempt whose start has not happened yet (a USB wait) is not this
    // session's, and stays.
    function hostSettled(failed) {
        var handed = attempt !== null && (attempt.adopted === true || held.indexOf(attempt.id) >= 0);
        if (held.length > 0 && store) {
            for (var id of held)
                store.release(id);
        }
        held = [];
        if (!handed)
            return;
        if (failed && phase === "starting")
            notice = qsTr("Listening failed, so the capture did not run.");
        else if (failed)
            notice = qsTr("Listening stopped with an error; the capture ends there.");
        attempt = null;
        phase = "idle";
        endedReason = "";
        shownLimitBytes = 0;
        if (store)
            store.refresh();
    }

    function isCaptureNotice(text) {
        return /I\/Q capture/i.test(String(text || ""));
    }
    // Read once the publication that ended the capture has settled: the
    // snapshot's flag and the decoder's notice arrive as two signals. The
    // latest such notice is the reason shown.
    function takeEndedReason() {
        if (phase === "ended" && isCaptureNotice(decoderNotice))
            endedReason = decoderNotice;
    }
    onDecoderNoticeChanged: recorder.takeEndedReason()

    onSnapshotActiveChanged: recorder.followSnapshot()
    onSnapshotPathChanged: recorder.followSnapshot()
    // Read from the inputs themselves, never a binding over them that may not
    // have been told of the change yet.
    function namesAttempt() {
        return attempt !== null && attempt.path.length > 0 && attempt.path === snapshotPath;
    }
    function followSnapshot() {
        var names = namesAttempt();
        if (phase === "starting" && held.indexOf(attempt.id) >= 0 && names && snapshotActive) {
            phase = "recording";
            markRecorded();
        } else if (phase === "starting" && held.indexOf(attempt.id) >= 0 && names) {
            // Its session's snapshot, off: the decoder ended it before any
            // snapshot showed it on, unless the flag is still on its way in
            // the same publication.
            Qt.callLater(recorder.settleStart);
        } else if (phase === "recording" && !(names && snapshotActive)) {
            // The decoder ended it inside the session (its limit, a rate
            // change, a stream restart): its notice says why, the file stays.
            phase = "ended";
        } else if (phase === "idle" && snapshotActive && snapshotPath.length > 0) {
            // A capture this window did not start (the Activity was recreated).
            notice = "";
            endedReason = "";
            shownLimitBytes = 0;
            attempt = {uid: "", serial: sessionSerial, maxMb: 0, request: -1, id: "", path: snapshotPath, adopted: true};
            phase = "recording";
        }
        if (phase === "recording" && liveLimitBytes > 0)
            shownLimitBytes = liveLimitBytes;
        if (phase === "ended")
            Qt.callLater(recorder.takeEndedReason);
    }

    // The store's row follows: no longer pending, whether the snapshot named the capture on or already off.
    function markRecorded() {
        if (attempt && attempt.id.length > 0 && store && typeof store.markRecorded === "function")
            store.markRecorded(attempt.id);
    }
    function settleStart() {
        if (phase === "starting" && namesAttempt()) {
            phase = snapshotActive ? "recording" : "ended";
            markRecorded();
            if (phase === "ended")
                Qt.callLater(recorder.takeEndedReason);
        }
    }

    // Another start accepted while a folder is reserved overtakes the attempt.
    onSessionSerialChanged: {
        if (phase === "reserving")
            fail(qsTr("Another start came first, so the capture did not start."));
    }

    // Checked once the turn that dropped it is over: Main hands a waiting
    // start on (a USB grant to its start) inside one turn.
    onCarriedChanged: {
        if (carried)
            seenCarried = true;
        else
            Qt.callLater(recorder.checkCarried);
    }
    function checkCarried() {
        if (!carried && phase === "starting" && attempt && held.indexOf(attempt.id) < 0)
            fail(seenCarried ? qsTr("The start was cancelled, so the capture did not start.")
                             : qsTr("The capture did not start."));
    }

    property Connections storeAnswers: Connections {
        target: recorder.store
        ignoreUnknownSignals: true
        function onReserveFinished(id, result) {
            recorder.reserved(id, result);
        }
    }
    property Connections hostState: Connections {
        target: recorder.host
        ignoreUnknownSignals: true
        function onSessionStateChanged() {
            var state = recorder.host.sessionState;
            if (state === 0 || state === 4)
                recorder.hostSettled(state === 4);
            if (state !== 0 && state !== 4 && recorder.phase === "reserving")
                recorder.fail(qsTr("Another session started before the capture could begin."));
        }
    }
}
