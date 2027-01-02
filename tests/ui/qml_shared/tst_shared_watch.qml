// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// The window beside another program that works on the same library: what that changes is shown, and a running session
// gets only what the user changes here.
Item {
    id: root

    width: 420
    height: 900

    Loader {
        id: loader
        source: uiDir + "/Main.qml"
    }

    TestCase {
        name: "SharedWatch"
        when: windowShown
        readonly property var app: loader.item
        readonly property var lan: ({sourceType: "rtltcp", host: "radio.example", port: 1234, freqMhz: "851.0125", decodeFlag: "-f1", trunking: false})
        property bool originalOnboarding: false

        function init() {
            verify(app !== null);
            sharedFolder.setBusy(false);
            verify(sharedFolder.clear());
            sharedFolder.lookAgain();
            testContext.useLifecycleHost(true);
            testContext.setLifecyclePhase(0);
            testContext.resetCommands();
            originalOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            app.requestActivate();
            tryCompare(app, "active", true);
            verify(look !== null);
            look.interval = 20;
        }
        function cleanup() {
            app.wizardOpen = false;
            sharedFolder.endSession();
            testContext.setLifecyclePhase(0);
            testContext.useLifecycleHost(false);
            prefs.onboardingDone = originalOnboarding;
        }
        function stored() {
            return JSON.parse(sharedFolder.read("library/saved_systems.json"));
        }
        function store(systems) {
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(systems)));
        }
        // The window's own look, which comes soon here.
        readonly property var look: findChild(app, "listsLook")
        function rows() {
            var names = [];
            for (var i = 0; i < savedSystems.count; ++i)
                names.push(savedSystems.get(i).name);
            return names.join();
        }
        function listen(uid) {
            app.startSystem(savedSystems.rowForUid(uid));
            testContext.setLifecyclePhase(2);
            compare(app.sessionSavedSystemUid, uid);
            testContext.resetCommands();
        }
        function menuEdit() {
            return findChild(findChild(app, "sessionMenu"), "sessionMenuEdit");
        }
        function edit() {
            findChild(app, "monitorScreen").openSessionMenu();
            menuEdit().activate();
            verify(app.wizardOpen);
            return findChild(app, "wizardScreen");
        }

        function test_what_another_program_does_is_shown() {
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            tryVerify(function () { return look.running; });
            var county = stored()[0];
            store([Object.assign({}, county, {name: "Theirs"})]);
            tryVerify(function () { return rows() === "Theirs"; });
            store([county, Object.assign({}, county, {uid: "0a0b0c0d-0000-4000-8000-000000000002", name: "Second", freqMhz: "852.5"})]);
            tryVerify(function () { return rows() === "County,Second"; });
            store([]);
            tryVerify(function () { return rows() === ""; });
            var list = {uid: "0a0b0c0d-0000-4000-8000-00000000000a", name: "Evening", sourceType: "usb", entries: []};
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify([list])));
            tryCompare(scanLists, "count", 1);
        }

        // Nothing moves under what the user does, and what changed is shown once that is over.
        function test_nothing_is_read_meanwhile_data() {
            return [{tag: "a form"}, {tag: "a menu"}, {tag: "a field"}, {tag: "a button that is down"}, {tag: "minimized"}];
        }
        function test_nothing_is_read_meanwhile(data) {
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            tryVerify(function () { return look.running; });
            var wizard = findChild(app, "wizardScreen");
            var field = null;
            var end;
            if (data.tag === "a form") {
                wizard.openForEdit(0);
                app.wizardOpen = true;
                end = function () { wizard.closed(); };
            } else if (data.tag === "a menu") {
                findChild(app, "listenMenu").open();
                end = function () { findChild(app, "listenMenu").visible = false; };
            } else if (data.tag === "a field") {
                field = createTemporaryQmlObject("import QtQuick; TextInput { width: 50; height: 20 }", app.contentItem);
                field.forceActiveFocus();
                end = function () { field.focus = false; };
            } else if (data.tag === "minimized") {
                app.showMinimized();
                end = function () { app.showNormal(); };
            } else {
                mousePress(app.contentItem, 2, 2);
                end = function () { mouseRelease(app.contentItem, 2, 2); };
            }
            compare(look.running, data.tag === "a button that is down");
            store([Object.assign({}, stored()[0], {name: "Theirs"})]);
            wait(5 * look.interval);
            compare(rows(), "County");
            if (data.tag !== "a button that is down")
                look.interval = 100000; // at once, and not with the next look
            end();
            tryVerify(function () { return rows() === "Theirs"; });
        }

        // A save that is refused changes nothing of what is shown, so what refused it is shown by the next look.
        function test_refused_right_before_the_look() {
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            store([Object.assign({}, stored()[0], {name: "Theirs"})]);
            verify(!savedSystems.update(0, {name: "Mine"}));
            compare(savedSystems.lastSave().reason, "clash");
            tryVerify(function () { return rows() === "Theirs"; });
        }

        // The first look after the window came forward goes by what is in the files.
        function test_looks_closer_when_it_comes_forward() {
            tryVerify(function () { return look.running && !look.content; });
            look.interval = 100000;
            var other = createTemporaryQmlObject("import QtQuick; Window { width: 50; height: 50; visible: true; transientParent: null }", root);
            other.requestActivate();
            tryCompare(app, "active", false);
            verify(look.running, "it is beside the other window");
            compare(look.content, false);
            app.requestActivate();
            tryCompare(app, "active", true);
            compare(look.content, true);
        }

        // What the other program gave the system that runs stays out of the session, whatever else is saved here.
        function test_session_gets_what_is_changed_here_data() {
            return [{tag: "before the form", under: false}, {tag: "under the form", under: true}];
        }
        function test_session_gets_what_is_changed_here(data) {
            for (var file of ["c.csv", "d.csv"])
                verify(sharedFolder.put(file, "channel,frequency_hz\n1,851012500\n", "kind = channels\nsid = 0\nrows = 1 0\n"));
            verify(sharedFolder.put("g.csv", "id,mode,name\n1001,A,Dispatch\n", "kind = group\nsid = 0\nrows = 1 0\n"));
            for (var name of ["First", "County"])
                verify(savedSystems.add(Object.assign({name: name}, lan)));
            var systems = stored();
            systems[1].chanCsvPath = sharedFolder.path("imports/c.csv");
            store(systems);
            sharedFolder.lookAgain();
            var uid = savedSystems.get(1).uid;
            listen(uid);
            var theirs = Object.assign({}, systems[1], {groupCsvPath: sharedFolder.path("imports/g.csv"), chanCsvPath: sharedFolder.path("imports/d.csv")});
            var wizard = null;
            if (data.under)
                wizard = edit();
            store([theirs]); // the first one is gone
            if (!data.under) {
                tryCompare(savedSystems, "count", 1);
                wizard = edit();
            }
            compare(wizard.editUid, uid);
            wizard.nameText = "Night";
            wizard.commit();
            verify(savedSystems.lastSave().ok, savedSystems.lastSave().text);
            compare(stored()[0].name, "Night");
            compare(stored()[0].groupCsvPath, theirs.groupCsvPath);
            compare(app.sessionSystem.name, "Night");
            compare(commands.listCommands(), []);

            // What the user changes here goes to the session, and nothing with it.
            wizard = edit();
            wizard.assignCsvPath("chan", "", false);
            wizard.commit();
            verify(savedSystems.lastSave().ok, savedSystems.lastSave().text);
            compare(stored()[0].chanCsvPath, "");
            compare(commands.listCommands(), ["clearChannelMap"]);
        }

        // What the user changed goes to the session also when the save of it was one that nobody could tell the end of, and
        // another program changed the same file before it was known.
        function test_session_gets_what_an_uncertain_save_changed() {
            for (var file of ["c.csv", "d.csv"])
                verify(sharedFolder.put(file, "channel,frequency_hz\n1,851012500\n", "kind = channels\nsid = 0\nrows = 1 0\n"));
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            store([Object.assign({}, stored()[0], {chanCsvPath: sharedFolder.path("imports/c.csv")})]);
            sharedFolder.lookAgain();
            listen(savedSystems.get(0).uid);
            var wizard = edit();
            wizard.nameText = "Night";
            wizard.assignCsvPath("chan", "", false);
            sharedFolder.setUncertain(true, true);
            wizard.commit();
            sharedFolder.setUncertain(false);
            verify(wizard.saveProblem.length > 0);
            compare(commands.listCommands(), []);
            store([Object.assign({}, stored()[0], {chanCsvPath: sharedFolder.path("imports/d.csv")})]);
            wizard.commit();
            verify(savedSystems.lastSave().ok, savedSystems.lastSave().text);
            compare(stored()[0].chanCsvPath, sharedFolder.path("imports/d.csv"));
            compare(commands.listCommands(), ["clearChannelMap"]);
        }

        // It is still owed after an attempt that was refused, whatever that one had in the form.
        function test_session_is_owed_what_arrived_before() {
            for (var file of ["c.csv", "d.csv"])
                verify(sharedFolder.put(file, "channel,frequency_hz\n1,851012500\n", "kind = channels\nsid = 0\nrows = 1 0\n"));
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            store([Object.assign({}, stored()[0], {chanCsvPath: sharedFolder.path("imports/c.csv")})]);
            sharedFolder.lookAgain();
            listen(savedSystems.get(0).uid);
            var wizard = edit();
            wizard.assignCsvPath("chan", "", false);
            sharedFolder.setUncertain(true, true);
            wizard.commit();
            sharedFolder.setUncertain(false);
            compare(stored()[0].chanCsvPath, "", "it arrived");
            store([Object.assign({}, stored()[0], {name: "Theirs"})]);
            wizard.nameText = "Mine";
            tryVerify(function () { importedFiles.rowStill("", ""); return importedFiles.rowForPath(sharedFolder.path("imports/d.csv")) >= 0; }, 20000);
            wizard.assignCsvPath("chan", sharedFolder.path("imports/d.csv"), false);
            wizard.commit();
            var dialog = findChild(wizard, "wizardClashDialog");
            verify(dialog.visible, wizard.saveProblem);
            findChild(dialog, "clashKeep").clicked();
            wizard.assignCsvPath("chan", "", false);
            wizard.commit();
            findChild(dialog, "clashMine").clicked();
            verify(savedSystems.lastSave().ok, savedSystems.lastSave().text);
            compare(commands.listCommands(), ["clearChannelMap"]);
        }

        // A file that is taken out goes from the session whatever that was started with: it can have got one since.
        function test_session_loses_what_is_taken_out() {
            verify(sharedFolder.put("c.csv", "channel,frequency_hz\n1,851012500\n", "kind = channels\nsid = 0\nrows = 1 0\n"));
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            listen(savedSystems.get(0).uid);
            store([Object.assign({}, stored()[0], {chanCsvPath: sharedFolder.path("imports/c.csv")})]);
            tryVerify(function () { return savedSystems.get(0).chanCsvPath.length > 0; });
            var wizard = edit();
            wizard.assignCsvPath("chan", "", false);
            wizard.commit();
            verify(savedSystems.lastSave().ok, savedSystems.lastSave().text);
            compare(commands.listCommands(), ["clearChannelMap"]);
        }

        // What was typed in a field is there while another window has the keyboard, and a selector holds no text.
        function test_what_counts_as_typing() {
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            tryVerify(function () { return look.running; });
            var field = createTemporaryQmlObject("import QtQuick; TextInput { width: 50; height: 20 }", app.contentItem);
            field.forceActiveFocus();
            var other = createTemporaryQmlObject("import QtQuick; Window { width: 50; height: 50; visible: true; transientParent: null }", root);
            other.requestActivate();
            tryCompare(app, "active", false);
            store([Object.assign({}, stored()[0], {name: "Theirs"})]);
            wait(5 * look.interval);
            compare(rows(), "County");
            app.requestActivate();
            tryCompare(app, "active", true);
            field.focus = false;
            tryVerify(function () { return rows() === "Theirs"; });

            var selector = createTemporaryQmlObject("import QtQuick.Controls; ComboBox { model: 3 }", app.contentItem);
            selector.forceActiveFocus();
            verify(selector.activeFocus);
            store([Object.assign({}, stored()[0], {name: "Theirs again"})]);
            tryVerify(function () { return rows() === "Theirs again"; });
        }

        // The names of a scan list's entries in History are those of their systems.
        function test_history_follows_the_systems() {
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            var entry = {uid: "0c0c0c0c-0000-4000-8000-000000000001", kind: "system", systemUid: savedSystems.get(0).uid, enabled: true};
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify([{uid: "0a0b0c0d-0000-4000-8000-00000000000a", name: "Evening", sourceType: "usb", entries: [entry]}])));
            tryVerify(function () { return callHistory.channelNames()[entry.uid] === "County"; });
            store([Object.assign({}, stored()[0], {name: "Theirs"})]);
            tryVerify(function () { return callHistory.channelNames()[entry.uid] === "Theirs"; });
        }

        // The keyboard stays on the card of a scan list when another list comes or goes.
        function test_a_scan_list_card_keeps_the_keyboard() {
            function list(digit, name) {
                return {uid: "0a0b0c0d-0000-4000-8000-00000000000" + digit, name: name, sourceType: "usb",
                        entries: [{uid: "0c0c0c0c-0000-4000-8000-00000000000" + digit, kind: "freq", protocol: "dmr", freqMhz: "460.5", enabled: true}]};
            }
            function put(lists) {
                verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(lists)));
                tryCompare(scanLists, "count", lists.length);
            }
            function control(name, control) {
                var home = findChild(app, "homeScreen");
                for (var at = app.activeFocusItem; at; at = at.parent) {
                    if (at.objectName === "scanListCard")
                        return at.listName === name && app.activeFocusItem.objectName === control;
                }
                return false;
            }
            app.currentTab = 0;
            findChild(app, "homeScreen").showSection("scanLists");
            put([list("1", "First"), list("2", "Second")]);
            for (var name of ["scanListPlay", "scanListManageButton"]) {
                var cards = findChild(app, "scanListCardsRepeater");
                findChild(cards.itemAt(cards.count - 1), name).forceActiveFocus();
                verify(control("Second", name));
                put([list("1", "First"), list("2", "Second"), list("3", "Third")]);
                tryVerify(function () { return control("Second", name); });
                put([list("2", "Second")]);
                tryVerify(function () { return control("Second", name); });
                put([list("1", "First"), list("2", "Second")]);
                tryVerify(function () { return control("Second", name); });
            }
        }

        function test_sites_go_with_their_system() {
            for (var i = 1; i < 3; ++i)
                verify(savedSystems.add(Object.assign({name: "County", siteName: "Site " + i, rrSid: 12, rrSiteId: i}, lan, {freqMhz: "85" + i + ".5"})));
            listen(savedSystems.get(0).uid);
            var monitor = findChild(app, "monitorScreen");
            verify(monitor.sitesAvailable);
            store(stored().slice(1));
            tryCompare(monitor, "sitesAvailable", false);
        }

        function test_a_removed_system_is_not_edited() {
            verify(savedSystems.add(Object.assign({name: "County"}, lan)));
            listen(savedSystems.get(0).uid);
            findChild(app, "monitorScreen").openSessionMenu();
            verify(menuEdit() !== null);
            findChild(app, "sessionMenu").visible = false;
            store([]);
            tryCompare(savedSystems, "count", 0);
            findChild(app, "monitorScreen").openSessionMenu();
            compare(menuEdit(), null);
            compare(app.sessionSystem.name, "County", "the session goes on as what it was started with");
            findChild(app, "sessionMenu").visible = false;
        }
    }
}
