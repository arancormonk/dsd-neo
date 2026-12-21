// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: Main's Record I/Q. Record is offered only on a saved system this
// window started; it reserves a folder in the real capture store, ends the
// session with the guarded switch stop, and starts the very argv the session
// was started with again, with the one-shot capture and the expectations read
// at the tap. Stop starts it again without one. Nothing a rebuild would change
// (the receiver preference, the row) reaches either, a switch stop the host
// does not take or a failure gives the replacement up, and no later start
// carries a capture.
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
        function startRunning(row) {
            app.startSystem(row);
            compare(decoderHost.sessionState, 1, "the saved system starts");
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({optionsKnown: true, radioInput: true, tunable: true, replayInput: false,
                radioSource: {sourceType: "usb"}, iqCaptureActive: false, iqCapturePath: ""});
        }
        function captureArg(args) {
            var at = args.indexOf("--iq-capture");
            return at >= 0 ? args[at + 1] : "";
        }
        function withoutCapture(args) {
            var at = args.indexOf("--iq-capture");
            var copy = args.slice();
            if (at >= 0)
                copy.splice(at, 6);
            return copy;
        }
        function switchStops() {
            return testContext.roamingHostCalls().switchStops;
        }

        function init() {
            verify(app !== null);
            testContext.useLifecycleHost(true);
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
            app.pendingStart = null;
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
        }

        // Both Radio sheet integration points take Main's recorder.
        function test_radio_sheets_take_the_recorder() {
            var sheet = findChild(app, "radioSheet");
            verify(sheet !== null);
            verify(sheet.iqRecorder === recorder(), "the session's Radio sheet");
        }

        function test_routes_record_refuses() {
            compare(app.iqRouteRefusal, "Record I/Q is available while a session runs.");
            var row = addSaved({});
            startRunning(row);
            compare(app.iqRouteRefusal, "", "a saved system on a live RTL-SDR records");
            verify(app.sessionArgvToken > 0, "its start kept its argv");
            testContext.setMetrics({replayInput: true});
            compare(app.iqRouteRefusal, "Record I/Q needs a live RTL-SDR, rtl_tcp or Airspy receiver.");
            testContext.setMetrics({replayInput: false, radioSource: {sourceType: ""}});
            compare(app.iqRouteRefusal, "Record I/Q needs a live RTL-SDR, rtl_tcp or Airspy receiver.", "a Soapy or stream input");
            testContext.setMetrics({radioSource: {sourceType: "usb"}, operatorTuned: true});
            verify(app.iqRouteRefusal.indexOf("hand-tuned") > 0, app.iqRouteRefusal);
            testContext.setMetrics({operatorTuned: false});
            app.sessionAdopted = true;
            verify(app.iqRouteRefusal.indexOf("before DSD-neo reopened") > 0);
            app.sessionAdopted = false;
            var token = app.sessionArgvToken;
            app.sessionArgvToken = 0;
            verify(app.iqRouteRefusal.indexOf("no longer knows how this session was started") >= 0, "no argv, no Record");
            app.sessionArgvToken = token;
            app.exploring = true;
            compare(app.iqRouteRefusal, "Record I/Q works on a saved system. Save this one first, then start it.");
            app.exploring = false;
        }

        // Record and Stop replay the accepted argv, whatever was changed since:
        // the receiver preference, the saved row, the app's extra options.
        function test_record_and_stop_replay_the_running_session() {
            var row = addSaved({});
            startRunning(row);
            var accepted = testContext.lastStartArgs();
            var r = recorder();
            verify(r.canRecord, "offered");
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.0.0.9", port: 4321}));
            savedSystems.update(row, Object.assign({}, savedSystems.get(row), {freqMhz: "852.5"}));
            prefs.extraArgs = "--iq-capture /elsewhere.iq";
            testContext.setUserStopGeneration(5);
            var stops = switchStops();
            verify(r.record());
            tryCompare(r, "phase", "starting", 5000, "reserved, switched and started");
            compare(switchStops(), stops + 1, "the guarded switch stop");
            var args = testContext.lastStartArgs();
            var path = captureArg(args);
            verify(path.indexOf("/I-Q captures/") > 0 && /dsdneo_\d{8}_\d{6}Z\.iq$/.test(path), path);
            compare(JSON.stringify(withoutCapture(args)), JSON.stringify(accepted), "the accepted argv, as it was");
            compare(args[args.indexOf("--iq-capture-format") + 1], "auto");
            compare(args[args.indexOf("--iq-capture-max-mb") + 1], String(prefs.iqCaptureMaxMb));
            compare(testContext.lastStartStopExpectation(), 5, "the start carries the generation read at the tap");
            verify(app.attemptedSource && JSON.stringify(app.attemptedSource).indexOf(path) < 0, "Retry keeps no capture");
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({iqCaptureActive: true, iqCapturePath: path});
            compare(r.phase, "recording");
            verify(r.stop());
            tryVerify(function () { return decoderHost.sessionState === 1; }, 5000, "started again");
            compare(JSON.stringify(testContext.lastStartArgs()), JSON.stringify(accepted), "Stop replays it alone");
            compare(testContext.lastStartStopExpectation(), 5);
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({iqCaptureActive: false, iqCapturePath: ""});
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            prefs.extraArgs = "";
            prefs.setAppReceiver({kind: ""});
            app.startSystem(row);
            compare(captureArg(testContext.lastStartArgs()), "", "a later start carries none");
        }

        // A refusal leaves the session running: nothing stops for it.
        function test_refused_record_stops_nothing() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            var stops = switchStops();
            app.replaceForCapture({token: app.sessionArgvToken + 99, generation: 0, epoch: 0, capture: null});
            compare(switchStops(), stops, "a request for another session stops nothing");
            compare(decoderHost.sessionState, 2);
        }

        // Android's stop grace runs out and the session runs on: the
        // replacement is given up, its unstarted folder goes, and Record is
        // offered again; a later idle starts nothing of it.
        function test_switch_stop_not_taken() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            testContext.setDelayedStop(true);
            verify(r.record());
            tryCompare(r, "phase", "restarting", 5000);
            compare(decoderHost.sessionState, 3, "stopping");
            testContext.setLifecyclePhase(2);
            compare(r.phase, "idle");
            compare(r.notice, "The session didn't stop, so nothing changed. Try again.");
            verify(app.pendingReplay === null, "nothing waits for a later idle");
            var started = testContext.lastStartArgs();
            testContext.setLifecyclePhase(0);
            wait(0);
            compare(JSON.stringify(testContext.lastStartArgs()), JSON.stringify(started), "and nothing starts");
            testContext.setDelayedStop(false);
        }

        function test_failed_session_gives_the_replacement_up() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            testContext.setDelayedStop(true);
            verify(r.record());
            tryCompare(r, "phase", "restarting", 5000);
            testContext.setLifecyclePhase(4);
            compare(r.phase, "idle");
            verify(r.notice.length > 0);
            verify(app.pendingReplay === null);
            testContext.setDelayedStop(false);
        }

        function test_user_stop_since_the_tap_supersedes_the_capture() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            verify(r.record());
            // The user stops listening from the notification while the folder is reserved.
            testContext.setUserStopGeneration(9);
            tryCompare(r, "phase", "idle", 5000);
            verify(r.notice.length > 0, "said why");
            compare(captureArg(testContext.lastStartArgs()), "", "no capture started");
        }
    }
}
