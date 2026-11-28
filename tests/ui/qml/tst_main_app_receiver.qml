// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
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
            return sessionArgs.receiverOfArgs(args);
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
