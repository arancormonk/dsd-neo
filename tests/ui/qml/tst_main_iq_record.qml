// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: Main's Record I/Q. Record is offered on the route
// restart-to-apply restarts (a saved system on a live receiver); it reserves a
// folder in the real capture store, runs the pending restart a site restart
// runs, and the start after it carries the one-shot capture; Stop runs the
// same restart without one. The restart's own checks run before anything
// stops, a stop the host does not take gives the restart up, and no later
// start (Retry included) carries a capture.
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
            testContext.setMetrics({replayInput: true});
            compare(app.iqRouteRefusal, "Record I/Q needs a live RTL-SDR, rtl_tcp or Airspy receiver.");
            testContext.setMetrics({replayInput: false, radioSource: {sourceType: ""}});
            compare(app.iqRouteRefusal, "Record I/Q needs a live RTL-SDR, rtl_tcp or Airspy receiver.", "a Soapy or stream input");
            testContext.setMetrics({radioSource: {sourceType: "usb"}, operatorTuned: true});
            verify(app.iqRouteRefusal.indexOf("hand-tuned") > 0, app.iqRouteRefusal);
            testContext.setMetrics({operatorTuned: false});
            app.exploring = true;
            compare(app.iqRouteRefusal, "Record I/Q works on a saved system. Save this one first, then start it.");
            app.exploring = false;
        }

        // Record restarts the saved system with its current settings and the
        // capture; Stop restarts it without one.
        function test_record_and_stop_restart_the_system() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            verify(r.canRecord, "offered");
            verify(r.record());
            tryCompare(r, "phase", "starting", 5000, "reserved, restarted and started");
            var args = testContext.lastStartArgs();
            var path = captureArg(args);
            verify(path.indexOf("/I-Q captures/") > 0 && /dsdneo_\d{8}_\d{6}Z\.iq$/.test(path), path);
            compare(args[args.indexOf("--iq-capture-format") + 1], "auto");
            compare(args[args.indexOf("--iq-capture-max-mb") + 1], String(prefs.iqCaptureMaxMb));
            compare(app.sessionRow, row, "the saved system's row is the session's again");
            verify(app.attemptedSource && JSON.stringify(app.attemptedSource).indexOf(path) < 0, "Retry keeps no capture");
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({iqCaptureActive: true, iqCapturePath: path});
            compare(r.phase, "recording");
            verify(r.stop());
            tryVerify(function () { return decoderHost.sessionState === 1; }, 5000, "started again");
            compare(captureArg(testContext.lastStartArgs()), "", "Stop's start carries none");
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({iqCaptureActive: false, iqCapturePath: ""});
            app.retrySource();
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            app.startSystem(row);
            compare(captureArg(testContext.lastStartArgs()), "", "a later start carries none");
        }

        // The restart's own checks run before anything stops.
        function test_refused_record_stops_nothing() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            prefs.extraArgs = "--iq-capture /elsewhere.iq";
            var started = JSON.stringify(testContext.lastStartArgs());
            verify(!r.record(), "refused at the tap");
            verify(r.notice.indexOf("Record I/Q") >= 0, r.notice);
            compare(decoderHost.sessionState, 2, "the session runs on");
            prefs.extraArgs = "";
            app.replaceForCapture({uid: app.sessionStartUid, serial: app.sessionSerial + 99, capture: null});
            compare(decoderHost.sessionState, 2, "a request for another session stops nothing");
            compare(JSON.stringify(testContext.lastStartArgs()), started);
        }

        // Android's stop grace runs out and the session runs on: the restart
        // is given up, its unstarted folder goes, and Record is offered again;
        // a later idle starts nothing of it.
        function test_stop_not_taken() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            testContext.setDelayedStop(true);
            verify(r.record());
            tryCompare(r, "phase", "restarting", 5000);
            compare(decoderHost.sessionState, 3, "stopping");
            testContext.setLifecyclePhase(2);
            tryCompare(r, "phase", "idle");
            compare(r.notice, "The session didn't stop, so nothing changed. Try again.");
            verify(app.pendingRestart === null, "nothing waits for a later idle");
            var started = JSON.stringify(testContext.lastStartArgs());
            testContext.setLifecyclePhase(0);
            wait(0);
            compare(JSON.stringify(testContext.lastStartArgs()), started, "and nothing starts");
            testContext.setDelayedStop(false);
        }

        function test_failed_session_gives_the_restart_up() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            testContext.setDelayedStop(true);
            verify(r.record());
            tryCompare(r, "phase", "restarting", 5000);
            testContext.setLifecyclePhase(4);
            tryCompare(r, "phase", "idle");
            verify(r.notice.length > 0);
            testContext.setDelayedStop(false);
        }

        // Another start while the restart stops gives it up: the capture rides nothing else.
        function test_another_start_cancels_the_capture() {
            var row = addSaved({});
            var other = addSaved({name: "Metro", freqMhz: "460.250"});
            startRunning(row);
            var r = recorder();
            testContext.setDelayedStop(true);
            verify(r.record());
            tryCompare(r, "phase", "restarting", 5000);
            app.cancelPendingRestart("start");
            tryCompare(r, "phase", "idle");
            testContext.setDelayedStop(false);
            testContext.setLifecyclePhase(0);
            app.startSystem(other);
            compare(captureArg(testContext.lastStartArgs()), "", "the other start carries no capture");
        }
    }
}
