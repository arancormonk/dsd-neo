// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Leaving Signal search for a detection: Explore here or a saved system it
// matched, from every decoder state, and a failed search retried as a search.
Item {
    width: 420
    height: 900
    Loader {
        id: loader
        source: uiDir + "/Main.qml"
    }
    QtObject {
        id: searchStub
        property var status: ({phase: 0, owned: false, session: "0", hit: {}})
        property var sessionAvoids: []
        property var ranges: [{name: "Local UHF", startMHz: "450.000000", endMHz: "460.000000", enabled: true}]
        property var history: []
        property int historyWindow: 0
        readonly property int historyWindowMax: 1000
        property bool historyLoading: false
        readonly property int historyCount: history.length
        property var avoids: []
        property string error: ""
        property string storeMessage: ""
        property int arms: 0
        property int cancels: 0
        function control(action, session, hit) { return true; }
        function arm() { arms++; return ""; }
        // As SignalSearchModel::searchBandwidthKhz() reads the ranges: 72 kHz while an enabled NFM range identifies
        // TETRA (digital 10), else 48 kHz (issue #748).
        function openForm() { return undefined; }
        function searchBandwidthKhz() {
            return ranges.some(function (r) { return r.enabled && !r.am && r.digital === 10; }) ? 72 : 48;
        }
        function cancelArm() { cancels++; }
        function removeAvoid(frequency) {}
        function avoidFrequency(session, frequency) { return true; }
        function avoidPermanently(frequency) { return true; }
        // The shape SignalSearchModel::systemForHit() gives a detection without a recorded receiver: the source it is
        // handed, retuned to the detection with its mode and gain.
        // A detection that recorded its receiver ("inputSpec") gets that receiver's own settings instead: an RTL's
        // PPM, bias tee and tuner gain, an rtl_tcp server's endpoint too.
        // A receiver the app cannot open, or a confirmed protocol this build does not decode, gives only the reason
        // (issue #748 B18, B6). A confirmed TETRA detection, trunked or direct mode, decodes with -fT at 72 kHz; any
        // other at 48 kHz, on both branches, whatever the source's rate (issue #748).
        readonly property var flags: ({"TETRA": "-fT", "TETRA DMO": "-fT", "DMR": "-fs"})
        function systemForHit(hit, source) {
            var spec = hit.inputSpec || "";
            if (spec.indexOf("soapy") === 0)
                return {handoffRefusal: "Found on a SoapySDR receiver, which this app cannot open"};
            var flag = hit.confirmed ? flags[hit.protocol] : "-fA";
            if (!flag)
                return {handoffRefusal: "This version cannot decode " + hit.protocol};
            var found = {freqMhz: hit.freqMHz, decodeFlag: flag, gainDb: 21, trunking: false, searchUnresolved: false,
                bandwidthKhz: flag === "-fT" ? 72 : 48};
            if (spec.length) {
                var parts = spec.split(":");
                var heard = {sourceType: spec.indexOf("rtltcp") === 0 ? "rtltcp" : "usb", ppm: "3", biasTee: 1};
                if (heard.sourceType === "rtltcp") {
                    heard.host = parts[1];
                    heard.port = parseInt(parts[2], 10);
                }
                return Object.assign(heard, found);
            }
            return Object.assign({}, source, found);
        }
    }
    TestCase {
        name: "SignalSearchHandoff"
        when: windowShown
        readonly property var app: loader.item
        property bool originalOnboarding: false
        readonly property var detection: ({id: "42", session: "17", freqMHz: "463.552100", frequency: 463552100,
            power: -32.1, ended: false, confirmed: false, matches: []})
        function screen() {
            return findChild(app, "signalSearchScreen");
        }
        function init() {
            verify(app !== null);
            testContext.useLifecycleHost(true);
            testContext.setLifecycleFailure("");
            testContext.setLifecyclePhase(0);
            testContext.setDelayedStop(false);
            originalOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            prefs.exploreSourceType = "usb";
            prefs.exploreHost = "";
            prefs.explorePort = 1234;
            prefs.exploreFreqMhz = "851.0125";
            prefs.searchSourceType = "rtltcp";
            prefs.searchHost = "10.0.0.7";
            prefs.searchPort = 1234;
            app.currentTab = 0;
            app.dismissedFailure = "";
            app.startError = "";
            searchStub.arms = 0;
            searchStub.cancels = 0;
            searchStub.status = {phase: 0, owned: false, session: "0", hit: {}};
            screen().searchModel = searchStub;
            while (savedSystems.count)
                savedSystems.remove(0);
            app.requestActivate();
            tryCompare(app, "active", true);
        }
        function cleanup() {
            testContext.setAttachedDeviceSource("");
            app.exploreSetupOpen = false;
            app.exploreSetupBase = null;
            app.signalSearchOpen = false;
            app.pendingStart = null;
            app.awaitingUsbAccess = false;
            app.cancelPendingRestart();
            app.attemptedSource = null;
            screen().searchModel = null;
            testContext.setDongleStatus(false, 0, "");
            testContext.setDelayedStop(false);
            testContext.setLifecyclePhase(0);
            testContext.setLifecycleFailure("");
            while (savedSystems.count)
                savedSystems.remove(0);
            prefs.exploreSourceType = "";
            prefs.exploreFreqMhz = "";
            prefs.searchSourceType = "";
            prefs.searchHost = "";
            prefs.onboardingDone = originalOnboarding;
            testContext.useLifecycleHost(false);
        }
        // Start a search from Home's entry on the remembered rtl_tcp server.
        function startSearch() {
            findChild(app, "homeScreen").signalSearch();
            verify(app.signalSearchOpen);
            wait(0);
            findChild(screen(), "searchStartPause").activate();
            compare(decoderHost.sessionState, 1);
            verify(app.sessionSystem && app.sessionSystem.signalSearch);
        }
        // Bring the decoder to @p state with the search screen open over it.
        function enterState(state) {
            if (state === 0) {
                findChild(app, "homeScreen").signalSearch();
                verify(app.signalSearchOpen);
                return;
            }
            startSearch();
            searchStub.status = {phase: 4, owned: true, session: "17", hit: detection};
            if (state === 3) {
                testContext.setLifecyclePhase(2);
                testContext.setDelayedStop(true);
                decoderHost.stop();
            } else if (state !== 1) {
                testContext.setLifecyclePhase(state);
            }
            compare(decoderHost.sessionState, state);
            app.signalSearchOpen = true;
        }
        function activateMenuItem(name) {
            var menu = findChild(screen(), "searchDetectionMenu");
            verify(menu.visible, "the detection's menu is open");
            var item = findChild(menu, name);
            verify(item !== null && item.visible && item.enabled, name);
            item.activate();
            verify(!menu.visible);
        }

        // Retrying a failed Signal search start runs the search again, from its
        // screen and with its ranges armed, never a plain Explore session.
        function test_retry_of_a_failed_search_is_a_search() {
            startSearch();
            testContext.setLifecycleFailure("rtl_tcp: connection refused");
            testContext.setLifecyclePhase(4);
            screen().requestClose();
            verify(!app.signalSearchOpen);
            var arms = searchStub.arms;
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            verify(app.sessionSystem.signalSearch, "the retry is a search, not Explore");
            verify(app.signalSearchOpen, "it runs on its own screen");
            compare(searchStub.arms, arms + 1, "its ranges are armed again");
            compare(app.sessionSystem.sourceType, "rtltcp");
            compare(app.sessionSystem.host, "10.0.0.7");
            verify(!app.exploring);
        }
        // Issue #924 (design 10, 5): a search on an app receiver runs on it and
        // leaves the receiver the search remembers alone; a Retry once
        // Receiver is As saved again starts the search on that remembered one.
        function test_retry_after_the_app_receiver_is_cleared_reseeds_the_search() {
            testContext.setUsbBrokered(false);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "00000000000000AB"}}));
            try {
                startSearch();
                compare(app.sessionSystem.sourceType, "airspy", "the search runs on the app receiver");
                compare(app.sessionSystem.airspy.serial, "00000000000000AB");
                compare(prefs.searchSourceType, "rtltcp", "what the search remembers is kept");
                compare(prefs.searchHost, "10.0.0.7");
                testContext.setLifecycleFailure("Airspy: device not found");
                testContext.setLifecyclePhase(4);
                screen().requestClose();
                verify(prefs.setAppReceiver({kind: ""}));
                app.retrySource();
                tryCompare(decoderHost, "sessionState", 1);
                verify(app.sessionSystem.signalSearch, "the retry is a search");
                compare(app.sessionSystem.sourceType, "rtltcp", "on the receiver it remembers");
                compare(app.sessionSystem.host, "10.0.0.7");
            } finally {
                prefs.setAppReceiver({kind: ""});
                testContext.clearAppReceiver();
            }
        }
        // Issue #924 (R3#9): Explore here is retried on the detection as it was
        // found: on the app receiver while one is set, and once it is As saved
        // again on the detection's own receiver, which became no other on the way.
        function test_retry_of_explore_here_after_a_receiver_change() {
            testContext.setUsbBrokered(false);
            enterState(0);
            screen().exploreDetection(Object.assign({}, detection, {inputSpec: "rtl:0"}));
            compare(decoderHost.sessionState, 1);
            compare(app.sessionSystem.sourceType, "usb");
            var found = Object.assign({}, app.attemptedSource.input);
            testContext.setLifecyclePhase(4);
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.0.0.9", port: 4321}));
            try {
                app.retrySource();
                tryCompare(decoderHost, "sessionState", 1);
                var receiver = testContext.receiverOfArgs(testContext.lastStartArgs());
                compare(receiver.kind, "rtltcp", "the retry runs on the app receiver");
                compare(receiver.host, "10.0.0.9");
                compare(app.sessionSystem.freqMhz, "463.552100", "at the detection's frequency");
                compare(JSON.stringify(app.attemptedSource.input), JSON.stringify(found), "the attempt is still the hit");
                verify(app.attemptedSource.remember === false);
                testContext.setLifecyclePhase(4);
                verify(prefs.setAppReceiver({kind: ""}));
                app.retrySource();
                tryCompare(decoderHost, "sessionState", 1);
                compare(testContext.receiverOfArgs(testContext.lastStartArgs()).kind, "usb", "As saved, the hit's own");
                compare(app.sessionSystem.gainDb, 21, "with the hit's own gain");
                testContext.setLifecyclePhase(2);
                app.lastExploreFreqMhz = "463.600000";
                decoderHost.stop();
                compare(prefs.exploreFreqMhz, "851.0125", "never where Explore resumes");
            } finally {
                prefs.setAppReceiver({kind: ""});
                testContext.clearAppReceiver();
            }
        }
        // Issue #924: on an Airspy app receiver a search whose enabled
        // ranges reach below 24 MHz is refused before it starts, though the
        // search's own frequency is in range: the builder takes the ranges
        // from the published search model. A switched-off range is not
        // checked.
        function test_airspy_receiver_refuses_a_range_it_cannot_tune() {
            var ranges = searchStub.ranges;
            testContext.setSignalSearchModel(searchStub);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
            try {
                var low = Object.assign({}, ranges[0], {name: "Low", startMHz: "10.000000", endMHz: "30.000000"});
                searchStub.ranges = [ranges[0], low];
                findChild(app, "homeScreen").signalSearch();
                verify(app.signalSearchOpen);
                wait(0);
                findChild(screen(), "searchStartPause").activate();
                compare(decoderHost.sessionState, 0, "the search is refused");
                verify(app.startError.length > 0, "with a reason");
                searchStub.ranges = [ranges[0], Object.assign({}, low, {enabled: false})];
                findChild(screen(), "searchStartPause").activate();
                compare(decoderHost.sessionState, 1, "a switched-off range is not checked");
            } finally {
                searchStub.ranges = ranges;
                testContext.setSignalSearchModel(null);
                testContext.clearAppReceiver();
            }
        }
        // Gate r5m: a search waiting for its Airspy is checked, when access
        // comes, on the ranges it armed, not on ranges edited meanwhile.
        function test_usb_wait_checks_the_armed_ranges() {
            var ranges = searchStub.ranges;
            testContext.setSignalSearchModel(searchStub);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
            testContext.setDongleStatus(false, 3, "No receiver attached");
            try {
                findChild(app, "homeScreen").signalSearch();
                wait(0);
                findChild(screen(), "searchStartPause").activate();
                verify(app.awaitingUsbAccess && app.pendingStart.signalSearch);
                searchStub.ranges = [ranges[0], Object.assign({}, ranges[0], {name: "Low", startMHz: "10.000000",
                    endMHz: "30.000000"})];
                testContext.setLocalDeviceRecord("airspy", false, "airspy");
                testContext.setDongleStatus(true, 0, "Ready");
                compare(app.startError, "");
                compare(decoderHost.sessionState, 1, "the armed ranges start");
            } finally {
                searchStub.ranges = ranges;
                testContext.setSignalSearchModel(null);
                testContext.clearAppReceiver();
            }
        }
        // Issue #748: a search starts at 72 kHz while an enabled range
        // identifies TETRA and at 48 kHz otherwise, never at the app's
        // default bandwidth; a retry follows the ranges as they are then.
        function test_search_rate_follows_its_ranges() {
            var ranges = searchStub.ranges;
            var bandwidth = prefs.bandwidthKhz;
            prefs.bandwidthKhz = 96;
            var cases = [{ranges: ranges, khz: 48},
                {ranges: [Object.assign({}, ranges[0], {digital: 3}), Object.assign({}, ranges[0], {name: "TETRA", digital: 10})], khz: 72},
                {ranges: [Object.assign({}, ranges[0], {digital: 3}), Object.assign({}, ranges[0], {name: "TETRA", digital: 10, enabled: false})], khz: 48}];
            try {
                for (var c of cases) {
                    searchStub.ranges = c.ranges;
                    // Each start is a retry of the failed one before it, as the
                    // screen's Start is: both arm the ranges as they are then.
                    if (decoderHost.sessionState === 0) {
                        startSearch();
                    } else {
                        testContext.setLifecycleFailure("rtl_tcp: connection refused");
                        testContext.setLifecyclePhase(4);
                        screen().requestClose();
                        app.retrySource();
                        tryCompare(decoderHost, "sessionState", 1);
                    }
                    verify(app.sessionSystem.signalSearch);
                    compare(app.sessionSystem.bandwidthKhz, c.khz, JSON.stringify(c.ranges));
                }
            } finally {
                searchStub.ranges = ranges;
                prefs.bandwidthKhz = bandwidth;
            }
        }
        // Editing a failed search opens Signal search, not Explore setup.
        function test_edit_of_a_failed_search_opens_the_search() {
            startSearch();
            testContext.setLifecyclePhase(4);
            screen().requestClose();
            verify(!app.signalSearchOpen);
            app.editFailedSource();
            verify(app.signalSearchOpen);
            verify(!app.exploreSetupOpen);
            compare(screen().sourceType, "rtltcp");
            compare(screen().host, "10.0.0.7");
        }

        // Explore here from every decoder state: the search's start is
        // abandoned, its screen closes, and Explore starts on the detection once
        // the decoder is idle.
        function test_explore_here_from_every_state_data() {
            return [{tag: "idle", state: 0}, {tag: "starting", state: 1}, {tag: "running", state: 2},
                {tag: "stopping", state: 3}, {tag: "failed", state: 4}];
        }
        function test_explore_here_from_every_state(data) {
            enterState(data.state);
            var cancels = searchStub.cancels;
            var stops = decoderHost.stopCalls();
            screen().exploreDetection(detection);
            verify(searchStub.cancels > cancels, "the search's arm is cancelled");
            if (data.state === 3) {
                compare(decoderHost.stopCalls(), stops, "a stop already under way is not repeated");
                verify(app.pendingRestart !== null);
                testContext.setDelayedStop(false);
                testContext.setLifecyclePhase(0);
            } else {
                compare(decoderHost.stopCalls(), stops + (data.state === 0 ? 0 : 1));
            }
            tryCompare(decoderHost, "sessionState", 1);
            verify(!app.signalSearchOpen, "the search screen gave way to the new session");
            verify(!app.leavingSearch);
            compare(app.sessionSystem.name, "Exploring");
            compare(app.sessionSystem.freqMhz, "463.552100");
            compare(app.sessionSystem.decodeFlag, "-fA");
            compare(app.sessionSystem.gainDb, 21);
            verify(!app.sessionSystem.signalSearch, "Explore here is no search");
            verify(!app.sessionSystem.trunking);
            verify(app.exploring);
            compare(app.pendingRestart, null);
            // Tuned elsewhere, then stopped: Explore's remembered frequency stays.
            testContext.setLifecyclePhase(2);
            app.lastExploreFreqMhz = "463.600000";
            decoderHost.stop();
            verify(!app.monitorMode);
            compare(prefs.exploreFreqMhz, "851.0125", "Explore here never rewrites where Explore resumes");
            // An ordinary Explore session still remembers where it got to.
            prefs.exploreSourceType = "rtltcp";
            prefs.exploreHost = "127.0.0.1";
            app.startExploring();
            compare(decoderHost.sessionState, 1);
            testContext.setLifecyclePhase(2);
            app.lastExploreFreqMhz = "852.000000";
            decoderHost.stop();
            compare(prefs.exploreFreqMhz, "852.000000");
        }
        // A failed Explore-here start is retried on the detection, still
        // without becoming where Explore resumes.
        function test_retry_of_a_failed_explore_here() {
            enterState(0);
            screen().exploreDetection(detection);
            compare(decoderHost.sessionState, 1);
            testContext.setLifecyclePhase(4);
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.name, "Exploring");
            compare(app.sessionSystem.freqMhz, "463.552100");
            verify(app.attemptedSource.remember === false);
            testContext.setLifecyclePhase(2);
            app.lastExploreFreqMhz = "463.600000";
            decoderHost.stop();
            compare(prefs.exploreFreqMhz, "851.0125");
        }
        // Retry and Edit resolve the receiver attached now, as every Explore
        // and Signal search entry does: a USB search that failed and an Airspy
        // in its place retries on the Airspy; an rtl_tcp search stays put.
        function test_retry_and_edit_of_a_failed_search_follow_the_attached_receiver_data() {
            return [{tag: "retry usb to airspy", remembered: "usb", edit: false, want: "airspy"},
                {tag: "edit usb to airspy", remembered: "usb", edit: true, want: "airspy"},
                {tag: "retry airspy to usb", remembered: "airspy", edit: false, want: "usb"},
                {tag: "retry rtl_tcp kept", remembered: "rtltcp", edit: false, want: "rtltcp"},
                {tag: "edit rtl_tcp kept", remembered: "rtltcp", edit: true, want: "rtltcp"}];
        }
        function test_retry_and_edit_of_a_failed_search_follow_the_attached_receiver(data) {
            testContext.setUsbBrokered(false);
            prefs.searchSourceType = data.remembered;
            startSearch();
            compare(app.sessionSystem.sourceType, data.remembered);
            testContext.setLifecyclePhase(4);
            screen().requestClose();
            testContext.setAttachedDeviceSource(data.remembered === "airspy" ? "usb" : "airspy");
            if (data.edit) {
                app.editFailedSource();
                verify(app.signalSearchOpen);
                compare(screen().sourceType, data.want);
            } else {
                app.retrySource();
                tryCompare(decoderHost, "sessionState", 1);
                verify(app.sessionSystem.signalSearch);
                compare(app.sessionSystem.sourceType, data.want);
            }
            if (data.want === "rtltcp")
                compare(data.edit ? screen().host : app.sessionSystem.host, "10.0.0.7");
        }
        // Explore here resolves the receiver attached now, idle or over a
        // running search: a detection heard on an RTL dongle, with only an
        // Airspy attached, starts on the Airspy with the detection's frequency
        // and mode but none of the RTL's own settings; an rtl_tcp detection
        // stays on its server with them.
        function test_explore_here_follows_the_attached_receiver_data() {
            return [{tag: "idle, rtl to airspy", state: 0, spec: "rtl:0", want: "airspy"},
                {tag: "running, rtl to airspy", state: 2, spec: "rtl:0", want: "airspy"},
                {tag: "idle, rtl_tcp kept", state: 0, spec: "rtltcp:10.0.0.8:1235", want: "rtltcp"},
                {tag: "running, rtl_tcp kept", state: 2, spec: "rtltcp:10.0.0.8:1235", want: "rtltcp"}];
        }
        function test_explore_here_follows_the_attached_receiver(data) {
            testContext.setUsbBrokered(false);
            enterState(data.state);
            testContext.setAttachedDeviceSource("airspy");
            screen().exploreDetection(Object.assign({}, detection, {inputSpec: data.spec}));
            if (data.state !== 0)
                testContext.setLifecyclePhase(0);
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.name, "Exploring");
            compare(app.sessionSystem.sourceType, data.want);
            compare(app.sessionSystem.freqMhz, "463.552100");
            compare(app.sessionSystem.decodeFlag, "-fA");
            verify(app.attemptedSource.remember === false);
            if (data.want === "airspy") {
                verify(app.sessionSystem.ppm === undefined, "no RTL PPM on an Airspy");
                verify(app.sessionSystem.biasTee === undefined, "no RTL bias tee on an Airspy");
                compare(app.sessionSystem.gainDb, -1);
            } else {
                compare(app.sessionSystem.host, "10.0.0.8");
                compare(app.sessionSystem.port, 1235);
                compare(app.sessionSystem.ppm, "3");
                compare(app.sessionSystem.biasTee, 1);
                compare(app.sessionSystem.gainDb, 21);
            }
            compare(prefs.exploreSourceType, "usb");
            compare(prefs.exploreFreqMhz, "851.0125");
        }
        // A failed Explore here retried after the receiver changed starts on
        // the one attached; an Airspy's own settings stay with the Airspy.
        function test_retry_of_a_failed_explore_here_follows_the_attached_receiver() {
            testContext.setUsbBrokered(false);
            enterState(0);
            screen().sourceType = "airspy";
            var airspyHere = Object.assign(app.exploreHereSystem(detection, app.exploreSystem("airspy", "", 0, detection.freqMHz)), {
                airspy: {serial: "00000000A1B2C3D4"}
            });
            app.leaveSearchFor({kind: "explore", system: airspyHere, remember: false});
            compare(decoderHost.sessionState, 1);
            compare(app.sessionSystem.sourceType, "airspy");
            compare(app.sessionSystem.airspy.serial, "00000000A1B2C3D4");
            testContext.setLifecyclePhase(4);
            testContext.setAttachedDeviceSource("usb");
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.sourceType, "usb");
            verify(app.sessionSystem.airspy === undefined, "an Airspy serial does not follow a dongle");
            compare(app.sessionSystem.freqMhz, "463.552100");
            verify(app.attemptedSource.remember === false);
            // Issue #924 (R3#9): the attempt is still the detection as it was
            // found, so with the Airspy back its own settings come back too.
            compare(app.attemptedSource.input.sourceType, "airspy");
            testContext.setLifecyclePhase(4);
            testContext.setAttachedDeviceSource("airspy");
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.sourceType, "airspy");
            compare(app.sessionSystem.airspy.serial, "00000000A1B2C3D4");
            // And the reverse: a USB attempt with only an Airspy attached.
            testContext.setLifecyclePhase(4);
            var usbHere = app.exploreHereSystem(detection, app.exploreSystem("usb", "", 0, detection.freqMHz));
            compare(usbHere.sourceType, "usb");
            app.leaveSearchFor({kind: "explore", system: usbHere, remember: false});
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.sourceType, "airspy");
            compare(app.sessionSystem.gainDb, -1);
            testContext.setLifecyclePhase(4);
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.sourceType, "airspy");
            compare(app.sessionSystem.gainDb, -1);
            testContext.setLifecyclePhase(2);
            decoderHost.stop();
            compare(prefs.exploreFreqMhz, "851.0125");
            compare(prefs.exploreSourceType, "usb");
        }
        // Edit on a failed Explore here opens Explore setup on that attempt:
        // its receiver (resolved against the one attached) and frequency, not
        // Explore's remembered answer. Its start is the attempt again, mode
        // and gain kept, and still never becomes where Explore resumes.
        function test_edit_of_a_failed_explore_here() {
            testContext.setUsbBrokered(false);
            prefs.exploreSourceType = "airspy";
            prefs.exploreFreqMhz = "851.0125";
            enterState(0);
            screen().sourceType = "rtltcp";
            screen().exploreDetection(detection);
            compare(decoderHost.sessionState, 1);
            testContext.setLifecyclePhase(4);
            testContext.setAttachedDeviceSource("usb");
            app.editFailedSource();
            verify(app.exploreSetupOpen);
            var setup = findChild(app, "exploreSetupScreen");
            compare(setup.sourceType, "rtltcp", "the attempt's receiver, not Explore's remembered Airspy");
            compare(setup.hostText, "10.0.0.7");
            compare(setup.freqText, "463.552100");
            testContext.setLifecyclePhase(0);
            setup.freqText = "463.600000";
            setup.submit();
            verify(!app.exploreSetupOpen);
            compare(decoderHost.sessionState, 1);
            compare(app.sessionSystem.sourceType, "rtltcp");
            compare(app.sessionSystem.host, "10.0.0.7");
            compare(app.sessionSystem.freqMhz, "463.600000");
            compare(app.sessionSystem.decodeFlag, "-fA");
            compare(app.sessionSystem.gainDb, 21);
            verify(app.attemptedSource.remember === false);
            compare(prefs.exploreSourceType, "airspy", "Explore's remembered answer is not rewritten");
            compare(prefs.exploreFreqMhz, "851.0125");
            testContext.setLifecyclePhase(2);
            app.lastExploreFreqMhz = "463.700000";
            decoderHost.stop();
            compare(prefs.exploreFreqMhz, "851.0125");
            // A USB attempt edited with only an Airspy attached opens on the Airspy.
            prefs.exploreSourceType = "usb";
            screen().sourceType = "usb";
            app.signalSearchOpen = true;
            screen().exploreDetection(detection);
            testContext.setLifecyclePhase(4);
            testContext.setAttachedDeviceSource("airspy");
            app.editFailedSource();
            compare(setup.sourceType, "airspy");
            // The ordinary Explore setup still edits the remembered answer.
            app.exploreSetupOpen = false;
            testContext.setAttachedDeviceSource("");
            app.openExploreSetup();
            compare(setup.sourceType, "usb");
            compare(setup.freqText, "851.0125");
            verify(app.exploreSetupBase === null);
        }
        // The same detection from its history row's menu.
        function test_explore_here_from_a_history_row() {
            searchStub.history = [detection];
            enterState(0);
            wait(0);
            var more = findChild(screen(), "searchHistoryActions");
            verify(more !== null && more.visible);
            compare(more.accessibleName, "Actions for 463.5521 MHz");
            more.activate();
            activateMenuItem("searchActionExplore");
            compare(decoderHost.sessionState, 1);
            compare(app.sessionSystem.name, "Exploring");
            searchStub.history = [];
        }
        // Issue #748 B18: a history row found on a SoapySDR receiver offers
        // neither Explore here nor Save as system, and a handoff asked for it
        // anyway starts nothing and opens no wizard: no USB RTL-SDR stands in.
        function test_unopenable_receiver_row_hands_off_nothing() {
            var soapy = Object.assign({}, detection, {inputSpec: "soapy:driver=rtlsdr",
                handoffRefusal: "Found on a SoapySDR receiver, which this app cannot open"});
            searchStub.history = [soapy];
            enterState(0);
            wait(0);
            findChild(screen(), "searchHistoryActions").activate();
            var menu = findChild(screen(), "searchDetectionMenu");
            verify(menu.visible);
            verify(!findChild(menu, "searchActionExplore").enabled);
            verify(!findChild(menu, "searchActionSave").enabled);
            menu.cancel();
            screen().exploreDetection(soapy);
            screen().saveDetection(soapy);
            compare(decoderHost.sessionState, 0);
            verify(!app.wizardOpen);
            verify(app.signalSearchOpen);
            searchStub.history = [];
        }
        // Issue #748: a TETRA detection, trunked or direct mode, is saved from
        // its history row as a -fT system at 72 kHz and explored the same
        // way; a DMR one found by the same 72 kHz search is saved at 48 kHz.
        function test_tetra_detection_hands_off_at_72_khz_data() {
            return [{tag: "TETRA", protocol: "TETRA", flag: "-fT", khz: 72},
                {tag: "TETRA DMO", protocol: "TETRA DMO", flag: "-fT", khz: 72},
                {tag: "DMR from a 72 kHz search", protocol: "DMR", flag: "-fs", khz: 48}];
        }
        function test_tetra_detection_hands_off_at_72_khz(data) {
            var ranges = searchStub.ranges;
            var found = Object.assign({}, detection, {confirmed: true, protocol: data.protocol, freqMHz: "426.706250",
                frequency: 426706250});
            searchStub.ranges = [Object.assign({}, ranges[0], {digital: 10})];
            try {
                enterState(2);
                compare(app.sessionSystem.bandwidthKhz, 72, "the search runs at 72 kHz");
                searchStub.history = [found];
                wait(0);
                findChild(screen(), "searchHistoryActions").activate();
                activateMenuItem("searchActionSave");
                verify(app.wizardOpen);
                var wizard = findChild(app, "wizardScreen");
                compare(wizard.decodeFlag, data.flag);
                compare(wizard.bwText, String(data.khz));
                compare(wizard.freqText, "426.706250");
                app.wizardOpen = false;
                screen().exploreDetection(found);
                tryCompare(decoderHost, "sessionState", 1);
                compare(app.sessionSystem.name, "Exploring");
                compare(app.sessionSystem.decodeFlag, data.flag);
                compare(app.sessionSystem.bandwidthKhz, data.khz);
                compare(app.sessionSystem.freqMhz, "426.706250");
            } finally {
                searchStub.history = [];
                searchStub.ranges = ranges;
            }
        }
        // Issue #748 B6: a detection confirmed as a protocol this build does
        // not decode offers neither action, and a handoff asked for it anyway
        // starts nothing and opens no wizard.
        function test_unknown_protocol_row_hands_off_nothing() {
            var unknown = Object.assign({}, detection, {confirmed: true, protocol: "Tetrapol",
                handoffRefusal: "This version cannot decode Tetrapol"});
            searchStub.history = [unknown];
            enterState(0);
            wait(0);
            findChild(screen(), "searchHistoryActions").activate();
            var menu = findChild(screen(), "searchDetectionMenu");
            verify(menu.visible);
            verify(!findChild(menu, "searchActionExplore").enabled);
            verify(!findChild(menu, "searchActionSave").enabled);
            menu.cancel();
            screen().exploreDetection(unknown);
            screen().saveDetection(unknown);
            compare(decoderHost.sessionState, 0);
            verify(!app.wizardOpen);
            searchStub.history = [];
        }
        // A USB permission wait keeps the request whole: granted, it starts
        // Explore here, which still leaves Explore's remembered frequency alone.
        function test_explore_here_through_a_usb_permission_grant() {
            testContext.setDongleStatus(false, 4, "No permission for RTL-SDR");
            findChild(app, "homeScreen").signalSearch();
            screen().sourceType = "usb";
            screen().exploreDetection(detection);
            verify(app.awaitingUsbAccess);
            verify(app.pendingStart && !app.pendingStart.signalSearch);
            compare(app.pendingStart.name, "Exploring");
            testContext.setDongleStatus(true, 0, "");
            compare(decoderHost.sessionState, 1);
            compare(app.sessionSystem.name, "Exploring");
            verify(app.attemptedSource.remember === false);
            testContext.setLifecyclePhase(2);
            app.lastExploreFreqMhz = "463.600000";
            decoderHost.stop();
            compare(prefs.exploreFreqMhz, "851.0125");
        }
        // A search start waiting for USB access is abandoned by the handoff: the
        // grant arriving afterwards starts no search.
        function test_late_usb_grant_after_the_handoff_starts_no_search() {
            testContext.setDongleStatus(false, 4, "No permission for RTL-SDR");
            findChild(app, "homeScreen").signalSearch();
            screen().sourceType = "usb";
            wait(0);
            findChild(screen(), "searchStartPause").activate();
            verify(app.awaitingUsbAccess && app.pendingStart.signalSearch);
            var cancels = searchStub.cancels;
            screen().sourceType = "rtltcp";
            screen().exploreDetection(detection);
            verify(searchStub.cancels > cancels);
            compare(decoderHost.sessionState, 1, "an rtl_tcp Explore here starts at once");
            verify(!app.awaitingUsbAccess);
            testContext.setDongleStatus(true, 0, "");
            compare(decoderHost.sessionState, 1);
            compare(app.sessionSystem.name, "Exploring");
            verify(!app.sessionSystem.signalSearch);
            verify(!app.signalSearchOpen);
        }

        function addWarehouse() {
            verify(savedSystems.add({name: "Warehouse", sourceType: "rtltcp", host: "127.0.0.1", port: 1234,
                freqMhz: "463.5500"}));
            return savedSystems.get(savedSystems.count - 1).uid;
        }
        // Start a saved system it matched, from a running search: the search
        // stops, then the saved system starts as saved.
        function test_start_saved_system_from_every_state_data() {
            return [{tag: "idle", state: 0}, {tag: "starting", state: 1}, {tag: "running", state: 2}, {tag: "stopping", state: 3},
                {tag: "failed", state: 4}];
        }
        function test_start_saved_system_from_every_state(data) {
            var uid = addWarehouse();
            enterState(data.state);
            screen().startSavedSystem(uid);
            if (data.state === 3) {
                testContext.setDelayedStop(false);
                testContext.setLifecyclePhase(0);
            }
            tryCompare(decoderHost, "sessionState", 1);
            verify(!app.signalSearchOpen);
            compare(app.sessionSystem.uid, uid);
            verify(!app.sessionSystem.signalSearch);
            verify(!app.exploring);
        }
        // Issue #924 (PR follow-up): a saved system the start's receiver checks
        // refuse (here an --iq-replay the app receiver cannot replace) is
        // refused on the search screen before anything stops, as an avoided one.
        function test_receiver_refused_saved_system_keeps_the_search() {
            verify(savedSystems.add({name: "Replay", sourceType: "rtltcp", host: "127.0.0.1", port: 1234,
                freqMhz: "463.5500", extraArgs: "--iq-replay cap.iq"}));
            var uid = savedSystems.get(savedSystems.count - 1).uid;
            try {
                enterState(2);
                // Set while the search runs: it applies from the next start.
                verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
                var stops = decoderHost.stopCalls();
                screen().startSavedSystem(uid);
                compare(decoderHost.stopCalls(), stops, "nothing stops for a refused start");
                verify(app.signalSearchOpen, "the search stays");
                verify(findChild(screen(), "searchMessage").text.indexOf("--iq-replay") >= 0,
                       findChild(screen(), "searchMessage").text);
                compare(app.startError, "", "the refusal is the screen's, not a start failure for Home");
            } finally {
                screen().localFailure = "";
                testContext.clearAppReceiver();
                savedSystems.remove(savedSystems.rowForUid(uid));
            }
        }
        // Issue #924 (PR follow-up): Explore here on a detection the receiver it
        // would start on cannot tune (10 MHz on the app Airspy) is refused on
        // the search screen before anything stops; the search keeps running.
        function test_receiver_refused_explore_here_keeps_the_search() {
            try {
                enterState(2);
                verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
                var cancels = searchStub.cancels;
                var stops = decoderHost.stopCalls();
                screen().exploreDetection(Object.assign({}, detection, {freqMHz: "10.000000", frequency: 10000000}));
                compare(decoderHost.stopCalls(), stops, "nothing stops for a refused start");
                compare(searchStub.cancels, cancels, "nor is the search's arm cancelled");
                verify(app.signalSearchOpen, "the search stays");
                compare(decoderHost.sessionState, 2, "and keeps running");
                verify(findChild(screen(), "searchMessage").text.indexOf("10.000000 MHz") >= 0,
                       findChild(screen(), "searchMessage").text);
                compare(app.startError, "", "the refusal is the screen's, not a start failure for Home");
            } finally {
                screen().localFailure = "";
                testContext.clearAppReceiver();
            }
        }
        // Issue #1044: a search the decoder's own check of its arguments refuses
        // (an unknown option in Settings' Extra decoder arguments) arms, is
        // abandoned, asks for no device and starts nothing; the search screen
        // says why without Home's "tap Retry", which it has no button for.
        function test_refused_arguments_refuse_the_search_on_its_screen() {
            // On a USB receiver that is not ready: a valid search waits on its
            // access request; a refused one asks for none.
            testContext.setSignalSearchModel(searchStub);
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
            testContext.setDongleStatus(false, 3, "No receiver attached");
            try {
                prefs.extraArgs = "--bogus";
                var arms = searchStub.arms;
                var cancels = searchStub.cancels;
                var asked = testContext.lastDeviceAccess().count;
                findChild(app, "homeScreen").signalSearch();
                verify(app.signalSearchOpen);
                wait(0);
                findChild(screen(), "searchStartPause").activate();
                compare(decoderHost.sessionState, 0, "nothing starts");
                verify(!app.awaitingUsbAccess, "no wait for the receiver");
                compare(testContext.lastDeviceAccess().count, asked, "no device is asked for");
                compare(searchStub.arms, arms + 1, "the search armed");
                compare(searchStub.cancels, cancels + 1, "and was abandoned");
                compare(findChild(screen(), "searchMessage").text, "The Extra decoder arguments in Settings were "
                        + "refused: Unrecognized option (argument 1).");
                compare(app.failureRepair(), "appExtras", "Home's Edit opens Settings");
                // The control: the same search with sound arguments asks for the receiver.
                prefs.extraArgs = "";
                app.startError = "";
                findChild(screen(), "searchStartPause").activate();
                verify(app.awaitingUsbAccess && app.pendingStart.signalSearch, "a sound search waits on its receiver");
                compare(testContext.lastDeviceAccess().count, asked + 1, "and asks for it");
            } finally {
                prefs.extraArgs = "";
                app.startError = "";
                app.awaitingUsbAccess = false;
                app.pendingStart = null;
                testContext.setSignalSearchModel(null);
                testContext.clearAppReceiver();
            }
        }
        // Issue #1044 (review r5): another start's structural refusal reads on
        // the search screen without Home's instruction, and once dismissed
        // not at all.
        function test_search_screen_shows_no_dismissed_refusal() {
            try {
                prefs.extraArgs = "--bogus";
                app.startExploring();
                compare(decoderHost.sessionState, 0, "Explore is refused");
                verify(app.startError.indexOf("Edit them, then tap Retry.") > 0, app.startError);
                findChild(app, "homeScreen").signalSearch();
                verify(app.signalSearchOpen);
                compare(findChild(screen(), "searchMessage").text, "The Extra decoder arguments in Settings were "
                        + "refused: Unrecognized option (argument 1).");
                app.signalSearchOpen = false;
                app.dismissFailureCard();
                prefs.extraArgs = "";
                findChild(app, "homeScreen").signalSearch();
                verify(app.signalSearchOpen);
                compare(findChild(screen(), "searchMessage").text, "", "the dismissed refusal is down");
            } finally {
                prefs.extraArgs = "";
                app.startError = "";
                app.dismissedFailure = "";
            }
        }
        // Issue #1044: Explore here that the decoder's own check would refuse
        // is refused on the search screen before anything stops.
        function test_refused_arguments_keep_the_search_on_explore_here() {
            try {
                enterState(2);
                prefs.extraArgs = "--bogus";
                var cancels = searchStub.cancels;
                var stops = decoderHost.stopCalls();
                screen().exploreDetection(detection);
                compare(decoderHost.stopCalls(), stops, "nothing stops for a refused start");
                compare(searchStub.cancels, cancels, "nor is the search's arm cancelled");
                compare(decoderHost.sessionState, 2, "the search keeps running");
                compare(findChild(screen(), "searchMessage").text, "The Extra decoder arguments in Settings were "
                        + "refused: Unrecognized option (argument 1).");
            } finally {
                prefs.extraArgs = "";
                screen().localFailure = "";
            }
        }
        // An avoided system is refused visibly: before anything stops, on the
        // search screen; and if it became avoided while the search stopped, on
        // Home, where Retry asks again and Edit opens that system.
        function test_avoided_saved_system_is_refused_visibly() {
            var uid = addWarehouse();
            savedSystems.setAvoidSite(savedSystems.rowForUid(uid), true);
            enterState(2);
            var stops = decoderHost.stopCalls();
            screen().startSavedSystem(uid);
            compare(decoderHost.stopCalls(), stops, "nothing stops for a refused start");
            verify(app.signalSearchOpen, "the search stays");
            var refusal = "“Warehouse” is avoided. Remove the avoid in its site list to start it.";
            compare(findChild(screen(), "searchMessage").text, refusal);
            compare(app.startError, "", "the refusal is the screen's, not a start failure for Home");
            // What the search says afterwards shows too, after the refusal.
            searchStub.status = Object.assign({}, searchStub.status, {message: "The avoid list is full"});
            compare(findChild(screen(), "searchMessage").text, refusal + "\nThe avoid list is full");
            searchStub.status = Object.assign({}, searchStub.status, {message: ""});
            searchStub.error = "The decoder did not accept this action.";
            compare(findChild(screen(), "searchMessage").text, refusal + "\nThe decoder did not accept this action.");
            searchStub.error = "";
            // Avoided while the search stops.
            savedSystems.setAvoidSite(savedSystems.rowForUid(uid), false);
            testContext.setDelayedStop(true);
            screen().startSavedSystem(uid);
            compare(decoderHost.sessionState, 3);
            savedSystems.setAvoidSite(savedSystems.rowForUid(uid), true);
            testContext.setDelayedStop(false);
            testContext.setLifecyclePhase(0);
            wait(10);
            compare(decoderHost.sessionState, 0, "nothing starts");
            verify(!app.signalSearchOpen);
            compare(app.startError, refusal);
            verify(app.showFailure, "the refusal is shown");
            compare(app.attemptedSource.kind, "saved");
            compare(app.attemptedSource.uid, uid);
            // Retry is the saved system again, refused again; never the search.
            var arms = searchStub.arms;
            app.retrySource();
            wait(10);
            compare(decoderHost.sessionState, 0);
            compare(searchStub.arms, arms);
            verify(!app.signalSearchOpen);
            compare(app.startError, refusal);
            app.editFailedSource();
            verify(app.wizardOpen, "Edit opens the refused system");
            app.wizardOpen = false;
        }
        // Handing off from a running search keeps the search screen as the root
        // while it stops and says so; stray input does not drop the handoff.
        function test_running_handoff_keeps_the_search_screen_while_stopping() {
            enterState(2);
            testContext.setDelayedStop(true);
            var roots = [];
            var record = function () { roots.push({state: decoderHost.sessionState, root: Ui.Navigation.rootSurfaces[0]}); };
            Ui.Navigation.rootSurfacesChanged.connect(record);
            try {
                screen().exploreDetection(detection);
                compare(decoderHost.sessionState, 3);
                verify(app.leavingSearch);
                compare(Ui.Navigation.rootSurfaces[0], screen(), "the search screen is the root while it stops");
                compare(findChild(screen(), "searchIdentification").text, "Stopping the search…");
                verify(!findChild(screen(), "searchStop").enabled && !findChild(screen(), "searchStartPause").enabled, "the footer takes no input");
                verify(!findChild(screen(), "searchMore").enabled && !findChild(screen(), "searchHold").enabled, "nor do the Now actions");
                verify(!findChild(screen(), "searchBack").enabled);
                // A tap (the site chooser cancels a waiting restart on any input) leaves it.
                mouseClick(screen(), screen().width / 2, screen().height / 2);
                verify(app.pendingRestart !== null && app.leavingSearch);
                compare(Ui.Navigation.rootSurfaces[0], screen());
                testContext.setDelayedStop(false);
                testContext.setLifecyclePhase(0);
                tryCompare(decoderHost, "sessionState", 1);
            } finally {
                Ui.Navigation.rootSurfacesChanged.disconnect(record);
            }
            compare(app.sessionSystem.name, "Exploring");
            verify(!app.leavingSearch && !app.signalSearchOpen);
            // Nothing else was the root while the search stopped: not its monitor, not Home.
            for (var entry of roots) {
                if (entry.state === 3)
                    compare(entry.root, screen(), "the root while stopping");
            }
        }
        // A stop that never finishes cannot lock the screen: Back cancels the
        // handoff, the search screen stays with its controls, and reaching Idle
        // starts nothing. The next Back follows the session's usual policy.
        function test_back_cancels_a_stalled_handoff_data() {
            return [{tag: "back", key: false}, {tag: "escape", key: true}];
        }
        function test_back_cancels_a_stalled_handoff(data) {
            enterState(2);
            testContext.setDelayedStop(true);
            var system = app.sessionSystem;
            screen().exploreDetection(detection);
            compare(decoderHost.sessionState, 3);
            verify(app.leavingSearch);
            verify(!findChild(screen(), "searchStop").enabled);
            if (data.key)
                keyClick(Qt.Key_Escape);
            else
                app.requestBack();
            verify(!app.leavingSearch, "Back cancels the handoff");
            compare(app.pendingRestart, null);
            verify(app.signalSearchOpen);
            compare(Ui.Navigation.rootSurfaces[0], screen(), "the search screen stays the root");
            verify(findChild(screen(), "searchStop").enabled && findChild(screen(), "searchBack").enabled, "its controls are back");
            verify(findChild(screen(), "searchScroll").enabled);
            verify(findChild(screen(), "searchIdentification").text !== "Stopping the search…");
            testContext.setDelayedStop(false);
            testContext.setLifecyclePhase(0);
            wait(10);
            compare(decoderHost.sessionState, 0, "nothing starts");
            compare(app.sessionSystem, system);
        }
        // The same through the route a user takes: the Now panel's More, then
        // Explore here from its menu, then Escape while the search stops.
        function test_escape_cancels_a_handoff_from_the_more_menu() {
            enterState(2);
            testContext.setDelayedStop(true);
            var system = app.sessionSystem;
            wait(0);
            var more = findChild(screen(), "searchMore");
            verify(more !== null && more.visible && more.enabled);
            mouseClick(more);
            activateMenuItem("searchActionExplore");
            compare(decoderHost.sessionState, 3);
            verify(app.leavingSearch);
            compare(Ui.Navigation.rootSurfaces[0], screen());
            keyClick(Qt.Key_Escape);
            verify(!app.leavingSearch, "Escape cancels the handoff");
            compare(app.pendingRestart, null);
            verify(app.signalSearchOpen);
            compare(Ui.Navigation.rootSurfaces[0], screen(), "the search screen stays the root");
            verify(findChild(screen(), "searchStop").enabled && findChild(screen(), "searchBack").enabled, "its controls are back");
            testContext.setDelayedStop(false);
            testContext.setLifecyclePhase(0);
            wait(10);
            compare(decoderHost.sessionState, 0, "nothing starts");
            compare(app.sessionSystem, system);
        }
        // Escape on a running search screen is Main's Back, whichever control
        // has focus; after a cancelled handoff the next Escape is too.
        function test_escape_on_the_running_screen_is_back() {
            enterState(2);
            var hold = findChild(screen(), "searchHold");
            hold.forceActiveFocus();
            verify(hold.activeFocus);
            var calls = decoderHost.backgroundCalls();
            keyClick(Qt.Key_Escape);
            compare(decoderHost.backgroundCalls(), calls + 1, "Back's session policy ran");
            testContext.setLifecyclePhase(2);
            app.signalSearchOpen = true;
            testContext.setDelayedStop(true);
            screen().exploreDetection(detection);
            verify(app.leavingSearch);
            keyClick(Qt.Key_Escape);
            verify(!app.leavingSearch && app.pendingRestart === null, "the first Escape cancels the handoff");
            calls = decoderHost.backgroundCalls();
            keyClick(Qt.Key_Escape);
            compare(decoderHost.backgroundCalls(), calls + 1, "the second Escape is Back again");
            testContext.setDelayedStop(false);
        }
        // A start request that cannot run while the search stops (the start a
        // USB attachment would make, a site restart) leaves the handoff alone.
        function test_refused_starts_keep_a_stopping_handoff() {
            var uid = addWarehouse();
            enterState(2);
            testContext.setDelayedStop(true);
            screen().exploreDetection(detection);
            compare(decoderHost.sessionState, 3);
            app.startSystem(savedSystems.rowForUid(uid));
            app.restartSite(uid);
            verify(app.leavingSearch && app.pendingRestart !== null, "the handoff stands");
            testContext.setDelayedStop(false);
            testContext.setLifecyclePhase(0);
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.name, "Exploring");
        }
        // A search that fails to stop hands off nothing: the screen closes onto
        // Home's failure card and the flag clears.
        function test_failed_stop_ends_the_handoff() {
            enterState(2);
            testContext.setDelayedStop(true);
            screen().startSavedSystem(addWarehouse());
            verify(app.leavingSearch);
            testContext.setLifecyclePhase(4);
            verify(!app.leavingSearch);
            compare(app.pendingRestart, null);
            verify(!app.signalSearchOpen);
            testContext.setDelayedStop(false);
        }
    }
}
