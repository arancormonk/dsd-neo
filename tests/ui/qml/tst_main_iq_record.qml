// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: Main's Record I/Q. Record is offered only on a saved system it
// can rebuild exactly; it reserves a folder in the real capture store, ends
// the session with the guarded switch stop, and starts it again with the
// one-shot capture and the expectations read at the tap. Stop starts it
// again without one, and no later start (Retry included) carries a capture.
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

        function init() {
            verify(app !== null);
            testContext.useLifecycleHost(true);
            testContext.setLifecyclePhase(0);
            testContext.setUserStopGeneration(0);
            originalOnboarding = prefs.onboardingDone;
            originalAutoStart = prefs.autoStartOnAttach;
            prefs.onboardingDone = true;
            prefs.autoStartOnAttach = false;
            while (savedSystems.count)
                savedSystems.remove(0);
            app.startError = "";
            app.attemptedSource = null;
        }
        function cleanup() {
            app.cancelPendingRestart();
            app.pendingStart = null;
            decoderHost.stop();
            testContext.setMetrics({optionsKnown: false, radioSource: ({}), iqCaptureActive: false, iqCapturePath: ""});
            testContext.setLifecyclePhase(0);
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
            app.sessionAdopted = true;
            verify(app.iqRouteRefusal.indexOf("before DSD-neo reopened") > 0);
            app.sessionAdopted = false;
            app.exploring = true;
            compare(app.iqRouteRefusal, "Record I/Q works on a saved system. Save this one first, then start it.");
            app.exploring = false;
        }

        function test_record_restarts_with_a_capture_then_stop_without() {
            var row = addSaved({});
            startRunning(row);
            var r = recorder();
            verify(r.canRecord, "offered");
            testContext.setUserStopGeneration(5);
            verify(r.record());
            tryCompare(r, "phase", "starting", 5000, "reserved, switched and started");
            var args = testContext.lastStartArgs();
            var path = captureArg(args);
            verify(path.indexOf("/I-Q captures/") > 0 && /dsdneo_\d{8}_\d{6}Z\.iq$/.test(path), path);
            compare(args[args.indexOf("--iq-capture-format") + 1], "auto");
            compare(args[args.indexOf("--iq-capture-max-mb") + 1], String(prefs.iqCaptureMaxMb));
            compare(testContext.lastStartStopExpectation(), 5, "the start carries the generation read at the tap");
            verify(app.attemptedSource && JSON.stringify(app.attemptedSource).indexOf("iq-capture") < 0
                   && JSON.stringify(app.attemptedSource).indexOf(path) < 0, "Retry keeps no capture");
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({iqCaptureActive: true, iqCapturePath: path});
            compare(r.phase, "recording");
            verify(captures.isProtected(path.split("/").slice(-2)[0]), "the capture is protected while it records");
            verify(r.stop());
            tryVerify(function () { return decoderHost.sessionState === 1; }, 5000, "started again");
            compare(captureArg(testContext.lastStartArgs()), "", "Stop's start carries no capture");
            compare(testContext.lastStartStopExpectation(), 5);
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({iqCaptureActive: false, iqCapturePath: ""});
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            app.startSystem(row);
            compare(captureArg(testContext.lastStartArgs()), "", "a later start carries none");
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
