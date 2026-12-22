// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml/Util.js" as Util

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
                freqMhz: "460.125", decodeFlag: "-ft"}, fields)));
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
            compare(decoderHost.sessionState, 1, "reserved and started in the same turn");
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
            // The store's first listing counts the serials a reservation needs.
            tryVerify(function () { return captures.listed; }, 5000, "the capture store has listed");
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

        // Running -> Stopping -> Idle with no notice: the snapshot cleared by the session's own teardown marks no
        // early end; the row is a plain finish.
        function test_ordinary_stop_marks_no_early_end() {
            var path = recordAndStart(addSaved({}));
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({optionsKnown: true, radioInput: true, iqCaptureActive: true, iqCapturePath: path});
            compare(recorder().phase, "recording");
            testContext.setDelayedStop(true);
            decoderHost.stop();
            compare(decoderHost.sessionState, 3, "stopping");
            testContext.setMetrics({iqCaptureActive: false, iqCapturePath: ""});
            wait(0);
            testContext.setLifecyclePhase(0);
            tryCompare(decoderHost, "sessionState", 0);
            testContext.setDelayedStop(false);
            compare(recorder().phase, "idle");
            var id = path.split("/").slice(-2)[0];
            tryVerify(function () {
                return captures.captures.some(function (row) { return row.id === id; });
            }, 5000, "listed after the session settled");
            var row = captures.captures.filter(function (r) { return r.id === id; })[0];
            verify(row.endedEarly !== true, "no early end marked");
        }

        // Captures opened over the Spectrum hides it (its sweep stops with it), and Back shows it again.
        function test_captures_hide_the_spectrum() {
            app.startSystem(addSaved({}));
            testContext.setLifecyclePhase(2);
            app.spectrumOpen = true;
            var spectrum = findChild(app, "spectrumLoader");
            tryVerify(function () { return spectrum.visible; }, 5000, "the Spectrum shows");
            app.openCaptures();
            verify(!spectrum.visible, "hidden under Captures");
            app.capturesOpen = false;
            verify(spectrum.visible && app.spectrumOpen, "back to the Spectrum");
            app.spectrumOpen = false;
        }

        // Settings' capture usage is named through its pacer, not its live subtitle.
        function test_settings_usage_is_paced() {
            var row = findChild(app, "manageCapturesRow");
            verify(row !== null);
            var pacer = null;
            for (var i = 0; i < row.resources.length; ++i) {
                if (row.resources[i].hasOwnProperty("spoken"))
                    pacer = row.resources[i];
            }
            verify(pacer !== null, "a SpeechPacer names it");
            compare(row.accessibleDescription, pacer.spoken);
        }

        // Settings' capture usage reads in the binary units of the capture limit (a reserved, empty capture is
        // "0 KiB", never "0 kB").
        function test_settings_usage_is_binary() {
            var path = recordAndStart(addSaved({}));
            testContext.setLifecyclePhase(2);
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            var id = path.split("/").slice(-2)[0];
            tryVerify(function () {
                return captures.captures.some(function (row) { return row.id === id; });
            }, 5000, "listed after the session settled");
            var row = findChild(app, "manageCapturesRow");
            verify(row !== null);
            tryVerify(function () { return /^\d+(\.\d)? (KiB|MiB|GiB) · \d+ captures?$/.test(row.subtitle); }, 3000, row.subtitle);
        }

        // Every flag the mode picker writes (Util.js DECODE_MODES) records; the C++ list is held to these thirteen.
        function test_recording_flags_are_the_pickers() {
            compare(Util.DECODE_MODES.length, 13);
            for (var mode of Util.DECODE_MODES) {
                var sys = {name: "County", sourceType: "usb", host: "", port: 1234, freqMhz: "460.125", decodeFlag: mode.flag};
                compare(sessionArgs.captureRefusal(sys), "", "the picker's " + mode.label);
            }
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
            verify(app.captureAction(uidOf(typed)).refusal.indexOf("Extra decoder arguments") > 0);
            verify(app.captureAction(uidOf(replay)).refusal.indexOf("Extra decoder arguments") > 0);
            verify(app.captureAction(uidOf(avoided)).refusal.indexOf("avoided") > 0, "an ordinary start's check");
            var custom = addSaved({name: "Custom", decodeFlag: "-fp"});
            verify(app.captureAction(uidOf(custom)).refusal.indexOf("decode modes") > 0, "a mode the picker does not write");
            prefs.extraArgs = "-Z";
            verify(app.captureAction(uidOf(usb)).refusal.indexOf("in Settings") > 0, "the app's extras: Settings");
            prefs.extraArgs = "";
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
            verify(menu.actionDescription(0).indexOf("Extra decoder arguments") > 0, menu.actionDescription(0));
            menu.visible = false;
            home.manageCard(uidOf(udp), "Net", false, false, uidOf(udp));
            verify(menu.actions.every(function (a) { return a.key !== "record"; }), "not offered off a local receiver");
            menu.visible = false;
            home.manageCard(uidOf(row), "County", false, false, uidOf(row));
            compare(menu.actions[0].text, "Start and record I/Q");
            verify(menu.actionEnabled(0));
            menu.triggered(0);
            compare(decoderHost.sessionState, 1, "the action starts the system at once");
            compare(recorder().phase, "starting");
            verify(captureArg(testContext.lastStartArgs()).length > 0);
        }

        // A refusal at the tap reserves and starts nothing, and is shown as a start's refusal.
        function test_refused_action_starts_nothing() {
            var typed = addSaved({extraArgs: "-i /x/audio.wav"});
            var before = JSON.stringify(testContext.lastStartArgs());
            app.startRecordingByUid(uidOf(typed));
            compare(recorder().phase, "idle");
            compare(decoderHost.sessionState, 0);
            verify(app.startError.indexOf("Extra decoder arguments") > 0, app.startError);
            compare(JSON.stringify(testContext.lastStartArgs()), before);
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1, 5000, "Retry's own start");
            var args = testContext.lastStartArgs();
            verify(args.indexOf("/x/audio.wav") > 0, "of the system refused");
            compare(captureArg(args), "", "Retry is an ordinary start");
        }

        // The start carries the capture; the capture ends with listening; no later start carries one.
        function test_record_at_start() {
            var row = addSaved({});
            var path = recordAndStart(row);
            var args = testContext.lastStartArgs();
            // The components the app names carry no whitespace (the test's own temporary parent may).
            var generated = path.substring(path.indexOf("/IQ-captures/") + 1);
            verify(path.indexOf("/IQ-captures/") > 0 && /dsdneo_\d{8}_\d{6}Z\.iq$/.test(path) && !/\s/.test(generated), path);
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

        // On a host that brokers USB, the action is offered only while the app
        // holds the receiver already: a recording start never waits on a
        // permission prompt. rtl_tcp needs none.
        function test_usb_access_must_be_held() {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            var row = addSaved({});
            var tcp = addSaved({name: "Remote", sourceType: "rtltcp", host: "receiver.example", port: 1234});
            compare(app.captureAction(uidOf(row)).refusal, app.captureAccessText);
            compare(app.captureAccessText, "Start listening to this system once to give DSD-neo access to its receiver, then start recording.");
            compare(app.captureAction(uidOf(tcp)).refusal, "", "rtl_tcp asks for nothing");
            app.startRecordingByUid(uidOf(row));
            compare(testContext.lastDeviceAccess().count, 0, "no permission is asked for");
            verify(!app.awaitingUsbAccess);
            compare(decoderHost.sessionState, 0);
            compare(app.startError, app.captureAccessText);
            testContext.setLocalDeviceRecord("usb", false, "usb");
            testContext.setDongleStatus(true, 0, "Ready");
            compare(app.captureAction(uidOf(row)).refusal, "", "held now: offered");
            app.startRecordingByUid(uidOf(row));
            compare(decoderHost.sessionState, 1, "started at once");
            verify(captureArg(testContext.lastStartArgs()).length > 0, "with its capture");
        }

        // Access that went between the menu and the start: the start is refused, its folder let go; nothing waits.
        function test_access_gone_at_the_start_refuses() {
            useHost(true);
            testContext.setLocalDeviceRecord("usb", false, "usb");
            testContext.setDongleStatus(true, 0, "Ready");
            var row = addSaved({});
            var capture = recorder().recordStart(uidOf(row));
            verify(capture !== null);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            app.startSavedByUid(uidOf(row), null, capture);
            recorder().startReturned();
            verify(!app.awaitingUsbAccess, "no wait");
            compare(testContext.lastDeviceAccess().count, 0);
            compare(decoderHost.sessionState, 0);
            compare(recorder().phase, "idle");
            verify(!captures.isProtected(capture.id), "its folder is let go");
            compare(app.startError, app.captureAccessText);
        }

        // A capture the decoder ended before a recreated window came back
        // shows as ended; a session this window started adopts nothing.
        function test_adopted_session_capture_already_ended() {
            var row = addSaved({});
            compare(captures.snapshotKnown, true, "no session: nothing to wait for");
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({optionsKnown: false});
            compare(captures.snapshotKnown, false, "a session whose snapshot is not read yet: nothing is inspected");
            testContext.setMetrics({optionsKnown: true, radioInput: true, iqCaptureActive: false,
                iqCapturePath: "/storage/IQ-captures/x/dsdneo_20261220_101500Z.iq"});
            wait(0);
            compare(recorder().phase, "idle", "this window's own session");
            app.sessionAdopted = true;
            tryCompare(recorder(), "phase", "ended");
            verify(recorder().adopted);
            compare(captures.sessionCapturePath, "/storage/IQ-captures/x/dsdneo_20261220_101500Z.iq",
                    "the store keeps the session's capture uninspected, on or off");
            app.sessionAdopted = false;
            testContext.setMetrics({iqCaptureActive: false, iqCapturePath: ""});
        }
    }
}
