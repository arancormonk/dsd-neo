// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// Record I/Q (issue #940): one attempt at a time, on the session that runs.
//
// A capture is one stream run, so Record and Stop each restart the running
// saved system the way a settings change does (Main's pending restart):
// Record reserves a capture folder, then asks Main (replaceRequested()) for
// that restart with a one-shot capture request its next start consumes; Stop
// asks for the same restart without one. Either start builds the system with
// its current settings, as any restart does. The request carries the session
// it was made for (Main's sessionSerial). Main says what came of it:
// noteStart() for the restart's start, abandon() for one refused or given up
// before anything stopped or while it stopped.
//
// What the panel says comes from the options snapshot (snapshotActive,
// snapshotPath, the path the session was started with) and the decoder's own
// notice, never from guesses: file growth is only the size. A folder handed to
// a session stays this window's attempt until the host is idle or failed
// again, since the decoder finalizes the file only at its stream's stop.
QtObject {
    id: recorder

    // ---- Wiring (Main) ----
    property var store: null
    property var host: null
    // The limit the next capture gets (the preference).
    property int maxMb: 1024
    // Why the running session cannot be restarted with a capture, "" when it can (Main.iqRouteRefusal).
    property string routeRefusal: ""
    // The saved system the session runs as, and which accepted session it is (Main's sessionSerial).
    property string sessionUid: ""
    property int sessionSerial: 0
    // The restart path's own checks before anything stops (Main.iqPreflight()): a refusal, or "".
    property var preflight: null
    // Whether the restart of this attempt's capture is still on its way (Main: the pending restart or a start
    // waiting for USB access carries it).
    property bool carried: false
    property bool snapshotActive: false
    property string snapshotPath: ""
    // The decoder's latest notice (metrics.uiMessage): why a capture ended.
    property string decoderNotice: ""
    // Main stops the session for a switch and replays it as @p request says.
    signal replaceRequested(var request)

    // ---- State ----
    // idle | reserving | restarting | starting | recording | ended | ending
    property string phase: "idle"
    property var attempt: null
    // Why the last attempt did not do what was asked, or empty.
    property string notice: ""
    property string endedReason: ""
    // Folders handed to a session that may still write into them, released
    // once the host is idle or failed.
    property var held: []
    property bool seenCarried: false
    // What the row was before Stop, to come back to when its restart is refused.
    property string stopFrom: "idle"

    readonly property bool busy: phase === "reserving" || phase === "restarting" || phase === "starting" || phase === "ending"
    readonly property bool recording: phase === "recording"
    readonly property bool snapshotNamesAttempt: attempt !== null && attempt.path.length > 0 && attempt.path === snapshotPath
    // A capture the snapshot names that no attempt of this window made (the
    // Activity was recreated): shown, never stopped from here.
    readonly property bool adoptedCapture: snapshotActive && !snapshotNamesAttempt
    readonly property bool canRecord: routeRefusal.length === 0 && !busy && !recording && !adoptedCapture
    // Stop restarts the system without a capture, so it stops any capture the snapshot has on, this window's or not.
    readonly property bool canStop: (recording || adoptedCapture) && routeRefusal.length === 0
    // The limit of the capture under way (fixed at its tap), else the next one's.
    readonly property int activeMaxMb: attempt !== null && phase !== "idle" ? attempt.maxMb : maxMb
    readonly property string limitText: Util.iqLimitText(activeMaxMb)

    function record() {
        if (!canRecord || !store || !host)
            return false;
        var refused = typeof preflight === "function" ? String(preflight() || "") : "";
        if (refused.length > 0) {
            notice = refused;
            return false;
        }
        notice = "";
        endedReason = "";
        seenCarried = false;
        attempt = {
            uid: sessionUid,
            serial: sessionSerial,
            maxMb: maxMb,
            request: store.reserve(maxMb),
            id: "",
            path: ""
        };
        phase = "reserving";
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

    // Whether the session the attempt was made for still runs.
    function sameSession() {
        return attempt !== null && sessionSerial === attempt.serial && sessionUid === attempt.uid
            && host.sessionState === 2 && routeRefusal.length === 0;
    }

    function reserved(id, result) {
        if (!attempt || attempt.request !== id || phase !== "reserving") {
            if (result.ok && store)
                store.release(result.id);
            return;
        }
        if (!result.ok) {
            fail(spaceText(result));
            return;
        }
        if (!sameSession()) {
            store.release(result.id);
            fail(qsTr("The session changed before the capture could start. Try Record I/Q again."));
            return;
        }
        attempt = Object.assign({}, attempt, {id: result.id, path: result.path});
        phase = "restarting";
        replaceRequested({
            uid: attempt.uid,
            serial: attempt.serial,
            capture: {id: attempt.id, path: attempt.path, maxMb: attempt.maxMb}
        });
    }

    function stop() {
        if (!canStop)
            return false;
        var refused = typeof preflight === "function" ? String(preflight() || "") : "";
        if (refused.length > 0) {
            notice = refused;
            return false;
        }
        notice = "";
        stopFrom = phase;
        phase = "ending";
        replaceRequested({
            uid: sessionUid,
            serial: sessionSerial,
            capture: null
        });
        return true;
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
        if (!capture || !attempt || attempt.id !== capture.id)
            return;
        if (built && built.ok && built.started) {
            held = held.concat([attempt.id]);
            phase = "starting";
            followSnapshot();
            return;
        }
        if (built && built.superseded === true)
            fail(qsTr("Listening was stopped, so the capture did not start."));
        else
            fail(built && built.errorText ? built.errorText : qsTr("The capture did not start."));
    }

    // Main gave up @p request before its start (the stop was not taken, the
    // session failed, another start came first): an unstarted folder goes, and
    // the row is again what the running session shows.
    function abandon(request, why) {
        if (!request)
            return;
        if (request.capture) {
            if (attempt && attempt.id === request.capture.id)
                fail(why);
            return;
        }
        if (phase === "ending") {
            phase = stopFrom === "recording" && namesAttempt() && snapshotActive ? "recording"
                  : namesAttempt() ? "ended" : "idle";
            if (phase === "idle")
                attempt = null;
            notice = why;
        }
    }

    // The session that may have written a capture ended (idle, or failed):
    // what it wrote is final, and this window holds nothing of it any more.
    function hostSettled(failed) {
        if (held.length > 0 && store) {
            for (var id of held)
                store.release(id);
        }
        held = [];
        if (phase === "starting" || phase === "recording" || phase === "ended" || phase === "ending") {
            if (failed && phase === "starting")
                notice = qsTr("Listening failed, so the capture did not run.");
            else if (failed)
                notice = qsTr("Listening stopped with an error; the capture ends there.");
            attempt = null;
            phase = "idle";
            if (store)
                store.refresh();
        }
    }

    function isCaptureNotice(text) {
        return /I\/Q capture/i.test(String(text || ""));
    }
    // Read once the publication that ended the capture has settled: the
    // snapshot's flag and the decoder's notice arrive as two signals.
    function takeEndedReason() {
        if (phase === "ended" && endedReason.length === 0 && isCaptureNotice(decoderNotice))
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
        if (phase === "starting" && names && snapshotActive) {
            phase = "recording";
            markRecorded();
        } else if (phase === "starting" && names) {
            // Its session's snapshot, off: the decoder ended it before any
            // snapshot showed it on, unless the flag is still on its way in
            // the same publication.
            Qt.callLater(recorder.settleStart);
        } else if (phase === "recording" && !(names && snapshotActive)) {
            // The decoder ended it inside the session (a rate change, a
            // stream restart): its notice says why, the file stays.
            phase = "ended";
        }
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

    // A new accepted session: an attempt reserving for the one before fails, and a notice of an earlier session's
    // goes (a notice its own start gives comes after this).
    onSessionSerialChanged: {
        if (phase === "reserving")
            fail(qsTr("The session changed before the capture could start. Try Record I/Q again."));
        else if (phase === "idle")
            notice = "";
    }

    // Checked once the turn that dropped it is over: Main hands a request on
    // (a stop to its start, a permission wait to its start) inside one turn.
    onCarriedChanged: {
        if (carried)
            seenCarried = true;
        else
            Qt.callLater(recorder.checkCarried);
    }
    function checkCarried() {
        if (!carried && seenCarried && phase === "restarting")
            fail(qsTr("Record I/Q was cancelled before the capture started."));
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
            if (state !== 2 && recorder.phase === "reserving")
                recorder.fail(qsTr("The session changed before the capture could start. Try Record I/Q again."));
        }
    }
}
