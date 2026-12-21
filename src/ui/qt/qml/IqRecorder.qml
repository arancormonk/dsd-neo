// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// Record I/Q (issue #940): one attempt at a time, on the session that runs.
//
// A capture is one stream run, so Record and Stop each replace the running
// session: Record reserves a capture folder, then asks Main for the guarded
// replacement a roam uses (replaceRequested(), carrying the user stop
// generation and foreground epoch read at the tap), whose start alone carries
// the one-shot capture; Stop asks for the same replacement without one.
// Main carries the request through the decoder's stop and any USB permission
// wait, and tells this object what its start did (noteStart()). A request
// Main drops on the way (a cancel, another start, a refused permission, a
// receiver change) shows here as no longer carried, and the attempt ends.
//
// What the panel says comes from the options snapshot (snapshotActive,
// snapshotPath) and the decoder's notices (decoderNotice), never from guesses:
// file growth is only the size. A capture's folder stays reserved until the
// session that wrote into it has ended (the host is idle again), since the
// decoder finalizes the file only at its stream's stop, also after a capture
// the decoder ended early.
QtObject {
    id: recorder

    // ---- Wiring (Main) ----
    property var store: null
    property var host: null
    property int maxMb: 1024
    // Why the running session cannot be replaced with a capture, "" when it
    // can (Main.iqRouteRefusal()).
    property string routeRefusal: ""
    // The saved system the session runs as.
    property string sessionUid: ""
    // Whether a request of this attempt is still on its way (Main: a pending
    // restart, a start waiting for USB access, or a restart starting).
    property bool carried: false
    property bool snapshotActive: false
    property string snapshotPath: ""
    // The decoder's latest notice (metrics.uiMessage): why a capture ended.
    property string decoderNotice: ""
    // Main sets pendingRestart to @p request and stops the session for a switch.
    signal replaceRequested(var request)

    // ---- State ----
    // idle | reserving | restarting | starting | recording | ended | ending
    property string phase: "idle"
    property var attempt: null
    // Why the last attempt did not start, or empty.
    property string notice: ""
    property string endedReason: ""
    // Reservations handed to a session that may still write into them,
    // released once the host is idle.
    property var held: []
    property bool seenCarried: false

    readonly property bool busy: phase === "reserving" || phase === "restarting" || phase === "starting" || phase === "ending"
    // A capture of this window's attempt is being written.
    readonly property bool recording: phase === "recording"
    // A capture the snapshot names that no attempt of this window made (the
    // Activity was recreated): shown, never stopped from here.
    readonly property bool adoptedCapture: snapshotActive && (!attempt || attempt.path !== snapshotPath)
    readonly property bool canRecord: routeRefusal.length === 0 && !busy && !recording && !adoptedCapture
    readonly property bool canStop: recording && routeRefusal.length === 0
    readonly property string limitText: Util.iqLimitText(maxMb)

    function readExpectations() {
        if (!host)
            return null;
        var generation = host.userStopGeneration();
        var epoch = host.foregroundEpoch();
        return generation < 0 || epoch < 0 ? null : {generation: generation, epoch: epoch};
    }

    function record() {
        if (!canRecord || !store || !host)
            return false;
        var expected = readExpectations();
        if (!expected) {
            notice = qsTr("DSD-neo could not tell whether listening had been stopped, so it did not record. Try again.");
            return false;
        }
        notice = "";
        endedReason = "";
        seenCarried = false;
        attempt = {
            uid: sessionUid,
            generation: expected.generation,
            epoch: expected.epoch,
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
        var now = readExpectations();
        var same = now && now.generation === attempt.generation && now.epoch === attempt.epoch;
        if (!same || routeRefusal.length > 0 || sessionUid !== attempt.uid) {
            store.release(result.id);
            fail(qsTr("The session changed before the capture could start. Try Record I/Q again."));
            return;
        }
        attempt = Object.assign({}, attempt, {id: result.id, path: result.path});
        phase = "restarting";
        replaceRequested({
            uid: attempt.uid,
            replace: {
                expectedStopGeneration: attempt.generation,
                expectedForegroundEpoch: attempt.epoch,
                capture: {id: attempt.id, path: attempt.path, maxMb: attempt.maxMb}
            }
        });
    }

    function stop() {
        if (!canStop)
            return false;
        var expected = readExpectations();
        if (!expected) {
            notice = qsTr("DSD-neo could not tell whether listening had been stopped, so it did not stop the capture. Try again.");
            return false;
        }
        phase = "ending";
        replaceRequested({
            uid: sessionUid,
            replace: {
                expectedStopGeneration: expected.generation,
                expectedForegroundEpoch: expected.epoch
            }
        });
        return true;
    }

    // The attempt ends without a capture: its reservation goes, and why is said.
    function fail(why) {
        if (attempt && attempt.id.length > 0 && store && held.indexOf(attempt.id) < 0)
            store.release(attempt.id);
        attempt = null;
        phase = "idle";
        notice = why;
    }

    // Main: what the start of @p replace did (sessionArgs' result, or {ok:
    // false, errorText} for a start refused before the host).
    function noteStart(replace, built) {
        if (!replace)
            return;
        if (!replace.capture) {
            if (phase === "ending")
                phase = "idle";
            return;
        }
        if (!attempt || attempt.id !== replace.capture.id)
            return;
        if (built && built.ok && built.started) {
            held = held.concat([attempt.id]);
            phase = recorder.snapshotNamesAttempt() ? "recording" : "starting";
            return;
        }
        if (built && built.superseded === true)
            fail(qsTr("Listening was stopped, so the capture did not start."));
        else
            fail(built && built.errorText ? built.errorText : qsTr("The capture did not start."));
    }

    function snapshotNamesAttempt() {
        return snapshotActive && attempt !== null && attempt.path.length > 0 && attempt.path === snapshotPath;
    }

    // The session that may have written a capture ended: what it wrote is
    // final, and nothing protects it any more.
    function hostIdle() {
        if (held.length > 0 && store) {
            for (var id of held)
                store.release(id);
        }
        held = [];
        if (phase === "starting" || phase === "recording" || phase === "ended" || phase === "ending") {
            attempt = null;
            phase = "idle";
            if (store)
                store.refresh();
        }
    }

    onSnapshotActiveChanged: recorder.followSnapshot()
    onSnapshotPathChanged: recorder.followSnapshot()
    function followSnapshot() {
        if (phase === "starting" && snapshotNamesAttempt()) {
            phase = "recording";
        } else if (phase === "recording" && !snapshotNamesAttempt()) {
            // The decoder ended it inside the session (a rate change, a
            // stream restart): its notice says why, the file stays.
            phase = "ended";
            endedReason = decoderNotice;
        }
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
            if (recorder.host.sessionState === 0)
                recorder.hostIdle();
        }
    }
}
