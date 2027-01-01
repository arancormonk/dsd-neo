// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// What Explore and Signal search start on is a setting that the terminal program has too. When that changed it as well,
// the form shows its choice and nothing starts. When it cannot be saved otherwise the start goes on, the session says why,
// and nothing writes it later by itself.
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
        function control(action, session, hit) {}
        property int arms: 0
        property var armed: []
        function arm(given) {
            arms++;
            armed = given || ranges;
            return "";
        }
        function openForm() { return undefined; }
        function searchBandwidthKhz() { return 48; }
        property int cancels: 0
        function cancelArm() { cancels++; }
        // What the ranges are once the settings were saved.
        property var whenSaved: null
    }
    Connections {
        target: prefs
        function onSearchChanged() {
            if (searchStub.whenSaved)
                searchStub.ranges = searchStub.whenSaved;
        }
    }
    TestCase {
        name: "SharedStarts"
        when: windowShown
        readonly property var app: loader.item
        property bool originalOnboarding: false

        function init() {
            verify(app !== null);
            sharedFolder.setBusy(false);
            sharedFolder.lookAgain(); // another file can have exchanged the library
            testContext.useLifecycleHost(true);
            testContext.setLifecycleFailure("");
            testContext.setLifecyclePhase(0);
            originalOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            // Nobody could read as the window started: the first save reads, the next one goes in.
            change({"explore/freqMhz": "", "explore/host": "", "search/host": ""});
            for (var i = 0; i < 2; ++i)
                prefs.hangtimeSec = prefs.hangtimeSec === 3 ? 4 : 3;
            compare(prefs.lastSave().ok, true, prefs.lastSave().text);
            prefs.extraArgs = "";
            if (prefs.appReceiver.kind)
                verify(prefs.setAppReceiver({kind: ""}));
            app.requestActivate();
            tryCompare(app, "active", true);
        }
        function cleanup() {
            app.signalSearchOpen = false;
            app.exploreSetupOpen = false;
            findChild(app, "signalSearchScreen").searchModel = null;
            testContext.setLifecyclePhase(0);
            prefs.onboardingDone = originalOnboarding;
            testContext.useLifecycleHost(false);
        }
        function stored(name) {
            return JSON.parse(sharedFolder.read("library/settings.json") || "{}")[name];
        }
        // The other program saves, and this one has not read it.
        function change(settings) {
            var all = JSON.parse(sharedFolder.read("library/settings.json") || "{}");
            verify(sharedFolder.write("library/settings.json", JSON.stringify(Object.assign(all, settings))));
        }
        function panel() {
            return findChild(app, "scanWarningsPanel");
        }
        function explore(freqMhz) {
            findChild(app, "exploreSetupScreen").start("rtltcp", "radio.example", 1234, freqMhz);
            compare(app.startError, "");
            tryCompare(decoderHost, "sessionState", 1);
            testContext.setLifecyclePhase(2);
            verify(app.exploring, "the start did not go on");
            compare(app.sessionSystem.freqMhz, freqMhz);
        }

        function stop() {
            decoderHost.stop();
            testContext.setLifecyclePhase(0);
        }

        function test_explore() {
            explore("851.5");
            stop();
            compare(stored("explore/freqMhz"), "851.5");
            verify(!panel().visible);
            compare(app.saveNotice, "");

            // Nobody can save now: it starts all the same, and says so.
            sharedFolder.setBusy(true);
            var said = panel().announcements;
            explore("852.5");
            tryCompare(panel(), "visible", true);
            compare(app.saveNotice.indexOf("Explore was not saved"), 0, app.saveNotice);
            compare(panel().announcements, said + 1);
            compare(panel().announced, app.saveNotice);
            sharedFolder.setBusy(false);
            app.lastExploreFreqMhz = "870.5";
            stop();
            compare(app.saveNotice, "", "it is said of the next session");
            compare(stored("explore/freqMhz"), "851.5", "the stop wrote what the start could not");

            // One that is saved remembers where it got to, and says nothing.
            explore("853.5");
            compare(app.saveNotice, "");
            verify(!panel().visible);
            app.lastExploreFreqMhz = "871.5";
            stop();
            compare(stored("explore/freqMhz"), "871.5");
        }

        // What the other program chose while the session ran is a later choice, also once this window has seen it.
        function test_a_stop_keeps_a_later_choice_data() {
            return [{tag: "unseen", seen: false}, {tag: "seen", seen: true}];
        }
        function test_a_stop_keeps_a_later_choice(data) {
            explore("851.5");
            change({"explore/freqMhz": "860.5"});
            if (data.seen)
                prefs.ppm = prefs.ppm + 1;
            app.lastExploreFreqMhz = "852.25";
            stop();
            compare(stored("explore/freqMhz"), "860.5");
        }

        // What was started and saved is started again, whatever this window has read since.
        function test_retry_of_a_saved_start_data() {
            return [{tag: "explore", search: false}, {tag: "search", search: true}];
        }
        function test_retry_of_a_saved_start(data) {
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            if (data.search)
                screen.start("rtltcp", "radio.example", 1234, "450.0");
            else
                findChild(app, "exploreSetupScreen").start("rtltcp", "radio.example", 1234, "851.5");
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.saveNotice, "");
            testContext.setLifecycleFailure("The server did not answer.");
            stop();
            change({"explore/freqMhz": "860.5", "explore/host": "other.example", "search/host": "other.example"});
            prefs.ppm = prefs.ppm + 1;
            compare(prefs.exploreHost, "other.example");
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.host, "radio.example");
            compare(app.saveNotice, "");
            testContext.setLifecyclePhase(2);
            app.lastExploreFreqMhz = "870.5";
            stop();
            compare(stored("explore/freqMhz"), "860.5");
            compare(stored("search/host"), "other.example");
        }

        // A retry of a search arms the ranges that it had, and not those of now.
        function test_retry_arms_what_was_armed() {
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            var ranges = searchStub.ranges;
            app.openSignalSearch();
            screen.startSearch();
            tryCompare(decoderHost, "sessionState", 1);
            testContext.setLifecycleFailure("The server did not answer.");
            stop();
            searchStub.ranges = [{name: "Theirs", startMHz: "150", endMHz: "151", enabled: true}];
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(searchStub.armed[0].name, "Local UHF");
            compare(app.sessionSystem.searchRanges[0].name, "Local UHF");
            compare(app.sessionSystem.freqMhz, "450.000000");
            testContext.setLifecyclePhase(2);
            stop();
            searchStub.ranges = ranges;
        }

        // The receiver that is set for all is laid over an attempt and is not in it: without that one it has its own.
        function test_an_attempt_has_its_own_receiver_data() {
            return [{tag: "explore", how: "explore"}, {tag: "its form", how: "form"}, {tag: "search", how: "search"}];
        }
        function test_an_attempt_has_its_own_receiver(data) {
            change({"explore/sourceType": "rtltcp", "explore/host": "own.example", "explore/port": 4321, "explore/freqMhz": "851.5",
                    "search/sourceType": "rtltcp", "search/host": "own.example", "search/port": 4321});
            prefs.ppm = prefs.ppm + 1;
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "all.example", port: 1234}));
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            if (data.how === "explore") {
                app.startExploring();
            } else if (data.how === "form") {
                app.openExploreSetup(null);
                findChild(app, "exploreSetupScreen").submit();
            } else {
                app.openSignalSearch();
                screen.sourceType = "usb"; // what the last session ran on can be there
                screen.startSearch();
            }
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.host, "all.example");
            testContext.setLifecycleFailure("The server did not answer.");
            stop();
            verify(prefs.setAppReceiver({kind: ""}));
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.sourceType, "rtltcp");
            compare(app.sessionSystem.host, "own.example");
            compare(app.sessionSystem.port, 4321);
            compare(stored("explore/host"), "own.example");
            testContext.setLifecyclePhase(2);
            stop();
        }

        // Where none was ever chosen it is a USB dongle, as the form begins.
        function test_an_attempt_without_a_receiver_of_its_own() {
            change({"explore/sourceType": "", "explore/host": "", "explore/freqMhz": "851.5"});
            prefs.ppm = prefs.ppm + 1;
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "all.example", port: 1234}));
            app.startExploring();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.host, "all.example");
            testContext.setLifecycleFailure("The server did not answer.");
            stop();
            verify(prefs.setAppReceiver({kind: ""}));
            app.retrySource();
            tryVerify(function () { return app.attemptedSource.system.sourceType === "usb"; });
            app.dismissFailureCard();
            stop();
        }

        // The form as it was opened is a choice, and not what another program chose since.
        function test_what_is_shown_is_a_choice() {
            explore("851.5");
            stop();
            change({"explore/freqMhz": "860.5", "explore/host": "new.example"});
            app.openExploreSetup(null);
            var form = findChild(app, "exploreSetupScreen");
            form.start("rtltcp", "new.example", 1234, "851.5");
            compare(decoderHost.sessionState, 0, "it started on a frequency that is another one by now");
            compare(form.freqText, "860.5");
            change({"search/host": "other.example"});
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            screen.start("rtltcp", "", 1234, "450.0");
            compare(decoderHost.sessionState, 0);
            compare(screen.host, "other.example");
        }

        // Nothing is armed on ranges that were only a default.
        function test_ranges_that_were_never_read() {
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            change({"search/sourceType": "rtltcp", "search/host": "stored.example", "search/port": 1234});
            verify(sharedFolder.setSettingsAway(true));
            testContext.renewPrefs();
            app.openSignalSearch();
            searchStub.arms = 0;
            screen.startSearch();
            compare(searchStub.arms, 0, "nobody can read them yet");
            compare(screen.localFailure, prefs.settingsProblem);
            verify(sharedFolder.setSettingsAway(false));
            screen.startSearch();
            compare(searchStub.arms, 0);
            compare(decoderHost.sessionState, 0);
            compare(screen.host, "stored.example");
            verify(screen.localFailure.length > 0);
            screen.startSearch();
            compare(searchStub.arms, 1);
            tryCompare(decoderHost, "sessionState", 1);
            stop();
        }

        // A port that was typed is what the field showed, and the one that is read now is another one.
        function test_a_port_typed_before_the_settings_were_read() {
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            change({"search/sourceType": "rtltcp", "search/host": "192.168.1.10", "search/port": 1234});
            verify(sharedFolder.setSettingsAway(true));
            testContext.renewPrefs();
            app.openSignalSearch();
            screen.sourceType = "rtltcp";
            var port = findChild(screen, "searchPort");
            port.text = "4321";
            verify(sharedFolder.setSettingsAway(false));
            searchStub.arms = 0;
            screen.startSearch();
            compare(port.text, "1234");
            compare(searchStub.arms, 0);
            compare(decoderHost.sessionState, 0);
            verify(screen.localFailure.length > 0);
        }

        // The other program chose something else: the form shows that, and the next press starts.
        function test_explore_clash() {
            change({"explore/freqMhz": "860.5"});
            app.openExploreSetup(null);
            var form = findChild(app, "exploreSetupScreen");
            var line = findChild(form, "exploreSetupSaid");
            form.start("rtltcp", "radio.example", 1234, "852.5");
            compare(decoderHost.sessionState, 0, "it started on what was not agreed");
            verify(app.exploreSetupOpen);
            tryVerify(function () { return line.visible; });
            compare(line.text.indexOf("Explore was not saved: another program changed it too"), 0, line.text);
            compare(form.announced, line.text);
            compare(form.freqText, "860.5");
            form.freqText = "852.5";
            verify(!line.visible, "said of another choice");
            explore("852.5");
            compare(stored("explore/freqMhz"), "852.5");
            stop();
        }

        // Retry and a wait for the receiver have what the start was to run on, and why that was not saved.
        function test_retry_runs_what_was_started() {
            explore("851.5");
            stop();
            sharedFolder.setBusy(true);
            explore("852.5");
            sharedFolder.setBusy(false);
            testContext.setLifecycleFailure("The server did not answer.");
            stop();
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.freqMhz, "852.5", "another frequency was started");
            compare(app.saveNotice.indexOf("Explore was not saved"), 0);
            testContext.setLifecyclePhase(2);
            app.lastExploreFreqMhz = "870.5";
            stop();
            compare(stored("explore/freqMhz"), "851.5");
            // The next start is another one.
            app.startExploring();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.freqMhz, "851.5");
            compare(app.saveNotice, "");
            testContext.setLifecyclePhase(2);
            stop();
        }

        function test_signal_search() {
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            sharedFolder.setBusy(true);
            screen.start("rtltcp", "radio.example", 1234, "450.0");
            tryCompare(decoderHost, "sessionState", 1);
            verify(app.sessionSystem.signalSearch, "the start did not go on");
            testContext.setLifecyclePhase(2);
            tryCompare(panel(), "visible", true);
            compare(app.saveNotice.indexOf("The receiver of Signal search was not saved"), 0, app.saveNotice);
            mouseClick(panel());
            verify(!panel().visible, "a tap does not close it");
            sharedFolder.setBusy(false);
            testContext.setLifecycleFailure("The server did not answer.");
            stop();
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.host, "radio.example");
            compare(app.saveNotice.indexOf("The receiver of Signal search was not saved"), 0, app.saveNotice);
            compare(stored("search/host"), "", "a retry saved it");
            testContext.setLifecyclePhase(2);
            stop();
        }

        function test_signal_search_clash() {
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            change({"search/host": "other.example", "search/sourceType": "rtltcp"});
            app.openSignalSearch();
            searchStub.cancels = 0;
            screen.start("rtltcp", "radio.example", 1234, "450.0");
            compare(decoderHost.sessionState, 0);
            compare(screen.localFailure.indexOf("The receiver of Signal search was not saved"), 0, screen.localFailure);
            compare(screen.host, "other.example");
            compare(searchStub.cancels, 1, "the ranges stay armed");
            compare(stored("search/host"), "other.example");
        }

        // The ranges that the search runs on are those that were armed, whatever the save reads.
        function test_search_runs_on_what_was_armed() {
            var screen = findChild(app, "signalSearchScreen");
            screen.searchModel = searchStub;
            var ranges = searchStub.ranges;
            searchStub.whenSaved = [{name: "Theirs", startMHz: "150", endMHz: "151", enabled: true}];
            screen.start("rtltcp", "radio.example", 1235, "450.0");
            tryCompare(decoderHost, "sessionState", 1);
            searchStub.whenSaved = null;
            compare(app.sessionSystem.searchRanges.length, 1);
            compare(app.sessionSystem.searchRanges[0].name, "Local UHF");
            testContext.setLifecyclePhase(2);
            stop();
            searchStub.ranges = ranges;
        }

        // A start reads settings that nobody could read before it.
        function test_settings_that_were_never_read() {
            verify(sharedFolder.setSettingsAway(true));
            testContext.renewPrefs();
            verify(prefs.settingsProblem.length > 0);
            app.startWithMap(app.exploreSystem("rtltcp", "radio.example", 1234, "851.5"), -1, false);
            verify(prefs.settingsProblem.length > 0);
            stop();
            verify(sharedFolder.setSettingsAway(false));
            app.startWithMap(app.exploreSystem("rtltcp", "radio.example", 1234, "851.5"), -1, false);
            compare(prefs.settingsProblem, "");
            stop();
        }
    }
}
