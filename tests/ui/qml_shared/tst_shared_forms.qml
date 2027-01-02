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
            sharedFolder.endSession(); // of a start here, whose host has no decoder that gives the files back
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

        // A name that is set back after a save that nobody could tell the end of is a change, and the session that runs is
        // found whatever row its system has by then.
        function test_wizard_goes_on_from_what_it_saved() {
            testContext.useLifecycleHost(true);
            for (var name of ["First", "County", "Last"])
                verify(savedSystems.add(Object.assign({}, tc.usb, {name: name, sourceType: "rtltcp", host: "radio.example", port: 1234})));
            var uid = savedSystems.get(1).uid;
            var main = form("Main.qml");
            main.requestActivate();
            main.startSystem(1);
            testContext.setLifecyclePhase(2);
            compare(main.sessionSavedSystemUid, uid);
            var wizard = findChild(main, "wizardScreen");
            wizard.openForEdit(1);
            main.wizardOpen = true;
            wizard.nameText = "Night";
            sharedFolder.setUncertain(true, true);
            wizard.commit();
            sharedFolder.setUncertain(false);
            verify(wizard.saveProblem.length > 0);
            var systems = stored();
            compare(systems[1].name, "Night");
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(systems.slice(1))));
            wizard.nameText = "County";
            wizard.bwText = "24";
            wizard.commit();
            verify(savedSystems.lastSave().ok, savedSystems.lastSave().text);
            compare(stored()[0].name, "County", "the name that was set back is lost");
            compare(savedSystems.rowForUid(uid), 0);
            compare(main.sessionSystem.uid, uid, "the session is another system");
            compare(main.sessionSystem.name, "County");
            compare(main.sessionSystem.bandwidthKhz, 24, "the session does not follow its system");
            compare(main.sessionSavedSystemUid, uid);
        }

        // New systems arrived, and the other program removed all of them before their form asked once more: that is no
        // failure, and there is none to go on with.
        function test_saved_systems_that_are_all_gone_data() {
            return [{tag: "one", sites: 0}, {tag: "the sites of an import", sites: 2}];
        }
        function test_saved_systems_that_are_all_gone(data) {
            testContext.useLifecycleHost(true);
            var main = form("Main.qml");
            var wizard = findChild(main, "wizardScreen");
            wizard.openForAdd(false);
            main.wizardOpen = true;
            wizard.sourceType = "usb";
            wizard.freqText = "450";
            wizard.nameText = "New";
            if (data.sites) {
                var rows = [];
                for (var id = 1; id <= data.sites; ++id)
                    rows.push({name: "County", siteName: "Site " + id, freqMhz: "85" + id, decodeFlag: "-ft", trunking: true,
                               rrSid: 12, rrSiteId: id});
                wizard.applyRadioReference({ok: true, rows: rows});
            }
            var saved = createTemporaryObject(spy, root, {target: wizard, signalName: "saved"});
            sharedFolder.setUncertain(true, true);
            wizard.commit();
            sharedFolder.setUncertain(false);
            compare(saved.count, 0);
            compare(stored().length, Math.max(1, data.sites));
            // Another form finds that they arrived; then they are removed, and seen to be by one more save.
            verify(savedSystems.add(tc.usb), savedSystems.lastSave().text);
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(stored().slice(-1))));
            sharedFolder.lookAgain();
            verify(savedSystems.update(0, {name: "Other"}), savedSystems.lastSave().text);
            wizard.commit();
            compare(saved.count, 1, wizard.saveProblem);
            compare(saved.signalArguments[0][0], "");
            verify(!main.wizardOpen);
            compare(stored().length, 1);
            compare(stored()[0].name, "Other");
            compare(savedSystems.count, 1);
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
            sharedFolder.setUncertain(true, true);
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
            compare(saved.signalArguments[0][0], stored()[data.closed ? 1 : 0].uid);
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

        // Another program changed the same under a form: each answer of the question, for the system and the scan list.
        function test_clash_data() {
            return [
                {tag: "system, keep", form: "WizardScreen.qml", dialog: "wizard", answer: "clashKeep", now: "Theirs", open: true},
                {tag: "system, theirs", form: "WizardScreen.qml", dialog: "wizard", answer: "clashTheirs", now: "Theirs", open: true},
                {tag: "system, mine", form: "WizardScreen.qml", dialog: "wizard", answer: "clashMine", now: "Mine", open: false},
                {tag: "list, keep", form: "ScanListScreen.qml", dialog: "scanList", answer: "clashKeep", now: "Theirs", open: true},
                {tag: "list, theirs", form: "ScanListScreen.qml", dialog: "scanList", answer: "clashTheirs", now: "Theirs", open: true},
                {tag: "list, mine", form: "ScanListScreen.qml", dialog: "scanList", answer: "clashMine", now: "Mine", open: false}
            ];
        }
        // The form @p file on the one record that there is, which another program gives @p theirs, or removes for null, and
        // in which the user types a name and saves. {screen, name(), save(), saved} of it.
        function clashing(file, theirs) {
            var screen = form(file);
            var isList = file === "ScanListScreen.qml";
            var store = isList ? "library/scan_lists.json" : "library/saved_systems.json";
            if (isList) {
                freshList(screen);
                screen.saveDraft();
                screen.openFor(0);
            } else {
                addSystem();
                screen.openForEdit(0);
            }
            var was = JSON.parse(sharedFolder.read(store));
            verify(sharedFolder.write(store, JSON.stringify(theirs ? [Object.assign({}, was[0], theirs)] : [])));
            var spy = createTemporaryQmlObject("import QtTest; SignalSpy {}", root);
            spy.target = screen;
            spy.signalName = "saved";
            if (isList)
                screen.setDraft("name", "Mine");
            else
                screen.nameText = "Mine";
            var out = {
                screen: screen,
                spy: spy,
                was: was[0],
                dialog: findChild(screen, isList ? "scanListClashDialog" : "wizardClashDialog"),
                discard: findChild(screen, isList ? "scanListDiscardDialog" : "wizardDiscardDialog"),
                name: function () { return isList ? screen.draft.name : screen.nameText; },
                save: function () { isList ? screen.saveDraft() : screen.commit(); },
                stored: function () { return JSON.parse(sharedFolder.read(store)); }
            };
            out.save();
            return out;
        }
        function test_clash(data) {
            var it = clashing(data.form, {name: "Theirs", groupCsvPath: "/theirs.csv"});
            verify(it.dialog.visible, "nothing is asked");
            compare(findChild(it.dialog, "clashTitle").text, "Another program changed this too: name (now Theirs).");
            verify(findChild(it.dialog, "clashKeep").activeFocus, "the first answer changes nothing");
            compare(it.dialog.announced, findChild(it.dialog, "clashTitle").text + "\n" + findChild(it.dialog, "clashMessage").text);
            findChild(it.dialog, data.answer).clicked();
            verify(!it.dialog.visible);
            if (data.answer === "clashTheirs") {
                verify(it.discard.visible, "what was typed is gone without a word");
                compare(it.name(), "Mine");
                findChild(it.discard, "discardDialogDiscard").clicked();
                compare(it.name(), "Theirs");
                verify(!it.screen.hasUnsavedDraft());
            } else {
                compare(it.name(), "Mine");
            }
            compare(it.stored()[0].name, data.now);
            compare(it.stored()[0].groupCsvPath, "/theirs.csv");
            compare(it.spy.count, data.open ? 0 : 1);
            if (data.answer !== "clashKeep")
                return;
            // Saved once more it is the same question.
            it.save();
            verify(it.dialog.visible);
            compare(it.dialog.announcements, 2, "it is not read out again");
            compare(it.stored()[0].name, "Theirs");
        }

        // Theirs is opened only when it is there, and in the library that the form is from: else what was typed stays.
        function test_theirs_is_not_to_be_had_data() {
            var out = [];
            for (var form of ["WizardScreen.qml", "ScanListScreen.qml"])
                for (var what of ["removed", "other library", "busy", "busy, and nothing changed"])
                    out.push({tag: form + ", " + what, form: form, what: what});
            return out;
        }
        function test_theirs_is_not_to_be_had(data) {
            var it = clashing(data.form, {name: "Theirs"});
            findChild(it.dialog, "clashTheirs").clicked();
            verify(it.discard.visible);
            var store = data.form === "WizardScreen.qml" ? "library/saved_systems.json" : "library/scan_lists.json";
            var mark = sharedFolder.read("library/mark");
            var said = "This was removed meanwhile.";
            if (data.what === "removed") {
                // Another one is in its row.
                verify(sharedFolder.write(store, JSON.stringify([Object.assign({}, it.was, {uid: "0a0b0c0d-0000-4000-8000-0000000000bb", name: "Other"})])));
            } else if (data.what === "other library") {
                verify(sharedFolder.write("library/mark", "0b0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d"));
                said = "Your lists were replaced. Nothing was changed. Choose again.";
            } else {
                if (data.what === "busy")
                    verify(sharedFolder.write(store, JSON.stringify([Object.assign({}, it.was, {name: "Theirs again"})])));
                sharedFolder.setBusy(true);
                said = "Another program is using your lists right now. Nothing was changed. Try again.";
            }
            findChild(it.discard, "discardDialogDiscard").clicked();
            sharedFolder.setBusy(false);
            verify(!it.dialog.visible && !it.discard.visible);
            compare(data.form === "WizardScreen.qml" ? it.screen.saveProblem : it.screen.validationText, said);
            compare(it.name(), "Mine");
            verify(sharedFolder.write("library/mark", mark));
            sharedFolder.lookAgain();
        }

        // It is not there any more: the form says so and stays with what was typed. There is nothing to choose.
        function test_removed_under_a_form_data() {
            return [{tag: "system", form: "WizardScreen.qml"}, {tag: "list", form: "ScanListScreen.qml"}];
        }
        function test_removed_under_a_form(data) {
            var it = clashing(data.form, null);
            verify(!it.dialog.visible);
            compare(data.form === "WizardScreen.qml" ? it.screen.saveProblem : it.screen.validationText, "This was removed meanwhile.");
            compare(it.name(), "Mine");
            compare(it.stored().length, 0);
            compare(it.spy.count, 0);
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
            sharedFolder.setUncertain(true, true);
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

        // A system that scan lists need goes only after a second question, which names them, and which is asked again when
        // they are others by then.
        function needList(number) {
            var lists = sharedFolder.exists("library/scan_lists.json") ? storedLists() : [];
            lists.push({uid: "0f0f0f0f-0000-4000-8000-00000000000" + number, name: "Evening " + number,
                        entries: [{uid: "0f0f0f0f-0000-4000-8000-00000000001" + number, kind: "system", enabled: true, systemUid: savedSystems.get(0).uid}]});
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(lists)));
        }
        function test_removal_names_the_lists_data() {
            return [{tag: "home", file: "HomeScreen.qml", dialog: "removeSystemConfirm"},
                    {tag: "site chooser", file: "SiteChooserSheet.qml", dialog: "siteRemoveConfirm"}];
        }
        function test_removal_names_the_lists(data) {
            testContext.useLifecycleHost(true);
            var uid = addSystem();
            needList(1);
            var screen = form(data.file);
            var dialog = findChild(screen, data.dialog);
            verify(dialog !== null);
            if (data.tag === "home") {
                dialog.openFor(0);
            } else {
                verify(savedSystems.update(0, {rrSid: 12, rrSiteId: 3, siteName: "North"}));
                screen.sessionState = 0;
                screen.openFor(0);
                dialog.openFor(uid);
            }
            var title = dialog.title;
            compare(dialog.reason, "");
            dialog.confirm();
            verify(dialog.visible, "no second question");
            compare(dialog.title, title);
            compare(dialog.reason, "The scan list Evening 1 uses County. It cannot start until County is taken out of it or switched off there.");
            compare(dialog.error, "");
            needList(2);
            dialog.confirm();
            verify(dialog.visible, "removed from a list that nobody was told of");
            verify(dialog.reason.indexOf("2 scan lists use County.") === 0, dialog.reason);
            compare(dialog.reason.split("\n").slice(1).join(), "Evening 1,Evening 2");
            for (var number of [3, 4, 5, 6, 7])
                needList(number);
            dialog.confirm();
            compare(dialog.reason.split("\n").slice(1).join(), "Evening 1,Evening 2,Evening 3,Evening 4,Evening 5,and 2 more");
            compare(dialog.announced, dialog.reason + "\n" + title);
            compare(savedSystems.count, 1);
            dialog.confirm();
            verify(!dialog.visible);
            compare(savedSystems.count, 0);
            compare(storedLists().length, 7);
        }

        // What a form says is the library's sentence.
        function test_what_is_said_data() {
            return [{tag: "refused", uncertain: false, said: "Another program changed this too. Nothing was changed here."},
                    {tag: "uncertain", uncertain: true, said: "The system reported an error, and it cannot be told whether this was saved. Look before you save it again."}];
        }
        function test_what_is_said(data) {
            testContext.useLifecycleHost(true);
            addSystem();
            var wizard = form("WizardScreen.qml");
            wizard.openForEdit(0);
            var home = form("HomeScreen.qml");
            var dialog = findChild(home, "removeSystemConfirm");
            dialog.openFor(0);
            if (data.uncertain)
                sharedFolder.setUncertain(true, true);
            else
                otherSaves({name: "Theirs"});
            wizard.nameText = "Mine";
            wizard.commit();
            compare(wizard.saveProblem, data.said);
            if (data.uncertain) {
                // The next save finds that it arrived, and has nothing left to do.
                sharedFolder.setUncertain(false);
                wizard.commit();
                verify(savedSystems.lastSave().ok, savedSystems.lastSave().text);
                compare(stored()[0].name, "Mine");
                dialog.openFor(0);
                sharedFolder.setUncertain(true, true);
            }
            dialog.confirm();
            var error = findChild(home, "systemRemovalError");
            compare(error.visible, data.uncertain);
            if (!data.uncertain)
                return;
            compare(error.title, "System may be removed");
            compare(error.message, data.said);
        }

        // What goes is what the question was about: changed meanwhile, it is asked again about what is there now, which is
        // read out, with the focus off the action.
        function test_removal_of_what_was_asked_data() {
            return [{tag: "home", file: "HomeScreen.qml", dialog: "removeSystemConfirm"},
                    {tag: "scan list", file: "HomeScreen.qml", dialog: "removeScanListConfirm"},
                    {tag: "site chooser", file: "SiteChooserSheet.qml", dialog: "siteRemoveConfirm"}];
        }
        function test_removal_of_what_was_asked(data) {
            testContext.useLifecycleHost(true);
            var list = data.tag === "scan list";
            var uid = addSystem();
            verify(savedSystems.update(0, {rrSid: 12, rrSiteId: 3, siteName: "North"}));
            verify(scanLists.add(Object.assign(scanLists.newDraft(), {name: "County"})));
            var screen = form(data.file);
            var dialog = findChild(screen, data.dialog);
            if (data.tag === "site chooser") {
                screen.sessionState = 0;
                screen.openFor(0);
            }
            dialog.openFor(data.tag === "site chooser" ? uid : 0);
            if (list)
                otherSavesList({name: "Theirs"});
            else
                otherSaves({name: "Theirs", siteName: "Theirs"});
            dialog.confirm();
            verify(dialog.visible, "gone without a question");
            compare(dialog.reason, "Another program changed this too. Nothing was changed here.");
            compare(dialog.title, "Remove Theirs?");
            compare(dialog.announced, dialog.reason + "\nRemove Theirs?");
            verify(findChild(dialog, "confirmCancelButton").activeFocus, "the focus is on the action");
            compare((list ? scanLists : savedSystems).count, 1);
            dialog.confirm();
            verify(!dialog.visible);
            compare((list ? scanLists : savedSystems).count, 0);
        }
        function otherSavesList(fields) {
            var lists = storedLists();
            Object.assign(lists[0], fields);
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(lists)));
            sharedFolder.lookAgain();
        }
        function test_removal_from_the_editor() {
            verify(scanLists.add(Object.assign(scanLists.newDraft(), {name: "Evening"})));
            var screen = form("ScanListScreen.qml");
            var closed = createTemporaryObject(spy, root, {target: screen, signalName: "closed"});
            screen.openFor(0);
            screen.setDraft("name", "Only typed");
            var dialog = findChild(screen, "scanListRemoveDialog");
            findChild(screen, "scanRemoveList").clicked();
            compare(dialog.title, "Remove Evening?");
            otherSavesList({name: "Theirs"});
            var confirm = findChild(dialog, "confirmActionButton");
            confirm.clicked();
            verify(dialog.visible);
            compare(dialog.announced, "Another program changed this too. Nothing was changed here.\nRemove Theirs?");
            verify(findChild(dialog, "confirmCancelButton").activeFocus);
            compare(closed.count, 0);
            confirm.clicked();
            compare(closed.count, 1);
            compare(scanLists.count, 0);
        }

        // On a short screen why it is asked again is in view, and the question with it, though the focus is below them.
        function test_second_question_is_in_view() {
            testContext.useLifecycleHost(true);
            addSystem();
            needList(1);
            root.height = 240;
            var dialog = findChild(form("HomeScreen.qml"), "removeSystemConfirm");
            dialog.openFor(0);
            dialog.confirm();
            verify(findChild(dialog, "confirmCancelButton").activeFocus);
            var scroll = findChild(dialog, "modalSheetScroll");
            function isShown(item) {
                var y = item.mapToItem(scroll, 0, 0).y;
                return y >= 0 && y + item.height <= scroll.height;
            }
            wait(100); // the sheet reveals what has the focus once it has its size
            verify(scroll.contentHeight > scroll.height, "all of it is in view");
            verify(isShown(findChild(dialog, "confirmReason")), "the reason is out of view");
            verify(isShown(findChild(dialog, "confirmTitle")), "the question is out of view");
            verify(findChild(dialog, "confirmReason").mapToItem(scroll, 0, 0).y < findChild(dialog, "confirmTitle").mapToItem(scroll, 0, 0).y);
            var action = findChild(dialog, "confirmActionButton");
            action.forceActiveFocus();
            tryVerify(function () { return isShown(action); });
            compare(dialog.waitsOn, null);
            dialog.cancel();
            dialog.openFor(0);
            compare(dialog.reason, "", "the first question says why");
            root.height = 900;
        }

        // A save that is refused has the site it was for, whatever row has the place by then.
        function test_avoid_is_told_beside_its_site() {
            testContext.useLifecycleHost(true);
            addSystem();
            for (var id of [3, 4])
                verify(savedSystems.add(Object.assign({}, tc.usb, {rrSid: 12, rrSiteId: id, siteName: "Site " + id})));
            var sheet = form("SiteChooserSheet.qml");
            sheet.openFor(1);
            var uid = savedSystems.get(1).uid;
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(stored().slice(1))));
            sharedFolder.setBusy(true);
            sheet.setAvoid(1, true);
            sharedFolder.setBusy(false);
            sharedFolder.lookAgain();
            compare(savedSystems.rowForUid(uid), 0);
            compare(sheet.avoidFailedUid, uid);
        }

        // Its row stays while the systems cannot be read, and says it. One that is gone by then has none: the sheet says it.
        function test_avoid_is_told_without_its_site() {
            testContext.useLifecycleHost(true);
            addSystem();
            for (var id of [3, 4])
                verify(savedSystems.add(Object.assign({}, tc.usb, {rrSid: 12, rrSiteId: id, siteName: "Site " + id})));
            var sheet = form("SiteChooserSheet.qml");
            sheet.openFor(1);
            var line = findChild(sheet, "siteAvoidLost");
            sharedFolder.setUncertain(true, true);
            sheet.setAvoid(1, true);
            sharedFolder.setUncertain(false);
            verify(savedSystems.unreadable);
            compare(sheet.avoidFailedUid, savedSystems.get(1).uid);
            verify(!line.visible, "it is said twice");
            var others = stored();
            others.splice(1, 1);
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(others)));
            sharedFolder.lookAgain();
            compare(line.text, "The system reported an error, and it cannot be told whether this was saved. Look before you save it again.");
            verify(line.visible);
        }

        // Nothing that is remembered of the lists goes while they cannot be read, or not all of them: at the start, and when
        // they are read again. One that is not in a whole list is gone: the next start leaves it out, and nothing is
        // written for that.
        function test_companions_outlast_an_unread_list() {
            testContext.useLifecycleHost(true);
            for (var name of ["Evening", "Night"])
                verify(scanLists.add(Object.assign(scanLists.newDraft(), {name: name})));
            var both = [scanLists.get(0).uid, scanLists.get(1).uid];
            var whole = sharedFolder.read("library/scan_lists.json");
            prefs.rememberStarted("scan", both[0], both);
            compare(prefs.lastSave().ok, true, prefs.lastSave().text);
            sharedFolder.loseLists();
            var main = createTemporaryQmlObject("import QtQuick; Loader {}", root);
            main.source = uiDir + "/Main.qml";
            verify(main.item !== null);
            compare(prefs.lastStartedCompanions.join(), both.join());
            sharedFolder.lookAgain();
            compare(prefs.lastStartedCompanions.join(), both.join());
            sharedFolder.loseLists();
            sharedFolder.lookAgain();
            compare(prefs.lastStartedCompanions.join(), both.join());
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify([JSON.parse(whole)[0], 5])));
            sharedFolder.lookAgain();
            compare(scanLists.count, 1);
            compare(prefs.lastStartedCompanions.join(), both.join());
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify([JSON.parse(whole)[0]])));
            sharedFolder.lookAgain();
            compare(prefs.lastStartedCompanions.join(), both.join());
            compare(main.item.scanListsByUid(prefs.lastStartedCompanions).length, 1);
        }

        // A start of what the other program changed since is refused with the library's sentence. It is not the last one that
        // was started, and the next one is of what is there now.
        function test_start_of_what_changed() {
            testContext.useLifecycleHost(true);
            var uid = addSystem();
            prefs.onboardingDone = true;
            var main = createTemporaryQmlObject("import QtQuick; Loader {}", root);
            main.source = uiDir + "/Main.qml";
            verify(main.item !== null);
            prefs.lastStartedUid = "another";
            prefs.acceptedStartUid = "another";
            var systems = stored();
            systems[0].name = "Theirs";
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(systems)));
            main.item.startSystem(0);
            compare(main.item.startError, "It was changed meanwhile. Start it again.");
            verify(!decoderHost.sessionActive);
            compare(prefs.acceptedStartUid, "another");
            compare(prefs.lastStartedUid, "another");
            compare(savedSystems.get(0).name, "Theirs");
            main.item.startSystem(0);
            compare(main.item.startError, "");
            verify(decoderHost.sessionActive);
            compare(prefs.acceptedStartUid, uid);
            decoderHost.stop();
        }

        readonly property string targets: "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\nnorth,dmr-conventional,460500000,,,,\n"
        // Play of a list whose target file went with the other program's change: that it was changed is said, and not what
        // the file of before is like. The next press is for what is there now.
        function test_play_of_a_list_with_another_file() {
            testContext.useLifecycleHost(true);
            var record = "kind = targets\nsid = 0\nrows = 1 0\n";
            verify(sharedFolder.put("a.csv", tc.targets, record));
            verify(scanLists.add(Object.assign(scanLists.newDraft(), {name: "Evening"})));
            var lists = storedLists();
            Object.assign(lists[0], {isDraft: false, sourceType: "usb", targetSource: "csv", targetsCsvPath: sharedFolder.path("imports/a.csv")});
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(lists)));
            sharedFolder.lookAgain();
            prefs.onboardingDone = true;
            var main = createTemporaryQmlObject("import QtQuick; Loader {}", root);
            main.source = uiDir + "/Main.qml";
            verify(main.item !== null);
            lists[0].targetsCsvPath = sharedFolder.path("imports/b.csv");
            verify(sharedFolder.put("b.csv", tc.targets, record));
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(lists)));
            verify(sharedFolder.remove("a.csv"));
            main.item.startScanList(0);
            compare(main.item.startError, "It was changed meanwhile. Start it again.");
            verify(!decoderHost.sessionActive);
            main.item.startScanList(0);
            compare(main.item.startError, "");
            verify(decoderHost.sessionActive);
            decoderHost.stop();
        }

        // Why an opened list is not there is the library's to say: removed, or not all of them could be read.
        function test_scan_list_that_is_not_there_data() {
            return [{tag: "removed", left: [], said: "This was removed meanwhile."},
                    {tag: "damaged", left: [5], said: "Your lists cannot be read now. Nothing was changed."}];
        }
        function test_scan_list_that_is_not_there(data) {
            var screen = form("ScanListScreen.qml");
            freshList(screen);
            screen.saveDraft();
            screen.openFor(0);
            verify(sharedFolder.write("library/scan_lists.json", JSON.stringify(data.left)));
            sharedFolder.lookAgain();
            screen.setDraft("name", "Mine");
            screen.saveDraft();
            compare(screen.validationText, data.said);
        }

        // The lists could not be read after an edit: Save reads them again.
        function test_scan_list_from_unread_lists() {
            var screen = form("ScanListScreen.qml");
            freshList(screen);
            screen.saveDraft();
            screen.openFor(0);
            screen.setDraft("name", "Mine");
            sharedFolder.loseLists();
            verify(scanLists.unreadable);
            screen.saveDraft();
            compare(screen.validationText, "");
            compare(storedLists()[0].name, "Mine");
            compare(screen.editUid, storedLists()[0].uid);
        }

        // The lists could not be read while the question was open: it is about a record, which goes all the same.
        function test_removal_from_unread_lists_data() {
            return [{tag: "home", file: "HomeScreen.qml", dialog: "removeSystemConfirm"},
                    {tag: "scan list", file: "HomeScreen.qml", dialog: "removeScanListConfirm"},
                    {tag: "site chooser", file: "SiteChooserSheet.qml", dialog: "siteRemoveConfirm"}];
        }
        function test_removal_from_unread_lists(data) {
            testContext.useLifecycleHost(true);
            var model = data.tag === "scan list" ? scanLists : savedSystems;
            var uid = addSystem();
            verify(savedSystems.update(0, {rrSid: 12, rrSiteId: 3, siteName: "North"}));
            verify(scanLists.add(Object.assign(scanLists.newDraft(), {name: "Evening"})));
            var screen = form(data.file);
            var dialog = findChild(screen, data.dialog);
            if (data.tag === "site chooser") {
                screen.sessionState = 0;
                screen.openFor(0);
            }
            dialog.openFor(data.tag === "site chooser" ? uid : 0);
            sharedFolder.loseLists();
            verify(model.unreadable);
            dialog.confirm();
            verify(!dialog.visible);
            verify(!model.unreadable);
            compare(model.count, 0);
        }
    }
}
