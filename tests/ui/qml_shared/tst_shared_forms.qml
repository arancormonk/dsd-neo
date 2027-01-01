// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// The forms of saved systems on the library that the terminal program has too: each hands back the record it was opened
// with, so what the other program changed meanwhile stays, and one that nobody can tell the end of is saved once.
Item {
    id: root

    width: 420
    height: 900

    TestCase {
        id: tc

        name: "SharedForms"
        when: windowShown

        readonly property var usb: ({name: "County", sourceType: "usb", freqMhz: "851.0125", decodeFlag: "-f1", trunking: false})

        function init() {
            sharedFolder.setBusy(false);
            verify(sharedFolder.clear());
            while (savedSystems.count)
                verify(savedSystems.remove(0));
            while (scanLists.count)
                verify(scanLists.remove(0));
        }
        function cleanup() {
            sharedFolder.setUncertain(false);
            testContext.setHostRunning(false);
            testContext.useLifecycleHost(false);
        }

        function form(file) {
            var loader = createTemporaryQmlObject("import QtQuick; Loader { anchors.fill: parent }", root);
            loader.source = uiDir + "/" + file;
            verify(loader.item !== null, file + " failed to load");
            return loader.item;
        }
        function addSystem() {
            verify(savedSystems.add(tc.usb));
            return savedSystems.get(0).uid;
        }
        function stored() {
            return JSON.parse(sharedFolder.read("library/saved_systems.json"));
        }
        // What the terminal program saves into the first system meanwhile, and the window's list has it by now.
        function otherSaves(fields) {
            var systems = stored();
            Object.assign(systems[0], fields);
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(systems)));
            sharedFolder.lookAgain();
        }

        function test_wizard_keeps_what_others_changed() {
            addSystem();
            var wizard = form("WizardScreen.qml");
            wizard.openForEdit(0);
            otherSaves({hangtime: "4"});
            wizard.nameText = "Mine";
            wizard.commit();
            compare(wizard.saveProblem, "");
            compare(stored()[0].name, "Mine");
            compare(stored()[0].hangtime, "4");
            compare(savedSystems.get(0).hangtime, "4");
        }

        function test_wizard_overwrites_nothing() {
            addSystem();
            var wizard = form("WizardScreen.qml");
            wizard.openForEdit(0);
            otherSaves({name: "Theirs"});
            wizard.nameText = "Mine";
            wizard.commit();
            verify(wizard.saveProblem.length > 0);
            compare(wizard.nameText, "Mine");
            compare(stored()[0].name, "Theirs");
        }

        // Save once more makes no second system; a form that was closed in between makes another one.
        function test_wizard_adds_once_data() {
            return [{tag: "once more", closed: false}, {tag: "closed in between", closed: true}];
        }
        function test_wizard_adds_once(data) {
            var wizard = form("WizardScreen.qml");
            var saved = createTemporaryObject(spy, root, {target: wizard, signalName: "saved"});
            function fill() {
                wizard.openForAdd(false);
                wizard.sourceType = "usb";
                wizard.freqText = "450";
                wizard.nameText = "New";
            }
            fill();
            sharedFolder.setUncertain(true);
            wizard.commit();
            sharedFolder.setUncertain(false);
            compare(saved.count, 0);
            verify(wizard.saveProblem.length > 0);
            compare(stored().length, 1);
            if (data.closed)
                fill();
            wizard.nameText = "New one";
            wizard.commit();
            compare(saved.count, 1, wizard.saveProblem);
            compare(stored().length, data.closed ? 2 : 1);
            compare(saved.signalArguments[0][0], data.closed ? 1 : 0);
            compare(stored()[data.closed ? 1 : 0].name, "New one");
        }
        Component {
            id: spy

            SignalSpy {}
        }

        // The receiver of the site that the sheet was opened on.
        function test_receiver_sheet_data() {
            return [{tag: "as it was", serial: "", kept: "mine"}, {tag: "changed meanwhile", serial: "theirs", kept: "theirs"}];
        }
        function test_receiver_sheet(data) {
            testContext.useLifecycleHost(true);
            var uid = addSystem();
            var sheet = form("ReceiverSheet.qml");
            sheet.openForSite(uid, null);
            otherSaves(data.serial ? {rtlSerial: data.serial} : {name: "Theirs"});
            findChild(sheet, "appReceiverRtlSerial").text = "mine";
            sheet.save();
            compare(sheet.visible, data.serial.length > 0);
            compare(stored()[0].rtlSerial, data.kept);
            sheet.visible = false;
        }

        // A radio setting goes into the system as it was when the decoder was asked for it, and two in a row are not in
        // each other's way.
        function test_radio_settings_data() {
            return [{tag: "as it was", other: null}, {tag: "changed meanwhile", other: {squelch: "-50"}}];
        }
        function test_radio_settings(data) {
            var uid = addSystem();
            var persistence = form("RadioSettingsPersistence.qml");
            persistence.systemUid = uid;
            persistence.active = true;
            testContext.setMetrics({optionsKnown: true, decodeMode: 0, modulation: 0, configuredSquelchRequestAnswered: 0, configuredSquelchRequestApplied: false});
            persistence.request("squelch", {mode: "level", db: -60, off: false, request: 7});
            persistence.request("modulation", 1);
            if (data.other)
                otherSaves({radioSettings: data.other});
            testContext.setMetrics({configuredSquelchRequestAnswered: 7, configuredSquelchRequestApplied: true});
            persistence.confirm();
            compare(persistence.squelchStoreError.length > 0, data.other !== null);
            testContext.setMetrics({modulation: 1});
            persistence.confirm();
            compare(persistence.error.length > 0, data.other !== null);
            compare(stored()[0].radioSettings, data.other || {squelch: "-60", modulation: 1});
        }

        // The list that a session's talkgroups were saved to is attached as it is in Imports.
        function test_attached_list_has_its_mark() {
            verify(sharedFolder.put("heard.csv", "id,mode,name\n1001,A,Dispatch\n", "kind = group\nsid = 0\nrows = 1 0\n"));
            tryVerify(function () { importedFiles.rowStill("", ""); return importedFiles.rowForPath(sharedFolder.path("imports/heard.csv")) >= 0; }, 20000);
            var uid = addSystem();
            var flow = form("TalkgroupSaveFlow.qml");
            var path = sharedFolder.path("imports/heard.csv");
            flow.registered({uid: uid, path: path, tuning: flow.tuningOf(savedSystems.get(0)), startTuning: true}, true);
            compare(stored()[0].groupCsvPath, path, flow.message);
        }

        function storedLists() {
            return JSON.parse(sharedFolder.read("library/scan_lists.json"));
        }
        function freshList(screen) {
            screen.openFor(-1);
            screen.draft = Object.assign({}, screen.draft, {name: "Evening", sourceType: "usb"});
            screen.addFrequency("One", "dmr", "460.5");
            compare(screen.entries.length, 1);
        }
        function test_scan_list_keeps_what_others_changed() {
            var screen = form("ScanListScreen.qml");
            freshList(screen);
            screen.saveDraft();
            compare(screen.validationText, "");
            screen.openFor(0);
            verify(!screen.hasUnsavedDraft(), "changed before anything was typed");
            var lists = storedLists();
            lists[0].defaultDwellMs = 900;
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(lists)));
            sharedFolder.lookAgain();
            screen.setDraft("name", "Mine");
            verify(screen.hasUnsavedDraft());
            screen.saveDraft();
            compare(screen.validationText, "");
            compare(storedLists()[0].name, "Mine");
            compare(storedLists()[0].defaultDwellMs, 900);
            // What is there now is what the next edit begins with.
            screen.setDraft("defaultDwellMs", 1000);
            screen.saveDraft();
            compare(screen.validationText, "");
            compare(storedLists()[0].defaultDwellMs, 1000);
        }

        function test_scan_list_is_added_once_data() {
            return [{tag: "once more", closed: false}, {tag: "closed in between", closed: true}];
        }
        function test_scan_list_is_added_once(data) {
            var screen = form("ScanListScreen.qml");
            freshList(screen);
            sharedFolder.setUncertain(true);
            screen.saveDraft();
            sharedFolder.setUncertain(false);
            verify(screen.validationText.length > 0);
            compare(storedLists().length, 1);
            var entry = storedLists()[0].entries[0].uid;
            if (data.closed)
                freshList(screen);
            // One that the other program added since is not the one that was saved.
            var lists = storedLists();
            lists.push({uid: "0e0e0e0e-0000-4000-8000-000000000001", name: "Theirs"});
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(lists)));
            sharedFolder.lookAgain();
            screen.setDraft("name", "Evening two");
            screen.saveDraft();
            verify(scanLists.lastSave().ok, scanLists.lastSave().text);
            compare(storedLists().length, data.closed ? 3 : 2);
            compare(storedLists()[data.closed ? 2 : 0].name, "Evening two");
            compare(storedLists()[0].entries[0].uid, entry);
            compare(screen.editUid, storedLists()[data.closed ? 2 : 0].uid);
        }
    }
}
