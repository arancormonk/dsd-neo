// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui
import "../../../src/ui/qt/qml/Util.js" as Util

// The entries of the user's config file on Listen, below the saved systems: what is shown of them in each state, and a
// start of one, which is the file's alone.
Item {
    id: root

    width: 420
    height: 900

    Loader {
        id: appLoader

        source: uiDir + "/Main.qml"
    }

    TestCase {
        id: tc

        name: "ConfigEntries"
        when: windowShown && appLoader.status === Loader.Ready

        // The numbers of dsd-neo/runtime/config.h.
        readonly property var file: ({profile: "", source: 3, mode: 2})
        readonly property var car: ({profile: "Car", source: 1, mode: 4})
        readonly property var broken: ({profile: "Old", refusal: "a file that it includes is not there"})
        property var app: appLoader.item
        readonly property var home: findChild(app, "homeScreen")
        readonly property var section: findChild(app, "configEntriesSection")
        property bool onboardingDone: false

        function init() {
            testContext.useLifecycleHost(true);
            testContext.setLifecyclePhase(0);
            onboardingDone = prefs.onboardingDone;
            prefs.onboardingDone = true;
            while (savedSystems.count)
                savedSystems.remove(0);
            app.currentTab = 0;
            app.startError = "";
            app.attemptedSource = null;
            app.dismissedFailure = "";
            home.showSection("systems");
            savedSystemCards.query = "";
        }
        function cleanup() {
            decoderHost.stop();
            testContext.setLifecycleFailure("");
            testContext.setLifecycleFailureKind(0);
            testContext.setMetric("playedInput", false);
            testContext.setLifecyclePhase(0);
            savedSystemCards.query = "";
            show([]);
            prefs.onboardingDone = onboardingDone;
            testContext.useLifecycleHost(false);
        }
        // The file has @p entries, and Listen has looked at it.
        function show(entries) {
            testContext.setConfigFile(entries);
            configEntries.refresh();
            tryCompare(configEntries, "count", entries.length);
            wait(0);
        }
        function takeKeyboard() {
            app.requestActivate();
            tryCompare(app, "active", true);
            tryCompare(app.contentItem, "activeFocus", true);
        }
        function rows() {
            var out = [];
            (function find(item) {
                for (var i = 0; i < item.children.length; ++i) {
                    if (item.children[i].objectName === "configEntry" && item.children[i].visible)
                        out.push(item.children[i]);
                    find(item.children[i]);
                }
            })(section);
            return out;
        }

        function test_nothing_without_entries() {
            show([]);
            verify(!section.visible);
            compare(section.height, 0);
            verify(findChild(app, "addSystemButton").visible);
        }

        function test_rows_below_no_systems() {
            show([file, car]);
            verify(section.visible);
            verify(findChild(app, "addSystemButton").visible, "no way to add a system");
            compare(findChild(section, "configEntriesHeading").text, "From config.ini");
            compare(findChild(section, "configEntriesHint").text, "These start exactly as config.ini says. To change one, edit the file.");
            compare(rows().map(function (row) { return row.name + " | " + row.detail; }), ["config.ini | P25 · RTL-TCP", "config.ini:Car | DMR · Sound card"]);
            show([file]);
            compare(findChild(section, "configEntriesHint").text, "This starts exactly as config.ini says. To change it, edit the file.");
            home.showSection("scanLists");
            verify(!section.visible);
            home.showSection("systems");
            verify(section.visible);
        }

        function test_one_that_cannot_start() {
            show([file, broken]);
            var row = rows()[1];
            var why = findChild(row, "configEntryRefusal");
            var play = findChild(row, "configEntryPlay");
            compare(why.text, "Cannot start: a file that it includes is not there");
            compare(why.Accessible.name, why.text);
            verify(why.Accessible.focusable, "a screen reader passes it by");
            verify(!play.enabled);
            compare(play.Accessible.description, why.text);
            verify(!findChild(rows()[0], "configEntryRefusal").visible);
            compare(findChild(rows()[0], "configEntryPlay").Accessible.description, "");
            // It is right again: the row stays, and can start.
            var kept = row;
            show([file, {profile: "Old", source: 2, mode: 2}]);
            tryCompare(play, "enabled", true);
            verify(rows()[1] === kept, "the row was built anew");
            verify(!why.visible);
        }

        function test_search() {
            show([file, car]);
            savedSystemCards.query = " cAR ";
            compare(rows().map(function (row) { return row.name; }), ["config.ini:Car"]);
            savedSystemCards.query = "County";
            verify(!section.visible);
        }

        function test_read_when_listen_comes_up() {
            show([]);
            app.currentTab = 2;
            testContext.setConfigFile([file]);
            app.currentTab = 0;
            if (!home.looksAtConfig)
                skip("this window is never the active one");
            tryCompare(configEntries, "count", 1);
        }

        function test_start() {
            show([file, car]);
            var kind = prefs.lastStartedKind;
            prefs.lastStartedUid = "another";
            findChild(rows()[1], "configEntryPlay").clicked();
            compare(testContext.lastConfigStarted(), ["/home/user/.config/dsd-neo/config.ini", "Car"]);
            compare(testContext.lastStartArgs().length, 0);
            verify(decoderHost.sessionActive);
            compare(app.sessionSystem.name, "config.ini:Car");
            testContext.setLifecyclePhase(2);
            compare(prefs.lastStartedKind, kind);
            compare(prefs.lastStartedUid, "another");
            compare(app.sessionSavedSystemUid, "");
            verify(!app.exploring);
            // A second one does not take the place of the session.
            app.startConfigEntry("config.ini");
            compare(testContext.lastConfigStarted()[1], "Car");
        }

        function test_refused_start() {
            show([file, car]);
            testContext.setLifecycleAcceptStart(false);
            findChild(rows()[0], "configEntryPlay").clicked();
            testContext.setLifecycleAcceptStart(true);
            var card = findChild(app, "homeFailureCard");
            verify(card.visible);
            compare(card.message, "“config.ini” could not be started.");
            compare(card.source, "P25 · RTL-TCP");
            verify(!findChild(card, "failureEdit").visible, "it is not edited here");
            var retry = findChild(card, "failureRetry");
            verify(retry.enabled);
            retry.clicked();
            tryVerify(function () { return decoderHost.sessionActive; });
            compare(testContext.lastConfigStarted()[1], "");
            verify(!card.visible);
        }

        // The file is gone by the time it starts: the card has the decoder's words, and the rows go.
        function test_fails_in_the_host() {
            show([file, car]);
            findChild(rows()[0], "configEntryPlay").clicked();
            testContext.setConfigFile([]);
            testContext.setLifecycleFailure("The decoder stopped with an error: the file is not there.");
            testContext.setLifecyclePhase(4);
            tryCompare(findChild(app, "homeFailureCard"), "visible", true);
            tryCompare(configEntries, "count", 0);
        }

        // The decoder's own reason is the message, and is read out: nothing of a config file is set up here.
        function test_reason_of_the_decoder() {
            show([file, car]);
            findChild(rows()[1], "configEntryPlay").clicked();
            testContext.setLifecycleFailureKind(6);
            testContext.setLifecycleFailure("Config not loaded (it has no such profile).");
            testContext.setLifecyclePhase(4);
            var card = findChild(app, "homeFailureCard");
            tryCompare(card, "visible", true);
            compare(card.message, "Config not loaded (it has no such profile).");
            if (typeof card.Accessible.announce === "function")
                compare(card.announcedMessage, card.message);
        }

        // What runs is the file's own source, and live or played as the decoder has it.
        function test_monitor() {
            show([file, car]);
            var monitor = findChild(app, "monitorScreen");
            var stop = findChild(monitor, "stopListeningButton");
            findChild(rows()[0], "configEntryPlay").clicked();
            testContext.setLifecyclePhase(2);
            compare(monitor.liveLabel, "LIVE");
            compare(stop.text, "Stop listening");
            compare(Util.monitorMeta(monitor.system), "P25 · RTL-TCP");
            testContext.setMetric("playedInput", true);
            compare(monitor.liveLabel, "PLAYING");
            compare(stop.text, "Stop replay");
        }

        // The Monitor never has a row of the session before, as with any other start.
        function test_monitor_takes_its_own_calls() {
            show([file]);
            callHistory.clearAll();
            callHistory.pushMany(20, "TODAY");
            var list = findChild(findChild(app, "monitorScreen"), "recentCallsList");
            var most = 0;
            function note() {
                most = Math.max(most, list.count);
            }
            list.countChanged.connect(note);
            list.modelChanged.connect(note);
            findChild(rows()[0], "configEntryPlay").clicked();
            list.countChanged.disconnect(note);
            list.modelChanged.disconnect(note);
            compare(most, 0);
            compare(list.model, monitorView);
            compare(monitorView.historySession, callHistory.session);
            callHistory.clearAll();
        }

        function test_focus_follows_the_tab() {
            show([file]);
            takeKeyboard();
            var play = findChild(rows()[0], "configEntryPlay");
            play.forceActiveFocus();
            verify(play.activeFocus);
            home.showSection("scanLists");
            verify(!play.activeFocus);
            tryVerify(function () { return home.holdsFocus(findChild(app, "listenTabs")); });
        }

        // One that cannot start below more than fits: Tab goes there, and it comes into view.
        function test_tab_reaches_a_refusal() {
            var entries = [];
            for (var i = 0; i < 12; ++i)
                entries.push({profile: "P" + i, source: 1, mode: 4});
            show(entries.concat([broken]));
            takeKeyboard();
            var body = findChild(app, "dongleScrollBody");
            var why = findChild(rows()[12], "configEntryRefusal");
            findChild(rows()[11], "configEntryPlay").forceActiveFocus();
            body.contentY = 0;
            keyClick(Qt.Key_Tab);
            verify(why.activeFocus, "Tab passes it by");
            tryVerify(function () {
                var top = why.mapToItem(body, 0, 0).y;
                return top >= 0 && top + why.height <= body.height;
            });
        }

        // The row is still there, and the file has no such entry any more.
        function test_gone() {
            show([file, car]);
            app.startConfigEntry("config.ini:Van");
            compare(app.startError, "This source was removed. Choose another source.");
            verify(!decoderHost.sessionActive);
        }
    }
}
