// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: Main's "Start and record I/Q". It is offered for a saved system
// on a local RTL-SDR, rtl_tcp or Airspy receiver and refused, before anything
// is reserved, for what an ordinary start of it refuses and for an input the
// decoder would open in the receiver's place. It reserves a folder in the real
// capture store and runs the system's ordinary start, whose request alone
// carries the capture: a start waiting for USB access carries it until the
// grant, and loses it with the wait. Nothing restarts for a capture, and no
// later start (Retry, a restart, a card's play) carries one.
Item {
    width: 420
    height: 900

    Loader {
        id: loader
        source: uiDir + "/Main.qml"
    }

    TestCase {
        name: "MainIqRecord"
        when: windowShown

        readonly property var app: loader.item
        property bool originalOnboarding: false
        property bool originalAutoStart: false

        function recorder() {
            var found = findChild(app, "iqRecorder");
            verify(found !== null, "Main has its recorder");
            return found;
        }
        function addSaved(fields) {
            verify(savedSystems.add(Object.assign({name: "County", sourceType: "usb", host: "", port: 1234,
                freqMhz: "460.125", decodeFlag: "-fp"}, fields)));
            return savedSystems.count - 1;
        }
        function uidOf(row) {
            return savedSystems.get(row).uid;
        }
        function useHost(brokered) {
            testContext.useLifecycleHost(false);
            testContext.setUsbBrokered(brokered);
            testContext.useLifecycleHost(true);
        }
        function captureArg(args) {
            var at = args.indexOf("--iq-capture");
            return at >= 0 ? args[at + 1] : "";
        }
        function recordAndStart(row) {
            var r = recorder();
            app.startRecordingByUid(uidOf(row));
            compare(r.phase, "reserving");
            tryCompare(decoderHost, "sessionState", 1, 5000, "reserved, then the system's start");
            compare(r.phase, "starting");
            return captureArg(testContext.lastStartArgs());
        }

        function init() {
            verify(app !== null);
            useHost(false);
            testContext.setLifecyclePhase(0);
            testContext.setUserStopGeneration(0);
            testContext.setDelayedStop(false);
            originalOnboarding = prefs.onboardingDone;
            originalAutoStart = prefs.autoStartOnAttach;
            prefs.onboardingDone = true;
            prefs.autoStartOnAttach = false;
            prefs.setAppReceiver({kind: ""});
            while (savedSystems.count)
                savedSystems.remove(0);
            app.startError = "";
            app.attemptedSource = null;
        }
        function cleanup() {
            app.cancelPendingRestart();
            app.dropPendingStarts("start");
            testContext.setDeviceRequestPends(false);
            testContext.setDelayedStop(false);
            decoderHost.stop();
            testContext.setMetrics({optionsKnown: false, radioSource: ({}), iqCaptureActive: false, iqCapturePath: ""});
            testContext.setLifecyclePhase(0);
            prefs.setAppReceiver({kind: ""});
            prefs.extraArgs = "";
            prefs.onboardingDone = originalOnboarding;
            prefs.autoStartOnAttach = originalAutoStart;
            prefs.acceptedStartKind = "";
            prefs.acceptedStartUid = "";
            while (savedSystems.count)
                savedSystems.remove(0);
            testContext.useLifecycleHost(false);
            testContext.setUsbBrokered(false);
        }

        // Both Radio sheet integration points take Main's recorder; Home's card menu takes its action.
        function test_wiring() {
            var sheet = findChild(app, "radioSheet");
            verify(sheet !== null);
            verify(sheet.iqRecorder === recorder(), "the session's Radio sheet");
            var home = findChild(app, "homeScreen");
            verify(home !== null && typeof home.captureAction === "function", "Home's More offers it");
        }

        // Offered on a local receiver only; refused, with why, for what an
        // ordinary start refuses and for an input the decoder would open instead.
        function test_offer_and_refusals() {
            var usb = addSaved({});
            var udp = addSaved({name: "Net", sourceType: "udp", port: 7355});
            var tcp = addSaved({name: "Remote", sourceType: "rtltcp", host: "receiver.example", port: 1234});
            var typed = addSaved({name: "Typed", extraArgs: "-i /x/audio.wav"});
            var replay = addSaved({name: "Replay", extraArgs: "--iq-replay /x/a.iq.json"});
            var avoided = addSaved({name: "Avoided", avoidSite: true});
            var action = app.captureAction(uidOf(usb));
            verify(action !== null);
            compare(action.refusal, "");
            verify(action.description.indexOf("until you stop listening") > 0, action.description);
            compare(app.captureAction(uidOf(udp)), null, "not offered off a local receiver");
            compare(app.captureAction(uidOf(tcp)).refusal, "", "rtl_tcp records");
            verify(app.captureAction(uidOf(typed)).refusal.indexOf("choose the input") > 0);
            verify(app.captureAction(uidOf(replay)).refusal.indexOf("choose the input") > 0);
            verify(app.captureAction(uidOf(avoided)).refusal.indexOf("avoided") > 0, "an ordinary start's check");
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "receiver.example", port: 1234}));
            compare(app.captureAction(uidOf(usb)).refusal, "", "the app receiver it runs on");
            prefs.setAppReceiver({kind: ""});
            app.startSystem(usb);
            compare(app.captureAction(uidOf(usb)).refusal, "Stop listening first: a capture begins with its system's start.");
        }

        // The action sits in the card's More, first, beside the card's play;
        // a refused one is there disabled, saying why.
        function test_card_menu_action() {
            var row = addSaved({});
            var typed = addSaved({name: "Typed", extraArgs: "-i /x/audio.wav"});
            var udp = addSaved({name: "Net", sourceType: "udp", port: 7355});
            var home = findChild(app, "homeScreen");
            var menu = findChild(home, "savedSystemManageSheet");
            verify(menu !== null);
            home.manageCard(uidOf(typed), "Typed", false, false, uidOf(typed));
            compare(menu.actions[0].objectName, "recordSavedSystemButton");
            verify(!menu.actionEnabled(0), "refused: disabled");
            verify(menu.actionDescription(0).indexOf("choose the input") > 0, menu.actionDescription(0));
            menu.visible = false;
            home.manageCard(uidOf(udp), "Net", false, false, uidOf(udp));
            verify(menu.actions.every(function (a) { return a.key !== "record"; }), "not offered off a local receiver");
            menu.visible = false;
            home.manageCard(uidOf(row), "County", false, false, uidOf(row));
            compare(menu.actions[0].text, "Start and record I/Q");
            verify(menu.actionEnabled(0));
            menu.triggered(0);
            compare(recorder().phase, "reserving", "the action starts the attempt");
            tryCompare(decoderHost, "sessionState", 1, 5000);
            verify(captureArg(testContext.lastStartArgs()).length > 0);
        }

        // A refusal at the tap reserves and starts nothing, and is shown as a start's refusal.
        function test_refused_action_starts_nothing() {
            var typed = addSaved({extraArgs: "-i /x/audio.wav"});
            var before = JSON.stringify(testContext.lastStartArgs());
            app.startRecordingByUid(uidOf(typed));
            compare(recorder().phase, "idle");
            compare(decoderHost.sessionState, 0);
            verify(app.startError.indexOf("choose the input") > 0, app.startError);
            compare(JSON.stringify(testContext.lastStartArgs()), before);
            app.retrySource();
            compare(captureArg(testContext.lastStartArgs()), "", "Retry is an ordinary start");
        }

        // The start carries the capture; the capture ends with listening; no later start carries one.
        function test_record_at_start() {
            var row = addSaved({});
            var path = recordAndStart(row);
            var args = testContext.lastStartArgs();
            verify(path.indexOf("/I-Q captures/") > 0 && /dsdneo_\d{8}_\d{6}Z\.iq$/.test(path), path);
            compare(args[args.indexOf("--iq-capture-format") + 1], "auto");
            compare(args[args.indexOf("--iq-capture-max-mb") + 1], String(prefs.iqCaptureMaxMb));
            compare(app.sessionRow, row);
            verify(app.attemptedSource && JSON.stringify(app.attemptedSource).indexOf(path) < 0, "Retry keeps no capture");
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({optionsKnown: true, radioInput: true, iqCaptureActive: true, iqCapturePath: path});
            compare(recorder().phase, "recording");
            verify(app.restartSite(uidOf(row)), "an in-session restart");
            tryCompare(decoderHost, "sessionState", 1, 5000);
            compare(captureArg(testContext.lastStartArgs()), "", "a restart carries none");
            testContext.setMetrics({iqCaptureActive: false, iqCapturePath: ""});
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            compare(recorder().phase, "idle", "listening stopped: the capture ended");
            app.startSystem(row);
            compare(captureArg(testContext.lastStartArgs()), "", "a later start carries none");
        }

        // A start waiting for USB access carries the capture to its grant.
        function test_usb_grant_records() {
            var row = addSaved({});
            parkRecording(row);
            compare(recorder().phase, "starting");
            grant();
            compare(decoderHost.sessionState, 1, "the grant starts it");
            verify(captureArg(testContext.lastStartArgs()).length > 0, "with its capture");
        }

        // A grant as Android publishes it: the receiver ready and the request answered in one record.
        function grant() {
            testContext.setLocalDeviceRecord("usb", true, "usb");
            testContext.setDongleStatus(true, 0, "Ready");
            testContext.setLocalDeviceRecord("usb", false, "usb");
        }
        function parkRecording(row) {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            testContext.setDeviceRequestPends(true);
            app.startRecordingByUid(uidOf(row));
            tryVerify(function () { return app.awaitingUsbAccess && recorder().carried; }, 5000, "the start waits on access");
            return recorder().attempt.id;
        }

        // A prompt retired unanswered (or refused) ends the attempt; a later grant records nothing.
        function test_unanswered_prompt_drops_the_capture() {
            var row = addSaved({});
            var folder = parkRecording(row);
            testContext.setLocalDeviceRecord("", false, "");
            compare(recorder().phase, "idle");
            compare(recorder().notice, "The USB permission request ended without access, so the capture did not start.");
            verify(!captures.isProtected(folder), "its folder is let go");
            grant();
            compare(decoderHost.sessionState, 1, "the waiting start still starts");
            compare(captureArg(testContext.lastStartArgs()), "", "without a capture");
        }

        // A receiver changed while the start waited records nothing on the new one.
        function test_receiver_changed_during_the_wait() {
            var row = addSaved({});
            parkRecording(row);
            verify(savedSystems.update(row, {sourceType: "rtltcp", host: "receiver.example", port: 1234}));
            grant();
            tryCompare(decoderHost, "sessionState", 1, 5000);
            compare(captureArg(testContext.lastStartArgs()), "", "no capture on the new receiver");
            compare(recorder().phase, "idle");
            compare(recorder().notice, "The receiver changed while the start waited for USB access, so the capture did not start.");
        }

        // Retry replaces the wait at once: a grant before the queued Retry runs records nothing.
        function test_retry_drops_a_waiting_capture() {
            var row = addSaved({});
            parkRecording(row);
            verify(app.attemptedSource !== null);
            app.retrySource();
            verify(app.pendingStartCapture === null, "dropped before the queued Retry runs");
            grant();
            tryCompare(decoderHost, "sessionState", 1, 5000);
            compare(captureArg(testContext.lastStartArgs()), "");
            tryCompare(recorder(), "phase", "idle");
        }

        // Another start replaces the wait: the capture goes with it, its folder is let go, and nothing carries it.
        function test_replaced_wait_drops_the_capture() {
            var row = addSaved({});
            var other = addSaved({name: "Metro", freqMhz: "460.250"});
            var r = recorder();
            var folder = parkRecording(row);
            app.startSystem(other);
            tryCompare(r, "phase", "idle");
            verify(folder.length > 0 && !captures.isProtected(folder), "its folder is no longer kept for the start");
            grant();
            compare(decoderHost.sessionState, 1);
            compare(captureArg(testContext.lastStartArgs()), "", "the other start carries no capture");
        }
    }
}
