// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui
import "../../../src/ui/qt/qml/Util.js" as Util

// Issue #924: Main's start path on the app receiver. A start runs on the
// receiver its map resolves to, and the session keeps the one it was accepted
// on; Save as system from the Spectrum keeps the running receiver's serial
// (A-B2, A-B2b); an avoided site's Edit opens its site list (A-B5).
Item {
    width: 420
    height: 900

    Loader {
        id: loader
        source: uiDir + "/Main.qml"
    }

    // Gate r1 F8: the scan-list starter with its bundle preflight, scripted
    // (preflightBundle()'s answer), everything else the real starter's.
    QtObject {
        id: bundleStarter
        property var real: null
        property var answer: ({})
        property var asked: []
        // Issue #1044: the hold each preflight was asked about, as Main passes it.
        property var askedHolds: []
        // Gate r3 H5: a late refusal startLists() gives instead of starting, or null for the real start.
        property var startAnswer: null
        readonly property int maxLists: real ? real.maxLists : 0
        readonly property string draftRefusal: real ? real.draftRefusal : ""
        function preflightBundle(primary, companions, hold) {
            asked = asked.concat([[primary].concat(companions)]);
            askedHolds = askedHolds.concat([hold || ""]);
            return answer;
        }
        function validate(list) { return real.validate(list); }
        function startLists(lists, host, hold) { return startAnswer || real.startLists(lists, host, hold || ""); }
        function sessionCsvPath(list) { return real.sessionCsvPath(list); }
        function joinConflict(primary, other, chosen) { return real.joinConflict(primary, other, chosen || []); }
        function rateError(list) { return real.rateError(list); }
        function hasTetraTargets(list) { return real.hasTetraTargets(list); }
        function bandwidthKhz(list) { return real.bandwidthKhz(list); }
    }

    TestCase {
        name: "MainAppReceiver"
        when: windowShown

        readonly property var app: loader.item
        readonly property string airspyA: "00000000000000AB"
        readonly property string airspyB: "00000000000000CD"
        property bool originalOnboarding: false
        property bool originalAutoStart: false

        // The brokered capability is CONSTANT: it is set before the host is published.
        function useHost(brokered) {
            testContext.useLifecycleHost(false);
            testContext.setUsbBrokered(brokered);
            testContext.useLifecycleHost(true);
        }
        function addSaved(fields) {
            verify(savedSystems.add(Object.assign({name: "County", sourceType: "usb", host: "", port: 1234,
                freqMhz: "851.5", decodeFlag: "-fp"}, fields)));
            return savedSystems.count - 1;
        }
        function receiverOf(args) {
            return testContext.receiverOfArgs(args);
        }
        // Main rebuilt over the session the host still runs, as Android recreates the Activity.
        function recreate() {
            loader.active = false;
            wait(0);
            loader.active = true;
            tryCompare(loader, "status", Loader.Ready);
            verify(app.monitorMode);
        }
        // The operator takes the tuner (a tap on the Spectrum), as the decoder reports it.
        function operatorTunes(hz) {
            testContext.setMetrics({optionsKnown: true, operatorTuned: true, centerFreqHz: hz});
            verify(app.operatorHolds);
        }
        // Spectrum's Save as system at @p hz: the wizard it opens.
        function spectrumSave(hz) {
            var spectrum = findChild(app, "spectrumLoader");
            spectrum.active = true;
            tryCompare(spectrum, "status", Loader.Ready);
            spectrum.item.saveAsSystem(hz);
            verify(app.wizardOpen);
            return findChild(app, "wizardScreen");
        }
        // Saves what the wizard was opened on, returning the new row.
        function commitFound(wizard, name) {
            var count = savedSystems.count;
            wizard.nameText = name;
            wizard.decodeFlag = "-fA";
            wizard.commit();
            compare(savedSystems.count, count + 1, "the found system is saved");
            return savedSystems.count - 1;
        }
        // The argv the saved row @p row starts with, As saved, on an idle host.
        function nextStartArgs(row) {
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            testContext.setMetrics({operatorTuned: false, optionsKnown: false});
            app.startSystem(row);
            compare(decoderHost.sessionState, 1, "the saved row starts");
            return testContext.lastStartArgs();
        }

        function init() {
            verify(app !== null);
            // Every binding and handler the receiver reaches runs here: any warning is a defect.
            failOnWarning(/./);
            useHost(false);
            testContext.setLifecyclePhase(0);
            testContext.setLifecycleFailure("");
            testContext.setLifecycleFailureKind(0);
            testContext.resetDeviceAccess();
            prefs.setAppReceiver({kind: ""});
            testContext.clearAppReceiver();
            originalOnboarding = prefs.onboardingDone;
            originalAutoStart = prefs.autoStartOnAttach;
            prefs.onboardingDone = true;
            prefs.autoStartOnAttach = false;
            while (savedSystems.count)
                savedSystems.remove(0);
            while (scanLists.count)
                scanLists.remove(0);
            app.currentTab = 0;
            app.dismissedFailure = "";
            app.startError = "";
            app.attemptedSource = null;
        }
        function cleanup() {
            // The Receiver sheet reads the real AppPrefs: closed before prefs goes back to the fixture's map.
            for (var name of ["idleSettingsScreen", "sessionSettingsScreen"])
                findChild(findChild(app, name), "appReceiverSheet").visible = false;
            findChild(app, "listenReceiverChoices").visible = false;
            findChild(app, "listenReceiverSheet").visible = false;
            Ui.Theme.resetFontScale();
            app.currentTab = 0;
            app.wizardOpen = false;
            findChild(app, "siteChooserSheet").visible = false;
            app.cancelPendingRestart();
            app.pendingStart = null;
            app.awaitingUsbAccess = false;
            app.attemptedSource = null;
            app.startError = "";
            app.dismissedFailure = "";
            decoderHost.stop();
            testContext.setMetrics({operatorTuned: false, optionsKnown: false, radioSource: ({}), airspy: ({})});
            testContext.setLifecyclePhase(0);
            testContext.setLocalDeviceRecord("usb", false, "");
            testContext.setDongleStatus(false, 0, "");
            testContext.setUsbBrokered(false);
            testContext.setAttachedDeviceSource("");
            testContext.setLifecycleFailureKind(0);
            testContext.setLifecycleFailure("");
            prefs.setAppReceiver({kind: ""});
            testContext.clearAppReceiver();
            prefs.acceptedStartKind = "";
            prefs.acceptedStartUid = "";
            prefs.acceptedStartReceiver = ({});
            prefs.lastStartedKind = "";
            prefs.lastStartedUid = "";
            prefs.exploreSourceType = "";
            prefs.exploreFreqMhz = "";
            prefs.onboardingDone = originalOnboarding;
            prefs.autoStartOnAttach = originalAutoStart;
            while (savedSystems.count)
                savedSystems.remove(0);
            while (scanLists.count)
                scanLists.remove(0);
            app.scanListOpen = false;
            testContext.useLifecycleHost(false);
        }

        // ---- A-B2: Save as system after an operator tune keeps the dongle ----

        function test_spectrum_save_after_an_operator_tune_keeps_the_rtl_serial() {
            var row = addSaved({rtlSerial: "B"});
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            operatorTunes(852000000);
            var wizard = spectrumSave(852000000);
            var found = commitFound(wizard, "Found");
            compare(savedSystems.get(found).rtlSerial, "B", "the dongle the session ran on");
            var receiver = receiverOf(nextStartArgs(found));
            compare(receiver.kind, "usb");
            compare(receiver.rtlSerial, "B", "its next start opens that dongle");
        }

        function test_spectrum_save_keeps_the_airspy_serial() {
            var row = addSaved({sourceType: "airspy", airspy: {serial: airspyA, lna_gain: "9"}});
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            var wizard = spectrumSave(851500000);
            compare(wizard.sourceType, "airspy");
            var found = commitFound(wizard, "Found");
            compare(String(savedSystems.get(found).airspy.serial || ""), airspyA, "the Airspy the session ran on");
            compare(savedSystems.get(found).airspy.lna_gain, undefined, "only the serial is kept");
            var receiver = receiverOf(nextStartArgs(found));
            compare(receiver.kind, "airspy");
            compare(receiver.airspy.serial, airspyA, "its next start opens that Airspy");
        }

        function test_spectrum_save_after_an_operator_tune_keeps_the_airspy_serial() {
            var row = addSaved({sourceType: "airspy", airspy: {serial: airspyA}});
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            operatorTunes(852000000);
            var found = commitFound(spectrumSave(852000000), "Found");
            compare(receiverOf(nextStartArgs(found)).airspy.serial, airspyA);
        }

        // ---- A-B2b: Save as system right after an Activity recreation ----

        function test_spectrum_save_after_recreation_data() {
            return [
                {tag: "saved system on an RTL-SDR serial", kind: "saved",
                    receiver: {kind: "usb", rtlSerial: "B", host: "", port: 0, airspy: {}}},
                {tag: "saved system on an Airspy serial", kind: "saved",
                    receiver: {kind: "airspy", rtlSerial: "", host: "", port: 0, airspy: {serial: "00000000000000AB"}}},
                {tag: "adopted Explore on an RTL-SDR serial", kind: "explore",
                    receiver: {kind: "usb", rtlSerial: "B", host: "", port: 0, airspy: {}}},
                {tag: "adopted Explore on an Airspy serial", kind: "explore",
                    receiver: {kind: "airspy", rtlSerial: "", host: "", port: 0, airspy: {serial: "00000000000000AB"}}}
            ];
        }
        function test_spectrum_save_after_recreation(data) {
            // A system saved for any dongle that ran on the one the session's
            // start was accepted with (an app receiver, or Advanced arguments).
            var row = addSaved({});
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            prefs.acceptedStartKind = data.kind;
            prefs.acceptedStartUid = data.kind === "saved" ? savedSystems.get(row).uid : "";
            prefs.acceptedStartReceiver = data.receiver;
            recreate();
            var wizard = spectrumSave(851500000);
            compare(wizard.sourceType, data.receiver.kind);
            var found = commitFound(wizard, "Found");
            var receiver = receiverOf(nextStartArgs(found));
            compare(receiver.kind, data.receiver.kind);
            if (data.receiver.kind === "usb")
                compare(receiver.rtlSerial, "B");
            else
                compare(receiver.airspy.serial, "00000000000000AB");
        }

        // ---- The start: the gate, the preflight, the session's receiver ----

        // The USB gate asks for the receiver the start runs on, its kind and
        // serial, not the one the system was saved with; the grant starts it
        // there. Requested kind is what the pill names.
        function test_gate_asks_for_the_receiver_the_start_runs_on_data() {
            return [
                {tag: "app Airspy over a saved dongle", receiver: {kind: "airspy", airspy: {serial: airspyA}},
                    saved: {}, kind: "airspy", serial: airspyA},
                {tag: "app dongle by serial over a saved Airspy", receiver: {kind: "usb", rtlSerial: "C"},
                    saved: {sourceType: "airspy", airspy: {serial: airspyB}}, kind: "usb", serial: "C"},
                {tag: "As saved", receiver: {kind: ""}, saved: {sourceType: "airspy", airspy: {serial: airspyB}},
                    kind: "airspy", serial: airspyB},
                // R22: the receiver the app builds, the saved one As saved, even when
                // Advanced arguments choose another; the decoder judges those.
                {tag: "As saved, an Advanced -i names another dongle", receiver: {kind: ""},
                    saved: {rtlSerial: "A", extraArgs: "-i rtl:serial=B"}, kind: "usb", serial: "A", argvSerial: "B"},
                {tag: "app dongle over an Advanced -i", receiver: {kind: "usb", rtlSerial: "C"},
                    saved: {rtlSerial: "A", extraArgs: "-i rtl:serial=B"}, kind: "usb", serial: "C"}
            ];
        }
        function test_gate_asks_for_the_receiver_the_start_runs_on(data) {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            verify(prefs.setAppReceiver(data.receiver));
            var row = addSaved(data.saved);
            app.startSystem(row);
            verify(app.awaitingUsbAccess, "the start waits on access");
            compare(testContext.lastDeviceAccess().source, data.kind);
            compare(testContext.lastDeviceAccess().serial, data.serial);
            compare(findChild(app, "homeScreen").requestedSource, data.kind);
            compare(app.attemptedSource.system.sourceType, data.kind, "the card names the receiver tried");
            compare(app.pendingStart.sourceType, data.saved.sourceType || "usb", "the wait keeps the map as given");
            testContext.setLocalDeviceRecord(data.kind, false, data.kind);
            testContext.setLocalDeviceSerial(data.serial);
            testContext.setDongleStatus(true, 0, "Ready");
            compare(decoderHost.sessionState, 1, "the grant starts it");
            var receiver = receiverOf(testContext.lastStartArgs());
            compare(receiver.kind, data.kind);
            compare(data.kind === "usb" ? receiver.rtlSerial : receiver.airspy.serial, data.argvSerial || data.serial);
        }

        // A start the app receiver cannot run is refused before any USB
        // request, on Home's card, with who mends it.
        function test_refusal_asks_for_no_usb_access_data() {
            return [
                {tag: "damaged receiver", raw: "soapy", saved: {}, category: "receiver"},
                {tag: "Airspy below its range", receiver: {kind: "airspy", airspy: {}}, saved: {freqMhz: "10.0"},
                    category: "item"},
                {tag: "Advanced arguments that hide the receiver", receiver: {kind: "usb", rtlSerial: ""},
                    saved: {extraArgs: "--"}, category: "item"},
                {tag: "the app's arguments refuse the replaced start", receiver: {kind: "usb", rtlSerial: ""},
                    saved: {}, extras: "-r capture.bin", category: "appExtras"}
            ];
        }
        function test_refusal_asks_for_no_usb_access(data) {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            if (data.raw)
                testContext.storeAppReceiverField("kind", data.raw);
            else
                verify(prefs.setAppReceiver(data.receiver));
            prefs.extraArgs = data.extras || "";
            try {
                app.startSystem(addSaved(data.saved));
                compare(testContext.lastDeviceAccess().count, 0, "no USB request");
                verify(!app.awaitingUsbAccess);
                compare(decoderHost.sessionState, 0);
                verify(app.startError.length > 0, "the reason is shown");
                verify(app.showFailure);
                compare(app.attemptedSource.category, data.category);
                verify(app.attemptedSource.overridden);
            } finally {
                prefs.extraArgs = "";
            }
        }

        // Issue #1044: arguments the decoder's own check refuses are refused As
        // saved before any USB request, naming the field; Edit goes where it
        // is mended, and the card says so for the app's arguments.
        function test_refused_arguments_ask_for_no_usb_access() {
            // The focus asserted below needs the window active, whatever case ran before.
            app.requestActivate();
            tryCompare(app, "active", true);
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            var home = findChild(app, "homeFailureCard");
            try {
                app.startSystem(addSaved({extraArgs: "--bogus"}));
                compare(testContext.lastDeviceAccess().count, 0, "no USB request");
                verify(!app.awaitingUsbAccess);
                compare(app.startError, "“County” has Extra decoder arguments the decoder refuses: Unrecognized "
                        + "option (argument 1). Edit the source to correct them.");
                compare(app.attemptedSource.category, "item");
                compare(app.failureRepair(), "item");
                compare(home.editText, "Edit source");
                app.startError = "";
                prefs.extraArgs = "--frame-log --print-config";
                app.startSystem(addSaved({}));
                compare(testContext.lastDeviceAccess().count, 0, "no USB request");
                compare(app.startError, "The Extra decoder arguments in Settings were refused: --frame-log needs a "
                        + "value, but an option follows it. Edit them, then tap Retry.");
                compare(app.failureRepair(), "appExtras");
                tryCompare(home, "editText", "Edit arguments");
                app.editFailedSource();
                verify(!app.wizardOpen);
                compare(app.currentTab, 2, "Settings");
                var extras = findChild(findChild(app, "idleSettingsScreen"), "settingsExtraArgs");
                tryVerify(function () { return extras.input.activeFocus; }, 5000, "Extra decoder arguments focused");
            } finally {
                prefs.extraArgs = "";
                app.startError = "";
                app.currentTab = 0;
            }
        }

        // A scan list's start waits on the app receiver's device too, and one
        // with a target the receiver cannot tune is refused before any USB
        // request, naming that target.
        function test_scan_list_gate_and_refusal_on_the_app_receiver() {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: airspyA}}));
            verify(scanLists.add({name: "Night scan", sourceType: "usb", entries: [
                {kind: "freq", name: "Low", protocol: "p25", freqMhz: "10.5", enabled: true}]}));
            app.startScanList(scanLists.count - 1);
            compare(testContext.lastDeviceAccess().count, 0, "no USB request");
            verify(app.startError.indexOf("10.500000 MHz") >= 0, app.startError);
            compare(app.attemptedSource.kind, "scan");
            verify(scanLists.update(scanLists.count - 1, Object.assign({}, scanLists.get(scanLists.count - 1), {
                entries: [{kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5", enabled: true}]})));
            app.startScanList(scanLists.count - 1);
            verify(app.awaitingUsbAccess);
            compare(testContext.lastDeviceAccess().source, "airspy");
            compare(testContext.lastDeviceAccess().serial, airspyA);
        }

        // Design 7: a companion list a scan's start refuses (a target the app
        // receiver cannot tune) is the one Edit source opens.
        function test_refused_companion_is_the_list_edit_opens() {
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
            verify(scanLists.add({name: "Night scan", sourceType: "usb", entries: [
                {kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5", enabled: true}]}));
            var primary = scanLists.count - 1;
            verify(scanLists.add({name: "Low band", sourceType: "usb", entries: [
                {kind: "freq", name: "Low", protocol: "p25", freqMhz: "10.5", enabled: true}]}));
            var companion = scanLists.get(scanLists.count - 1).uid;
            app.startScanBundle(primary, [companion]);
            compare(decoderHost.sessionState, 0, "refused");
            verify(app.startError.indexOf("10.500000 MHz") >= 0, app.startError);
            compare(app.attemptedSource.uid, scanLists.get(primary).uid, "Retry starts the session it was");
            compare(app.failureRepair(), "item");
            app.editFailedSource();
            verify(app.scanListOpen, "the scan-list editor");
            compare(findChild(app, "scanListScreen").editUid, companion, "on the companion it refused");
        }

        // Gate r1 F8: a scan of several lists is checked as the one session it
        // starts before any USB request: a refusal only the bundle shows (a
        // companion that cannot join) is the card's, and Edit opens that list.
        function test_scan_bundle_is_refused_as_one_session_before_usb() {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No RTL-SDR attached");
            verify(scanLists.add({name: "Night scan", sourceType: "usb", entries: [
                {kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5", enabled: true}]}));
            var primary = scanLists.count - 1;
            var primaryUid = scanLists.get(primary).uid;
            verify(scanLists.add({name: "Low band", sourceType: "usb", entries: [
                {kind: "freq", name: "Repeater", protocol: "p25", freqMhz: "852.5", enabled: true}]}));
            var companion = scanLists.get(scanLists.count - 1).uid;
            bundleStarter.real = scanListStarter;
            bundleStarter.asked = [];
            bundleStarter.askedHolds = [];
            bundleStarter.answer = {message: "“Low band” cannot scan with “Night scan”: another gain.", category: "item",
                uid: companion};
            testContext.useScanListStarter(bundleStarter);
            try {
                app.startScanBundle(primary, [companion]);
                compare(JSON.stringify(bundleStarter.asked), JSON.stringify([[primaryUid, companion]]), "the whole bundle");
                compare(testContext.lastDeviceAccess().count, 0, "no USB request");
                verify(!app.awaitingUsbAccess);
                compare(app.startError, "“Low band” cannot scan with “Night scan”: another gain.");
                app.editFailedSource();
                verify(app.scanListOpen);
                compare(findChild(app, "scanListScreen").editUid, companion, "Edit opens the list refused");
                app.scanListOpen = false;
                // A bundle it passes waits on USB access as before.
                bundleStarter.answer = ({});
                app.startScanBundle(primary, [companion]);
                verify(app.awaitingUsbAccess);
                compare(testContext.lastDeviceAccess().source, "usb");
                // Issue #1044: a start held on a target asks the preflight about that hold.
                app.awaitingUsbAccess = false;
                app.pendingStart = null;
                bundleStarter.answer = {message: "This scan list cannot start held on that channel.", category: "item",
                    uid: primaryUid};
                var asked = testContext.lastDeviceAccess().count;
                app.startScanBundle(primary, [], "desk-1");
                compare(bundleStarter.askedHolds[bundleStarter.askedHolds.length - 1], "desk-1", "the hold is asked about");
                compare(testContext.lastDeviceAccess().count, asked, "a refused hold asks for no device");
                compare(app.startError, "This scan list cannot start held on that channel.");
            } finally {
                testContext.useScanListStarter(null);
                bundleStarter.real = null;
            }
        }

        // Gate r3 H5: a companion refused only at start, past the preflight (its
        // target CSV gone, found by preparing it), is the list Edit source
        // opens, from the start result's uid; Retry still starts the bundle.
        function test_late_scan_refusal_edits_the_companion_it_names() {
            verify(scanLists.add({name: "Night scan", sourceType: "usb", entries: [
                {kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5", enabled: true}]}));
            var primary = scanLists.count - 1;
            var primaryUid = scanLists.get(primary).uid;
            verify(scanLists.add({name: "Low band", sourceType: "usb", entries: [
                {kind: "freq", name: "Repeater", protocol: "p25", freqMhz: "852.5", enabled: true}]}));
            var companion = scanLists.get(scanLists.count - 1).uid;
            bundleStarter.real = scanListStarter;
            bundleStarter.answer = ({});
            bundleStarter.startAnswer = {ok: false, started: false, error: "“Low band”: the selected target CSV is unavailable.",
                category: "item", uid: companion, warnings: [], args: [], targetCount: 0};
            testContext.useScanListStarter(bundleStarter);
            try {
                app.startScanBundle(primary, [companion]);
                compare(decoderHost.sessionState, 0);
                compare(app.startError, "“Low band”: the selected target CSV is unavailable.");
                compare(app.attemptedSource.uid, primaryUid, "Retry starts the bundle");
                var editor = findChild(app, "scanListScreen");
                // Gate r5f: saving the primary, which the refusal is not about, leaves the card up.
                verify(app.showFailure);
                editor.openFor(primary);
                compare(editor.editUid, primaryUid);
                editor.saved();
                verify(app.showFailure, "the companion's failure stays");
                app.editFailedSource();
                verify(app.scanListOpen);
                compare(editor.editUid, companion, "Edit opens the list refused");
                // Gate r5t: saving that companion mends the attempt; Retry still starts the bundle.
                editor.saved();
                verify(!app.showFailure, "saving the list refused dismisses the card");
            } finally {
                app.scanListOpen = false;
                testContext.useScanListStarter(null);
                bundleStarter.startAnswer = null;
                bundleStarter.real = null;
            }
        }

        // Gate r3 H6: an app receiver unplugged during the session (the run
        // ends with no input failure, Home shows the lost-receiver notice):
        // Edit source opens the Receiver sheet; a later start's refusal wins.
        function test_unplugged_app_receiver_edits_the_receiver() {
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: "C"}));
            app.startSystem(addSaved({}));
            testContext.setLifecyclePhase(2);
            testContext.setReceiverHealth("lost", "usb");
            try {
                testContext.setLifecyclePhase(0);
                tryCompare(app, "receiverNoticeShown", true);
                compare(decoderHost.inputFailureKind || 0, 0, "no input failure");
                compare(app.failureRepair(), "receiver");
                app.editFailedSource();
                compare(app.currentTab, 2, "Settings");
                tryCompare(findChild(findChild(app, "idleSettingsScreen"), "appReceiverSheet"), "visible", true);
                findChild(findChild(app, "idleSettingsScreen"), "appReceiverSheet").visible = false;
                app.currentTab = 0;
                // A newer start the system's own settings refuse is the item's.
                app.startSystem(addSaved({freqMhz: "x"}));
                verify(app.startError.length > 0);
                compare(app.failureRepair(), "item");
            } finally {
                testContext.setReceiverHealth("ok", "");
            }
        }

        // R22: the USB gate and the failure card name the receiver the app
        // builds. As saved, the saved RTL-SDR, though app-wide Extra decoder
        // arguments open an Airspy (a documented limit: the decoder judges
        // them); with an app receiver set, that receiver.
        function test_failure_card_names_the_receiver_the_app_builds_data() {
            return [
                {tag: "As saved, arguments open another", receiver: {kind: ""}, extras: "-i airspy:145M", kind: "usb",
                    label: "USB RTL-SDR", text: "RTL-SDR needs USB permission again, so the session was not started. Tap Retry, then allow access when asked."},
                {tag: "an app Airspy", receiver: {kind: "airspy", airspy: {}}, extras: "", kind: "airspy",
                    label: "Airspy R2 / Mini", text: "Airspy needs USB permission again, so the session was not started. Tap Retry, then allow access when asked."}
            ];
        }
        function test_failure_card_names_the_receiver_the_app_builds(data) {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            verify(prefs.setAppReceiver(data.receiver));
            prefs.extraArgs = data.extras;
            try {
                app.startSystem(addSaved({}));
                verify(app.awaitingUsbAccess);
                compare(testContext.lastDeviceAccess().source, data.kind, "the request");
                compare(app.attemptedSource.system.sourceType, data.kind, "the card's receiver");
                compare(app.sourceLabel(), data.label);
                compare(app.attemptedSource.input.sourceType, "usb", "the attempt as given");
                testContext.setLifecycleFailureKind(10);
                compare(app.receiverStartFailure(false), data.text);
            } finally {
                prefs.extraArgs = "";
                testContext.clearAppReceiver();
                testContext.setLifecycleFailureKind(0);
            }
        }

        // Gate r1 F6: a running radio session whose row is edited off a radio
        // (a file, TCP audio) still names its radio: the monitor, Save as
        // system and a recreation; the stored row keeps the edit.
        function test_session_keeps_its_radio_when_its_row_leaves_radio_data() {
            return [{tag: "file", fields: {sourceType: "file", filePath: "/tmp/capture.wav"}},
                    {tag: "TCP audio", fields: {sourceType: "tcp", host: "10.0.0.2", port: 7355}}];
        }
        function test_session_keeps_its_radio_when_its_row_leaves_radio(data) {
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: airspyA}}));
            var row = addSaved({});
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            verify(savedSystems.update(row, data.fields));
            findChild(app, "wizardScreen").saved(savedSystems.get(row).uid);
            compare(savedSystems.get(row).sourceType, data.fields.sourceType, "the row keeps its edit");
            compare(app.sessionSystem.sourceType, "airspy", "the session runs on its Airspy");
            compare(app.sessionSystem.airspy.serial, airspyA);
            compare(app.foundSessionSystem().sourceType, "airspy", "what Save as system opens on");
            recreate();
            compare(app.sessionSystem.sourceType, "airspy", "after a recreation too");
        }

        // The reverse of F6: a session started on TCP or UDP audio or a file
        // keeps that source in its view when its row is edited to a radio, a
        // recreation included; the stored row keeps the edit.
        function test_session_keeps_its_audio_source_when_its_row_becomes_a_radio_data() {
            return [{tag: "TCP audio", saved: {sourceType: "tcp", host: "10.0.0.2", port: 7355},
                        keep: {host: "10.0.0.2", port: 7355}},
                    {tag: "UDP audio", saved: {sourceType: "udp", port: 7356}, keep: {port: 7356}},
                    {tag: "file", saved: {sourceType: "file", decodeFlag: "-fp"}, file: "capture.wav"}];
        }
        function test_session_keeps_its_audio_source_when_its_row_becomes_a_radio(data) {
            var saved = Object.assign({}, data.saved);
            if (data.file) {
                saved.filePath = testContext.writeFixtureCsv(data.file, "RIFF");
                data.keep = {filePath: saved.filePath};
            }
            var row = addSaved(saved);
            app.startSystem(row);
            compare(decoderHost.sessionState, 1, app.startError);
            testContext.setLifecyclePhase(2);
            var expectSource = function (why) {
                compare(app.sessionSystem.sourceType, data.saved.sourceType, why);
                for (var key in data.keep)
                    compare(app.sessionSystem[key], data.keep[key], why + ": " + key);
            };
            expectSource("the start");
            verify(savedSystems.update(row, {sourceType: "rtltcp", host: "10.0.0.9", port: 1234}));
            findChild(app, "wizardScreen").saved(savedSystems.get(row).uid);
            compare(savedSystems.get(row).sourceType, "rtltcp", "the row keeps its edit");
            expectSource("an edit to a radio");
            recreate();
            expectSource("a recreation");
        }

        // R22 (R17): the session records the source the app built: a file
        // row's own file, its view that replay after a recreation too. A USB
        // row whose Advanced arguments replay a file records the dongle, as
        // the decoder judges those arguments (a documented limit).
        function test_session_records_the_source_the_app_builds() {
            var path = testContext.writeFixtureCsv("saved-replay.wav", "RIFF");
            var file = addSaved({sourceType: "file", filePath: path});
            app.startSystem(file);
            compare(decoderHost.sessionState, 1, app.startError);
            testContext.setLifecyclePhase(2);
            compare(prefs.acceptedStartReceiver.kind, "file");
            compare(prefs.acceptedStartReceiver.filePath, path, "the file row's own file");
            recreate();
            compare(app.sessionSystem.sourceType, "file", "after a recreation");
            compare(app.sessionSystem.filePath, path);
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            app.startSystem(addSaved({rtlSerial: "B", extraArgs: "-i /captures/replay.wav"}));
            compare(decoderHost.sessionState, 1, app.startError);
            testContext.setLifecyclePhase(2);
            compare(prefs.acceptedStartReceiver.kind, "usb", "the receiver the app built");
            compare(prefs.acceptedStartReceiver.rtlSerial, "B");
            compare(app.sessionSystem.sourceType, "usb");
        }

        // Gate r1 F11: Edit source on a failed Explore here from an RTL-TCP
        // server, under an app receiver, asks for no endpoint and keeps the
        // detection's own: As saved again, it is that server that is tried.
        function test_explore_here_edit_keeps_its_server_under_an_app_receiver() {
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: ""}));
            var hit = {name: "Exploring", sourceType: "rtltcp", host: "10.0.0.8", port: 1235, freqMhz: "463.5521",
                decodeFlag: "-fA", gainDb: 21, trunking: false};
            app.attemptedSource = app.attemptOf({kind: "explore", uid: "", remember: false, input: hit});
            app.editFailedSource();
            verify(app.exploreSetupOpen);
            findChild(app, "exploreSetupScreen").submit();
            compare(decoderHost.sessionState, 1, "it starts, on the app receiver");
            compare(app.attemptedSource.input.host, "10.0.0.8", "the detection's own server");
            compare(app.attemptedSource.input.port, 1235);
            testContext.setLifecyclePhase(4);
            verify(prefs.setAppReceiver({kind: ""}));
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            var receiver = receiverOf(testContext.lastStartArgs());
            compare(receiver.kind, "rtltcp");
            compare(receiver.host, "10.0.0.8", "As saved, the detection's server");
            compare(receiver.port, 1235);
        }

        // Gate r1 F4: a session its named dongle's loss ended before the
        // Activity was recreated: Reconnect asks for that dongle by serial.
        function test_reconnect_after_a_loss_and_a_recreation_names_the_dongle() {
            useHost(true);
            testContext.setLocalDeviceRecord("usb", false, "usb");
            testContext.setLocalDeviceSerial("B");
            testContext.setDongleStatus(true, 0, "Ready: RTL-SDR");
            app.startSystem(addSaved({rtlSerial: "B"}));
            compare(decoderHost.sessionState, 1);
            testContext.setLifecyclePhase(2);
            testContext.setReceiverHealth("lost", "usb");
            testContext.setLocalDeviceRecord("", false, "usb");
            testContext.setDongleStatus(false, 3, "RTL-SDR detached");
            testContext.setLifecyclePhase(0);
            try {
                loader.active = false;
                wait(0);
                loader.active = true;
                tryCompare(loader, "status", Loader.Ready);
                compare(app.attemptedSource, null, "a recreated Activity holds no attempt");
                verify(app.receiverEnded);
                testContext.resetDeviceAccess();
                app.retrySource();
                compare(testContext.lastDeviceAccess().count, 1, "Reconnect asks for access");
                compare(testContext.lastDeviceAccess().source, "usb");
                compare(testContext.lastDeviceAccess().serial, "B", "for the dongle the session ran on");
            } finally {
                testContext.setReceiverHealth("ok", "");
            }
        }

        // A-B3: a source the app does not know is refused with its reason, not
        // ignored or started as a file.
        function test_unknown_source_is_refused_data() {
            return [{tag: "empty", source: ""}, {tag: "soapy", source: "soapy"}];
        }
        function test_unknown_source_is_refused(data) {
            app.startSystem(addSaved({sourceType: data.source}));
            compare(decoderHost.sessionState, 0);
            compare(app.startError, "This system's source is not one the app knows. Edit it.");
        }

        // The session keeps the receiver its start was accepted on: an app
        // receiver changed since is the next start's; a squelch or profile
        // save, a wizard edit of its row and a recreation keep it.
        function test_session_keeps_its_receiver() {
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: airspyA}}));
            var row = addSaved({name: "County", rtlSerial: "B"});
            var uid = savedSystems.get(row).uid;
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            var expectAirspy = function (why) {
                compare(app.sessionSystem.sourceType, "airspy", why);
                compare(app.sessionSystem.airspy.serial, airspyA, why);
                verify(app.sessionSystem.rtlSerial === undefined, why + ": no dongle serial");
            };
            expectAirspy("the start");
            compare(prefs.acceptedStartReceiver.kind, "airspy", "kept with the accepted start");
            compare(app.sessionSystem.uid, uid);
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.0.0.9", port: 4321}));
            expectAirspy("a receiver set since");
            findChild(app, "radioPersistence").saved();
            expectAirspy("a squelch save");
            findChild(app, "monitorScreen").systemProfileSaved(uid);
            expectAirspy("a profile save");
            var wizard = findChild(app, "wizardScreen");
            wizard.openForEdit(row);
            wizard.nameText = "County edited";
            wizard.commit();
            compare(app.sessionSystem.name, "County edited", "the edit is the session's");
            expectAirspy("a wizard edit");
            recreate();
            compare(app.sessionSystem.uid, uid);
            expectAirspy("a recreation");
        }

        // R22: the accepted record is the receiver the app built, whatever the
        // engine's options say once the session runs (its configured Airspy
        // serial, another kind): a session taken up after a recreation too.
        function test_accepted_record_is_the_receiver_the_app_built() {
            var row = addSaved({sourceType: "airspy", airspy: {}});
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            testContext.setMetrics({optionsKnown: true, radioSource: {sourceType: "airspy"},
                airspy: {serial: airspyB, lna_gain: 11}});
            testContext.emitSessionInitialized();
            compare(app.sessionReceiver.kind, "airspy");
            compare(app.sessionReceiver.airspy.serial, undefined, "any Airspy, as the app built it");
            compare(prefs.acceptedStartReceiver.airspy.lna_gain, undefined);
            testContext.setMetrics({radioSource: {sourceType: "usb"}});
            compare(app.sessionReceiver.kind, "airspy");
            recreate();
            compare(app.sessionReceiver.kind, "airspy", "taken up after a recreation");
            compare(app.sessionSystem.sourceType, "airspy");
        }

        // Gate r4 K9: a case-only edit of the app Airspy's serial names the
        // same Airspy, so a start waiting on USB access for it keeps waiting.
        function test_airspy_serial_case_edit_keeps_the_wait() {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No Airspy attached");
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "00000000000000ab"}}));
            app.startSystem(addSaved({}));
            verify(app.awaitingUsbAccess);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "00000000000000AB"}}));
            verify(app.awaitingUsbAccess, "the same Airspy: still waiting");
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "00000000000000CD"}}));
            verify(!app.awaitingUsbAccess, "another Airspy: dropped");
        }

        // After a recreation nothing names the attempt; Reconnect asks for the
        // receiver the running session's start was accepted with, by serial.
        function test_adopted_reconnect_asks_for_its_serial() {
            app.sessionReceiver = {kind: "usb", rtlSerial: "B", host: "", port: 0, airspy: {}};
            testContext.setReceiverHealth("lost", "usb");
            try {
                app.retrySource();
                compare(testContext.lastDeviceAccess().source, "usb");
                compare(testContext.lastDeviceAccess().serial, "B");
            } finally {
                testContext.setReceiverHealth("ok", "");
                app.sessionReceiver = ({});
            }
        }

        // Issue #903: a talkgroup list saved from an overridden session
        // attaches to its system, by the tuning stored with it.
        function test_talkgroup_save_attaches_on_an_app_receiver() {
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.0.0.9", port: 4321}));
            var row = addSaved({});
            app.startSystem(row);
            testContext.setLifecyclePhase(2);
            compare(app.sessionSystem.sourceType, "rtltcp");
            verify(savedSystems.groupListAttachable(savedSystems.get(row).uid, app.sessionTuning),
                   "the list attaches to the system the session runs");
        }

        // ---- A receiver change while a start waits on USB access ----

        function test_receiver_change_drops_a_usb_wait_data() {
            return [
                {tag: "overridden, another receiver", from: {kind: "usb", rtlSerial: "C"},
                    to: {kind: "airspy", airspy: {}}},
                {tag: "As saved to one set", from: {kind: ""}, to: {kind: "usb", rtlSerial: "C"}}
            ];
        }
        function test_receiver_change_drops_a_usb_wait(data) {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No RTL-SDR attached");
            verify(prefs.setAppReceiver(data.from));
            app.startSystem(addSaved({}));
            verify(app.awaitingUsbAccess, "the start waits");
            verify(prefs.setAppReceiver(data.to));
            verify(!app.awaitingUsbAccess, "the wait is dropped");
            compare(app.pendingStart, null);
            testContext.setLocalDeviceRecord("usb", false, "usb");
            testContext.setLocalDeviceSerial("C");
            testContext.setDongleStatus(true, 0, "Ready");
            compare(decoderHost.sessionState, 0, "a late grant starts nothing");
        }

        // A change of the stored receiver that leaves the waiting start on the
        // receiver it asked for keeps the wait: another kind's fields than the
        // app dongle's (its RTL-TCP server), as a restore or another editor
        // leaves them. A change that moves it drops the wait (above).
        function test_receiver_change_keeps_a_wait_on_the_same_receiver() {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No RTL-SDR attached");
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: "C"}));
            app.startSystem(addSaved({}));
            verify(app.awaitingUsbAccess);
            compare(testContext.lastDeviceAccess().serial, "C");
            testContext.storeAppReceiverField("host", "10.0.0.77");
            compare(prefs.appReceiver.host, "10.0.0.77", "the stored receiver changed");
            app.dropStartOnOtherReceiver();
            verify(app.awaitingUsbAccess, "still waiting");
            verify(app.pendingStart !== null);
            // And one that moves it, through the same check: dropped.
            testContext.storeAppReceiverField("rtlSerial", "D");
            app.dropStartOnOtherReceiver();
            verify(!app.awaitingUsbAccess, "another dongle: dropped");
        }

        // Gate r5z: an Airspy is compared by the settings it runs with, defaults filled as the start fills them: the
        // same receiver saved again with a default spelled out (sample_rate "0") or the serial in lower case keeps the
        // wait; another gain mode moves it.
        function test_equivalent_airspy_keeps_a_wait() {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No receiver attached");
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "00000000000000AB"}}));
            app.startSystem(addSaved({}));
            verify(app.awaitingUsbAccess);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "00000000000000ab", sample_rate: "0",
                gain_mode: "sensitivity"}}));
            app.dropStartOnOtherReceiver();
            verify(app.awaitingUsbAccess, "the same receiver: still waiting");
            verify(app.pendingStart !== null);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "00000000000000AB", gain_mode: "linearity"}}));
            app.dropStartOnOtherReceiver();
            verify(!app.awaitingUsbAccess, "another gain mode: dropped");
        }

        // ---- Edit source: where the failure card mends the attempt ----

        // Start @p saved on a desktop host, then fail it as @p kind would.
        function failRun(saved, kind, text) {
            app.startSystem(addSaved(saved));
            compare(decoderHost.sessionState, 1);
            testContext.setLifecycleFailureKind(kind);
            testContext.setLifecycleFailure(text);
            testContext.setLifecyclePhase(4);
            tryCompare(app, "showFailure", true);
        }
        function test_edit_source_route_data() {
            var rtltcp = {kind: "rtltcp", host: "nowhere.invalid", port: 1234};
            var usb = {kind: "usb", rtlSerial: "C"};
            return [
                {tag: "host not found on an app RTL-TCP", receiver: rtltcp, run: 3, repair: "receiver"},
                {tag: "network not opened on an app RTL-TCP", receiver: rtltcp, run: 4, repair: "receiver"},
                {tag: "network not opened on TCP audio", saved: {sourceType: "tcp", host: "10.0.0.2", port: 7355},
                    receiver: rtltcp, run: 4, repair: "item"},
                {tag: "receiver not opened on an app dongle", receiver: usb, run: 7, repair: "receiver"},
                {tag: "receiver not opened As saved", run: 7, repair: "item"},
                {tag: "serial not found on an app dongle", receiver: usb, run: 13, repair: "receiver"},
                {tag: "serial not found As saved", saved: {rtlSerial: "C"}, run: 13, repair: "item"},
                {tag: "the app's arguments", receiver: usb, extras: "-r capture.bin", repair: "appExtras"},
                // Issue #1044 (B3): the app's own arguments are mended in Settings As saved too.
                {tag: "the app's arguments As saved", extras: "--", repair: "appExtras"},
                {tag: "the system's bandwidth", receiver: {kind: "airspy", airspy: {}},
                    saved: {decodeFlag: "-fT", bandwidthKhz: 48}, repair: "item"}
            ];
        }
        function test_edit_source_route(data) {
            if (data.receiver)
                verify(prefs.setAppReceiver(data.receiver));
            prefs.extraArgs = data.extras || "";
            try {
                if (data.run)
                    failRun(data.saved || {}, data.run, "The receiver failed");
                else
                    app.startSystem(addSaved(data.saved || {}));
                verify(app.showFailure, "the card is up");
                compare(app.failureRepair(), data.repair);
                app.editFailedSource();
                var settings = findChild(app, "idleSettingsScreen");
                var sheet = findChild(settings, "appReceiverSheet");
                if (data.repair === "item") {
                    verify(app.wizardOpen, "the system's own editor");
                    verify(!sheet.visible);
                } else {
                    verify(!app.wizardOpen);
                    compare(app.currentTab, 2, "Settings");
                }
                if (data.repair === "receiver") {
                    tryCompare(sheet, "visible", true, 5000, "the Receiver sheet opens");
                    compare(sheet.kind, data.receiver.kind, "on the receiver set");
                } else if (data.repair === "appExtras") {
                    var extras = findChild(settings, "settingsExtraArgs");
                    tryVerify(function () { return extras.input.activeFocus; }, 5000, "Extra decoder arguments take the focus");
                    verify(!sheet.visible);
                }
            } finally {
                prefs.extraArgs = "";
            }
        }

        // ---- Explore and the app receiver (R4#8) ----

        function test_explore_card_starts_on_the_app_receiver_without_its_setup() {
            prefs.exploreSourceType = "rtltcp";
            prefs.exploreHost = "10.1.1.1";
            prefs.explorePort = 1234;
            prefs.exploreFreqMhz = "";
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: "C"}));
            var home = findChild(app, "homeScreen");
            home.showSection("explore");
            var card = findChild(home, "exploreCard");
            tryCompare(findChild(home, "exploreStart"), "visible", true);
            verify(!card.configured, "no frequency: the tap asks");
            compare(findChild(home, "exploreStart").Accessible.name, "Explore the band, set up a radio to tune around and find what is on the air");
            home.explore();
            verify(app.exploreSetupOpen, "the setup asks where to start");
            findChild(app, "exploreSetupScreen").start("usb", "", 1234, "851.0125");
            compare(decoderHost.sessionState, 1);
            compare(receiverOf(testContext.lastStartArgs()).rtlSerial, "C", "on the app receiver");
            compare(prefs.exploreFreqMhz, "851.0125", "the frequency is remembered");
            compare(prefs.exploreSourceType, "rtltcp", "Explore's own radio is not");
            compare(prefs.exploreHost, "10.1.1.1");
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            // The second start: no setup.
            verify(card.configured);
            compare(card.sourceLabel, "USB dongle", "the card names the receiver it starts on");
            compare(findChild(home, "exploreStart").Accessible.name, "Explore the band, start on USB dongle from 851.0125 MHz");
            listenPins.pin("explore", "");
            try {
                compare(listenPins.entries.filter(function (entry) { return entry.kind === "explore"; })[0].accessibleName,
                        "Start Explore", "its pin says the same");
                app.startPin("explore", "");
                verify(!app.exploreSetupOpen, "the pin starts without the setup");
                compare(decoderHost.sessionState, 1);
                compare(receiverOf(testContext.lastStartArgs()).rtlSerial, "C");
                decoderHost.stop();
                tryCompare(decoderHost, "sessionState", 0);
            } finally {
                listenPins.unpin("explore", "");
            }
            // As saved again: Explore's own radio, kept all along.
            verify(prefs.setAppReceiver({kind: ""}));
            compare(card.sourceLabel, "RTL-TCP");
            home.explore();
            compare(decoderHost.sessionState, 1);
            var receiver = receiverOf(testContext.lastStartArgs());
            compare(receiver.kind, "rtltcp");
            compare(receiver.host, "10.1.1.1");
            prefs.exploreHost = "";
        }

        // D4: while an app receiver is set, Explore and Signal search do not
        // follow the attached kind: an Explore here keeps its detection's RTL
        // gain for an RTL-family app receiver, and the search opens on the
        // radio it remembers, though only an Airspy is plugged in.
        function test_attached_kind_is_not_followed_while_a_receiver_is_set() {
            testContext.setAttachedDeviceSource("airspy");
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.0.0.9", port: 4321}));
            app.pendingRestart = {kind: "explore", remember: false,
                system: {name: "Exploring", sourceType: "usb", freqMhz: "463.5521", decodeFlag: "-fA", gainDb: 21, trunking: false}};
            app.finishPendingRestart();
            compare(decoderHost.sessionState, 1);
            compare(app.sessionSystem.sourceType, "rtltcp");
            compare(app.sessionSystem.gainDb, 21, "the detection's gain, not an Airspy's");
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            prefs.searchSourceType = "usb";
            try {
                app.openSignalSearch();
                compare(findChild(app, "signalSearchScreen").sourceType, "usb", "the radio the search remembers");
            } finally {
                app.signalSearchOpen = false;
                prefs.searchSourceType = "";
            }
        }

        // Design 9: while an app receiver is set, a card's source line names
        // no receiver of its own; the receiver line, on a shared title, says
        // what it was saved on (UI_QT_SAVED_SYSTEM_CARDS).
        function test_card_source_line_while_a_receiver_is_set() {
            var row = {sourceType: "rtltcp", freqMhz: "851.5", decodeFlag: "-fp", trunking: false};
            verify(Util.systemMeta(row, false).indexOf("RTL-TCP") >= 0, "As saved, the server it starts on");
            verify(Util.systemMeta(row, true).indexOf("RTL-TCP") < 0, "not the receiver it starts on");
            var home = findChild(app, "homeScreen");
            verify(!home.appReceiverSet);
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: ""}));
            verify(home.appReceiverSet, "Home follows the receiver");
            verify(prefs.setAppReceiver({kind: ""}));
            verify(!home.appReceiverSet);
        }

        // ---- Identity stays on the stored rows (D6) ----

        // One system saved on two receivers is one card (its system), and
        // an app receiver running every site changes nothing of it: the
        // receivers the sites were saved on stay theirs, two of them; a
        // pinned site starts that site, on the app receiver.
        function test_identity_stays_on_the_stored_rows() {
            var usb = addSaved({name: "Metro", rrSid: 9, rrSiteId: 90});
            var tcp = addSaved({name: "Metro", sourceType: "rtltcp", host: "10.0.0.5", port: 1234, rrSid: 9, rrSiteId: 90});
            var other = addSaved({name: "Metro", sourceType: "rtltcp", host: "10.0.0.5", port: 1234, rrSid: 9, rrSiteId: 91});
            tryCompare(savedSystemCards, "totalCount", 1);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
            wait(0);
            compare(savedSystemCards.totalCount, 1, "still one card: the system");
            compare(savedSystems.siblingRows(tcp).length, 3, "every receiver's sites in one group");
            verify(savedSystems.receiverIdentity(usb) !== savedSystems.receiverIdentity(tcp), "each keeps its saved receiver");
            compare(savedSystems.receiverIdentity(tcp), savedSystems.receiverIdentity(other));
            var uid = savedSystems.get(other).uid;
            listenPins.pin("site", uid);
            try {
                app.startPin("site", uid);
                compare(decoderHost.sessionState, 1);
                compare(app.sessionSystem.uid, uid, "the pinned site");
                compare(receiverOf(testContext.lastStartArgs()).kind, "airspy", "on the app receiver");
            } finally {
                listenPins.unpin("site", uid);
            }
        }

        // ---- D7/A11: the app receiver from Listen ----

        function receiverRow() {
            var row = findChild(app, "listenReceiverRow");
            verify(row !== null);
            return row;
        }
        // Taps the Receiver row; the choices it opens.
        function openChoices() {
            receiverRow().activate();
            var choices = findChild(app, "listenReceiverChoices");
            verify(choices.visible, "the choices open");
            return choices;
        }
        function choose(choices, index) {
            var button = findChild(choices, "listenReceiverChoice" + index);
            verify(button !== null && button.visible);
            button.clicked();
        }

        // The row shows the receiver of the next start on every Listen tab, in Settings' words.
        function test_listen_receiver_row_on_every_tab() {
            var home = findChild(app, "homeScreen");
            for (var tab of ["systems", "scanLists", "explore"]) {
                home.showSection(tab);
                verify(receiverRow().visible, tab);
            }
            home.showSection("systems");
            compare(receiverRow().title, "Receiver · next start");
            compare(receiverRow().subtitle, "As saved");
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: ""}));
            compare(receiverRow().subtitle, "RTL-SDR · any available dongle");
            compare(receiverRow().subtitleColor, Ui.Theme.textSecondary);
        }

        // A kind whose stored fields make a complete choice is stored at once, its fields and the shared bias tee as
        // they were; the choice in force is checked, and while either overlay is open nothing auto-starts.
        function test_listen_receiver_stores_a_complete_kind() {
            prefs.biasTee = true;
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: airspyA}}));
            verify(prefs.setAppReceiver({kind: ""}));
            var choices = openChoices();
            verify(uiController.autoStartBlocked, "no auto-start while the choices are open");
            compare(choices.accessibleName, "Receiver · next start");
            compare(choices.choices, ["As saved", "RTL-SDR · any available dongle", "RTL-TCP · set up a server",
                                      "Airspy · " + airspyA]);
            compare(choices.currentIndex, 0, "As saved checked");
            verify(findChild(choices, "listenReceiverChoice0").checked);
            choose(choices, 3);
            verify(!choices.visible);
            verify(!findChild(app, "listenReceiverSheet").visible, "complete: no sheet");
            compare(prefs.appReceiver.kind, "airspy");
            compare(prefs.appReceiver.airspy.serial, airspyA, "its stored settings");
            verify(prefs.biasTee, "the shared bias tee as it was");
            compare(receiverRow().subtitle, "Airspy · " + airspyA);
            choices = openChoices();
            compare(choices.currentIndex, 3);
            choose(choices, 1);
            compare(prefs.appReceiver.kind, "usb");
            choices = openChoices();
            choose(choices, 0);
            compare(prefs.appReceiver.kind, "", "back to As saved");
            prefs.biasTee = false;
        }

        // An Airspy with nothing stored is any Airspy: complete, stored at once.
        function test_listen_receiver_default_airspy() {
            var choices = openChoices();
            compare(choices.choices[3], "Airspy · any available");
            choose(choices, 3);
            compare(prefs.appReceiver.kind, "airspy");
            verify(!findChild(app, "listenReceiverSheet").visible);
        }

        // RTL-TCP with no server yet opens the Receiver sheet on it, nothing stored; its Cancel leaves nothing to
        // discard (the kind is part of its baseline) and the focus goes back to the row.
        function test_listen_receiver_incomplete_kind_opens_the_sheet() {
            receiverRow().forceActiveFocus();
            var choices = openChoices();
            verify(uiController.autoStartBlocked);
            choose(choices, 2);
            var sheet = findChild(app, "listenReceiverSheet");
            verify(sheet.visible, "the sheet opens on the kind");
            verify(uiController.autoStartBlocked, "and nothing auto-starts while it is open");
            compare(sheet.kind, "rtltcp");
            verify(!sheet.siteMode);
            compare(prefs.appReceiver.kind, "", "nothing stored");
            sheet.requestClose();
            verify(!sheet.visible, "Cancel asks nothing: the kind was where it opened");
            compare(prefs.appReceiver.kind, "");
            tryVerify(function () { return receiverRow().activeFocus; }, 1000, "the focus is back on the row");

            choices = openChoices();
            choose(choices, 2);
            findChild(sheet, "appReceiverHost").text = "192.0.2.10";
            findChild(sheet, "appReceiverSave").clicked();
            verify(!sheet.visible);
            compare(prefs.appReceiver.kind, "rtltcp");
            compare(receiverRow().subtitle, "RTL-TCP · 192.0.2.10:1234");
            choices = openChoices();
            compare(choices.choices[2], "RTL-TCP · 192.0.2.10:1234");
            choices.visible = false;
        }

        // A damaged stored choice has no kind checked; any kind opens the sheet that repairs it.
        function test_listen_receiver_damaged_choice() {
            testContext.storeAppReceiverField("kind", "soapy");
            compare(prefs.appReceiver.damaged, true);
            var home = findChild(app, "homeScreen");
            home.showSection("explore");
            home.showSection("systems");
            var choices = openChoices();
            compare(choices.currentIndex, -1, "nothing checked");
            verify(!findChild(choices, "listenReceiverChoice1").checkable);
            choose(choices, 1);
            var sheet = findChild(app, "listenReceiverSheet");
            verify(sheet.visible);
            compare(sheet.kind, "usb");
            verify(findChild(sheet, "appReceiverDamagedNote").visible);
            findChild(sheet, "appReceiverSave").clicked();
            verify(!sheet.visible);
            compare(prefs.appReceiver.damaged, false);
            compare(prefs.appReceiver.kind, "usb");
        }

        // A write the settings file cannot take keeps the old choice and says so, in the sheet's words.
        function test_listen_receiver_failed_write() {
            var file = testContext.settingsFile();
            verify(testContext.blockPath(file, true), "could not block the settings");
            try {
                choose(openChoices(), 1);
                compare(prefs.appReceiver.kind, "", "the old choice");
                var line = findChild(app, "listenReceiverError");
                verify(line.visible);
                compare(line.text, "Could not save the receiver. Check the fields and try again.");
            } finally {
                verify(testContext.blockPath(file, false), "could not unblock the settings");
            }
            choose(openChoices(), 1);
            compare(prefs.appReceiver.kind, "usb");
            verify(!findChild(app, "listenReceiverError").visible, "a saved choice clears the line");
        }

        // Cancel and an outside tap change nothing.
        function test_listen_receiver_cancel() {
            var choices = openChoices();
            choices.requestDismiss();
            verify(!choices.visible);
            compare(prefs.appReceiver.kind, "");
            verify(!findChild(app, "listenReceiverSheet").visible);
        }

        // Design 5 kept: a choice made here drops a start waiting on USB access that it moves to another receiver.
        function test_listen_receiver_drops_a_usb_wait() {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No RTL-SDR attached");
            app.startSystem(addSaved({}));
            verify(app.awaitingUsbAccess, "the start waits");
            app.currentTab = 0;
            choose(openChoices(), 3);
            compare(prefs.appReceiver.kind, "airspy");
            verify(!app.awaitingUsbAccess, "the wait is dropped");
            compare(app.pendingStart, null);
        }

        // Every overlay Listen owns, and the site chooser it opens with what that owns: opened while a start waits
        // on USB access, each closes, its target dropped, when the granted start hides Listen. None comes back after
        // the session over rows that changed meanwhile (a Remove that names one copy of a site and deletes another, an
        // Edit of a site the card no longer plays, receiver choices the store no longer holds).
        function test_listen_overlays_close_with_listen_data() {
            return [
                {tag: "Add a system", name: "addSystemMenu"},
                {tag: "a card's More", name: "savedSystemManageSheet", draft: "systemUid"},
                {tag: "a scan list's More", name: "scanListManageSheet"},
                {tag: "Explore's More", name: "exploreManageSheet"},
                {tag: "Signal search's More", name: "signalSearchManageSheet"},
                {tag: "the receiver choices", name: "listenReceiverChoices"},
                {tag: "a site's Receiver sheet", name: "listenReceiverSheet", draft: "siteUid"},
                {tag: "Sort", name: "systemsSortSheet"},
                {tag: "Pinned", name: "pinnedSheet"},
                {tag: "Scan with other lists", name: "scanTogetherSheet"},
                {tag: "Remove a scan list", name: "removeScanListConfirm"},
                {tag: "a scan list removal failure", name: "scanListRemovalError"},
                {tag: "Remove a site", name: "removeSystemConfirm", draft: "systemUid"},
                {tag: "a site removal failure", name: "systemRemovalError"},
                {tag: "a recent call", name: "homeRecentDetailSheet"},
                {tag: "the site chooser", name: "siteChooserSheet", chooser: true},
                {tag: "the chooser's Remove", name: "siteRemoveConfirm", chooser: true, draft: "siteUid"},
                {tag: "the chooser's Receiver sheet", name: "siteReceiverSheet", chooser: true, draft: "siteUid"}
            ];
        }
        function test_listen_overlays_close_with_listen(data) {
            useHost(true);
            testContext.setDongleStatus(false, 3, "No RTL-SDR attached");
            var row = addSaved({name: "Metro — North", siteName: "North", rrSid: 9, rrSiteId: 90});
            addSaved({name: "Metro — South", siteName: "South", rrSid: 9, rrSiteId: 91});
            var uid = savedSystems.get(row).uid;
            app.startSystem(row);
            verify(app.awaitingUsbAccess, "the start waits");
            app.currentTab = 0;
            var home = findChild(app, "homeScreen");
            var overlay = findChild(data.chooser ? app : home, data.name);
            verify(overlay !== null, data.name);
            if (data.chooser)
                app.openSiteChooser(row);
            if (data.name === "listenReceiverChoices")
                openChoices();
            else if (data.name === "systemsSortSheet")
                overlay.open("Sort", ["Name"], function () {}, 0);
            else if (data.name === "savedSystemManageSheet")
                overlay.openFor(row, "Metro", false, true, uid);
            else if (data.name === "removeSystemConfirm")
                overlay.openFor(row);
            else if (data.name === "listenReceiverSheet" || data.name === "siteReceiverSheet")
                overlay.openForSite(uid, null);
            else if (data.name === "siteRemoveConfirm")
                overlay.openFor(uid);
            else if (data.name === "homeRecentDetailSheet")
                overlay.open({});
            else if (data.name !== "siteChooserSheet")
                overlay.open();
            verify(overlay.visible, "it opens");
            if (data.draft)
                compare(overlay[data.draft], uid, "on the site");
            testContext.setLocalDeviceRecord("usb", false, "usb");
            testContext.setDongleStatus(true, 0, "Ready");
            verify(decoderHost.sessionState !== 0, "the granted start runs");
            tryVerify(function () { return !home.visible; }, 2000, "the session hides Listen");
            decoderHost.stop();
            tryCompare(decoderHost, "sessionState", 0);
            tryVerify(function () { return home.visible; }, 1000, "Listen is back");
            verify(!overlay.visible, "it did not come back with Listen");
            if (data.draft)
                compare(overlay[data.draft], "", "and its site is dropped");
            verify(!findChild(app, "siteChooserSheet").visible, "nor did the site chooser");
            compare(prefs.appReceiver.kind, "", "nothing chosen");
        }

        // A long server wraps in the row and in its choice, at the largest text, never cut.
        function test_listen_receiver_long_endpoint_large_text() {
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "receiver-in-the-garage.home.example.org", port: 61234}));
            app.width = 320;
            Ui.Theme.fontScale = 2.0;
            try {
                waitForRendering(receiverRow());
                var row = receiverRow();
                compare(row.subtitle, "RTL-TCP · receiver-in-the-garage.home.example.org:61234");
                var panel = findChild(app, "listenReceiverPanel");
                verify(panel.height >= row.height - 0.5, "the panel holds the row");
                verify(row.height >= Ui.Theme.minimumTouchSize);
                var choices = openChoices();
                var button = findChild(choices, "listenReceiverChoice2");
                waitForRendering(button);
                compare(button.text, "RTL-TCP · receiver-in-the-garage.home.example.org:61234");
                verify(button.height >= button.labelHeight, "the choice is as tall as its lines");
                choices.visible = false;
            } finally {
                app.width = 420;
                Ui.Theme.resetFontScale();
            }
        }

        // ---- A-B5: an avoided site is edited in its site list ----

        function test_avoided_site_edit_opens_its_site_list() {
            addSaved({name: "Site A", rrSid: 12, rrSiteId: 100});
            var avoided = addSaved({name: "Site B", rrSid: 12, rrSiteId: 101});
            verify(savedSystems.setAvoidSite(avoided, true));
            app.startSystem(avoided);
            compare(decoderHost.sessionState, 0, "an avoided site does not start");
            verify(app.startError.length > 0);
            app.editFailedSource();
            verify(!app.wizardOpen, "the wizard cannot clear an avoid");
            var chooser = findChild(app, "siteChooserSheet");
            verify(chooser.visible, "the site list, where the avoid is cleared");
            compare(chooser.groupUid, savedSystems.get(avoided).uid);
        }
    }
}
