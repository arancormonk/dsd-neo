// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// Record I/Q (issue #940): a capture belongs to one start.
//
// "Start and record I/Q" on a saved system (Main.startRecordingByUid()) runs
// in one turn: recordStart() reserves the capture folder at once, Main makes
// that system's ordinary start with the capture on its request, says what came
// of it (noteStart()), and startReturned() once its start call is over. No
// answer is waited for that a newer start could overtake, and a recording
// start never waits on USB access. Nothing restarts for a capture: it runs
// until listening stops, its limit, or the decoder ends it.
//
// What the panel says comes from the options snapshot (snapshotActive,
// snapshotPath, the path the session was started with) and the decoder's own
// notice, never from guesses: file growth is only the size. A folder handed
// to a session stays this window's attempt until the host is idle or failed
// again, since the decoder finalizes the file only at its stream's stop. A
// capture the snapshot names on a session this window did not start (the
// Activity was recreated) is adopted, running or already ended.
QtObject {
    id: recorder

    // ---- Wiring (Main) ----
    property var store: null
    property var host: null
    // The limit the next capture gets (the preference).
    property int maxMb: 1024
    // Which accepted session runs (Main's sessionSerial): another one clears
    // the notice an earlier attempt left.
    property int sessionSerial: 0
    // Whether the running session is one this window did not start (Main's
    // sessionAdopted): only then is a capture the snapshot names adopted.
    property bool adoptable: false
    property bool snapshotActive: false
    property string snapshotPath: ""
    // The decoder's latest notice (metrics.uiMessage): why a capture ended.
    property string decoderNotice: ""

    // ---- State ----
    // idle | starting | recording | ended
    property string phase: "idle"
    // {uid, maxMb, id, path, adopted}
    property var attempt: null
    // Why the last attempt did not start, or empty.
    property string notice: ""
    // Why the capture shown ended before listening stopped, or empty.
    property string endedReason: ""
    // Folders handed to a session that may still write into them, released
    // once the host is idle or failed.
    property var held: []
    // The live limit last seen for the capture shown, kept once the decoder ends it.
    property real shownLimitBytes: 0

    readonly property bool busy: phase === "starting"
    readonly property bool recording: phase === "recording"
    readonly property bool adopted: attempt !== null && attempt.adopted === true
    readonly property real liveLimitBytes: store && store.liveLimitBytes > 0 ? store.liveLimitBytes : 0
    // The limit of the capture shown: the snapshot's live one, else the last
    // one seen, else the attempt's, else the next capture's.
    readonly property real limitBytes: phase === "recording" && liveLimitBytes > 0 ? liveLimitBytes
        : shownLimitBytes > 0 ? shownLimitBytes
        : attempt !== null && attempt.maxMb > 0 ? attempt.maxMb * 1048576 : maxMb * 1048576
    readonly property string limitText: Util.iqLimitBytesText(limitBytes)
    onLiveLimitBytesChanged: recorder.keepLimit()
    // The capture was seen at its limit: that, not a later restart's reason, is why it holds no more.
    property bool limitHit: false
    readonly property bool liveAtLimit: !!store && store.liveLimitReached === true
    onLiveAtLimitChanged: {
        if (liveAtLimit && phase === "recording")
            limitHit = true;
    }
    function keepLimit() {
        if ((phase === "recording" || phase === "ended") && liveLimitBytes > 0)
            shownLimitBytes = liveLimitBytes;
    }

    // Main: "Start and record I/Q" on saved system @p uid, its checks
    // passed. The folder is reserved now; the capture the start carries
    // ({id, path, maxMb}), or null with the notice saying why.
    function recordStart(uid) {
        if (busy || !store)
            return null;
        notice = "";
        endedReason = "";
        shownLimitBytes = 0;
        limitHit = false;
        var result = store.reserve(maxMb);
        if (!result.ok) {
            attempt = null;
            phase = "idle";
            notice = reserveText(result);
            return null;
        }
        attempt = {uid: uid, maxMb: maxMb, id: result.id, path: result.path, adopted: false};
        phase = "starting";
        return {id: attempt.id, path: attempt.path, maxMb: attempt.maxMb};
    }
    // Main's start call returned: a start that neither began nor was refused (noteStart()) carried nothing.
    function startReturned() {
        if (phase === "starting" && attempt && held.indexOf(attempt.id) < 0)
            fail(qsTr("The capture did not start."));
    }

    function reserveText(result) {
        if (result.error === "counter")
            return qsTr("DSD-neo could not read its capture counter, so it did not record. Check the device's storage, then try again.");
        if (result.error === "notReady")
            return qsTr("DSD-neo is still counting the captures it has. Try again in a moment.");
        if (result.error === "exhausted")
            return qsTr("DSD-neo has no capture numbers left to give, so it did not record.");
        return qsTr("DSD-neo could not make a folder for the capture. Check the device's storage, then try again.");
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
        limitHit = false;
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
        if (phase === "ended" && isCaptureNotice(decoderNotice)) {
            endedReason = decoderNotice;
            // Kept against the capture for this run: its sidecar records only a rate change's end.
            if (attempt && store && typeof store.noteEndReason === "function")
                store.noteEndReason(attempt.path, endedReason);
        }
    }
    onDecoderNoticeChanged: recorder.takeEndedReason()

    onSnapshotActiveChanged: recorder.followSnapshot()
    onSnapshotPathChanged: recorder.followSnapshot()
    onAdoptableChanged: recorder.followSnapshot()
    // Read from the inputs themselves, never a binding over them that may not
    // have been told of the change yet.
    function namesAttempt() {
        return attempt !== null && attempt.path.length > 0 && attempt.path === snapshotPath;
    }
    function followSnapshot() {
        var names = namesAttempt();
        var handed = attempt !== null && held.indexOf(attempt.id) >= 0;
        if (phase === "starting" && handed && names && snapshotActive) {
            phase = "recording";
            markRecorded();
        } else if (phase === "starting" && handed && names) {
            // Its session's snapshot, off: the decoder ended it before any
            // snapshot showed it on, unless the flag is still on its way in
            // the same publication.
            Qt.callLater(recorder.settleStart);
        } else if (phase === "recording" && !(names && snapshotActive)) {
            // Read once the publication settles: the decoder ending it inside
            // a running session, or the session's own teardown clearing the
            // snapshot (that goes through hostSettled()).
            Qt.callLater(recorder.settleEnded);
        } else if (phase === "idle" && adoptable && snapshotPath.length > 0) {
            // A capture this window did not start, read once the publication
            // settles: the path and the flag arrive as two signals.
            Qt.callLater(recorder.adoptSnapshot);
        }
        keepLimit();
        if (phase === "ended")
            recorder.noteEnded();
    }
    // An early end only while the session runs and its settled snapshot still
    // names the capture with recording off (a rate change, a stream
    // restart): its notice says why, the file stays.
    function settleEnded() {
        if (phase === "recording" && host && host.sessionState === 2 && namesAttempt() && !snapshotActive) {
            phase = "ended";
            keepLimit();
            recorder.noteEnded();
        }
    }
    // The store keeps that the capture ended early, with no reason until one arrives (its notice can expire).
    function noteEnded() {
        if (attempt && store && typeof store.noteEndReason === "function")
            store.noteEndReason(attempt.path, "");
        Qt.callLater(recorder.takeEndedReason);
    }
    // Running, or already ended by the decoder (the snapshot keeps the path when it ends one).
    function adoptSnapshot() {
        if (phase !== "idle" || !adoptable || snapshotPath.length === 0 || !host || host.sessionState !== 2)
            return;
        notice = "";
        endedReason = "";
        shownLimitBytes = 0;
        attempt = {uid: "", maxMb: 0, id: "", path: snapshotPath, adopted: true};
        phase = snapshotActive ? "recording" : "ended";
        keepLimit();
        if (phase === "ended")
            recorder.noteEnded();
    }

    // The store's row follows: no longer pending, whether the snapshot named the capture on or already off.
    function markRecorded() {
        if (attempt && attempt.id.length > 0 && store && typeof store.markRecorded === "function")
            store.markRecorded(attempt.id);
    }
    function settleStart() {
        if (phase === "starting" && namesAttempt() && (snapshotActive || (host && host.sessionState === 2))) {
            phase = snapshotActive ? "recording" : "ended";
            markRecorded();
            keepLimit();
            if (phase === "ended")
                recorder.noteEnded();
        }
    }

    // Another accepted session: a notice an earlier attempt left (a refusal,
    // a failed start) goes with it.
    onSessionSerialChanged: {
        if (phase === "idle")
            notice = "";
    }

    // The store measures a capture once as it leaves the snapshot: one that filled is why it ended.
    property Connections storeLimits: Connections {
        target: recorder.store
        ignoreUnknownSignals: true
        function onCapturesChanged() {
            var a = recorder.attempt;
            if (a && (recorder.phase === "recording" || recorder.phase === "ended") && recorder.store
                && typeof recorder.store.limitReachedFor === "function" && recorder.store.limitReachedFor(a.path))
                recorder.limitHit = true;
        }
    }
    property Connections hostState: Connections {
        target: recorder.host
        ignoreUnknownSignals: true
        function onSessionStateChanged() {
            var state = recorder.host.sessionState;
            if (state === 0 || state === 4)
                recorder.hostSettled(state === 4);
            else if (state === 2)
                recorder.followSnapshot();
        }
    }
}
