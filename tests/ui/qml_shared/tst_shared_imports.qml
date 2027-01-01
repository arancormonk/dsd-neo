// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Imported files while the terminal program has the same ones: the list follows what it does and keeps its place, an
// import whose record cannot be read says so, and an error is never an empty list.
Item {
    id: root

    width: 420
    height: 900

    Loader {
        id: screenLoader

        anchors.fill: parent
        source: uiDir + "/ImportsScreen.qml"
    }

    TestCase {
        id: tc

        name: "SharedImports"
        when: windowShown

        readonly property string group: "id,mode,name\n1001,A,Dispatch\n"
        readonly property string own: "kind = group\nsid = 0\nrows = 1 0\nimported_at = 1700000000\n"
        readonly property string unread: "The imported files could not be read. Nothing was changed."
        property var screen: null

        function initTestCase() {
            tc.screen = screenLoader.item;
            verify(tc.screen !== null, "ImportsScreen.qml failed to load");
            verify(importedFiles.shared, "the files are not shared");
            sharedFolder.setBusy(false);
        }

        function init() {
            verify(sharedFolder.clear());
            tc.screen.notice = "";
            awaitCount(0);
        }

        // The screen is open, so the list follows by itself.
        function awaitCount(count) {
            tryVerify(function () {
                return importedFiles.count === count && importedFiles.listed && importedFiles.readError === "";
            }, 20000, "the list did not follow");
        }
        function putMany(count) {
            for (var i = 0; i < count; i++)
                verify(sharedFolder.put("m" + (10 + i) + ".csv", tc.group, tc.own));
            awaitCount(count);
        }
        function list() {
            return findChild(tc.screen, "importedFilesList");
        }
        function card(name) {
            var view = list();
            for (var i = 0; i < view.count; i++) {
                var item = view.itemAtIndex(i);
                if (item && item.name === name)
                    return item;
            }
            return null;
        }

        function test_rows_put_in_above_keep_the_place() {
            putMany(30);
            var view = list();
            view.positionViewAtIndex(12, ListView.Beginning);
            waitForRendering(view);
            tryVerify(function () { return card("m24.csv") !== null; }, 5000, "the row is not on the screen");
            var focused = card("m24.csv");
            focused.node.forceActiveFocus();
            verify(focused.node.activeFocus, "the row does not take the keyboard");
            var place = focused.mapToItem(view, 0, 0).y;
            verify(sharedFolder.put("a.csv", tc.group, tc.own) && sharedFolder.put("b.csv", tc.group, tc.own));
            awaitCount(32);
            waitForRendering(view);
            compare(focused.name, "m24.csv");
            verify(focused.node.activeFocus, "the keyboard lost its place");
            fuzzyCompare(focused.mapToItem(view, 0, 0).y, place, 1);
        }

        function test_unreadable_says_so_and_offers_nothing() {
            verify(sharedFolder.put("damaged.csv", tc.group, "sid = 1\n"));
            awaitCount(1);
            tryVerify(function () { return card("damaged.csv") !== null; }, 5000, "the row has no card");
            var row = card("damaged.csv");
            compare(findChild(row, "importsFileSummary").text, "damaged.csv cannot be read.");
            compare(row.node.Accessible.name, "damaged.csv");
            compare(row.node.Accessible.description, "damaged.csv cannot be read.");
            row.activate();
            var actions = findChild(tc.screen, "importsActionSheet");
            verify(actions.visible);
            verify(!findChild(actions, "updateFromFileButton").visible);
            verify(!findChild(actions, "refreshFromRadioReferenceButton").visible);
            testContext.setHostRunning(true);
            compare(buttons(actions, "Apply to running session").length, 0);
            actions.visible = false;
            verify(sharedFolder.put("good.csv", tc.group, tc.own));
            awaitCount(2);
            tryVerify(function () { return card("good.csv") !== null; }, 5000, "the row has no card");
            card("good.csv").activate();
            compare(buttons(actions, "Apply to running session").length, 1);
            actions.visible = false;
        }

        function test_an_error_is_no_empty_list() {
            var line = findChild(tc.screen, "importsNotice");
            var empty = findChild(tc.screen, "importsEmptyMessage");
            verify(empty.visible, "an empty list is not said to be empty");
            verify(sharedFolder.setReadable(false));
            tryVerify(function () { return line.visible; }, 20000, "the error is not said");
            compare(line.text, tc.unread);
            compare(line.Accessible.role, Accessible.AlertMessage);
            verify(!empty.visible, "an error looks like an empty list");
            verify(sharedFolder.setReadable(true));
            tryVerify(function () { return !line.visible && empty.visible; }, 20000, "the error stays");

            putMany(2);
            tc.screen.notice = "Imported";
            verify(sharedFolder.setReadable(false));
            tryCompare(line, "text", "Imported\n" + tc.unread, 20000);
            compare(list().count, 2);
            verify(sharedFolder.setReadable(true));
            tryCompare(line, "text", "Imported", 20000);
        }

        function pickerScreen(file) {
            screenLoader.item.visible = false;
            var loader = createTemporaryQmlObject("import QtQuick; Loader { anchors.fill: parent }", root);
            loader.source = uiDir + "/" + file;
            verify(loader.item !== null, file + " failed to load");
            return loader.item;
        }
        function cleanup() {
            testContext.setHostRunning(false);
            screenLoader.item.visible = true;
        }

        // A list of another kind that comes meanwhile takes nothing from under the keyboard; one of this kind shows.
        function test_wizard_picker_keeps_its_rows() {
            putMany(2);
            var wizard = pickerScreen("WizardScreen.qml");
            wizard.openForAdd(false);
            wizard.pickerTarget = "group";
            var sheet = findChild(wizard, "wizardCsvSheet");
            sheet.visible = true;
            compare(sheet.entries.length, 2);
            var shown = sheet.entries;
            verify(sharedFolder.put("a.csv", "channel,frequency\n1,450000000\n", "kind = chan\nsid = 0\nrows = 1 0\n"));
            awaitCount(3);
            verify(sheet.entries === shown, "the rows were built anew");
            verify(sharedFolder.put("b.csv", tc.group, tc.own));
            awaitCount(4);
            compare(sheet.entries.map(function (entry) { return entry.name; }), ["b.csv", "m10.csv", "m11.csv"]);
        }

        // What was chosen stays chosen when a row comes in above it.
        function test_scan_list_choice_stays_with_its_file_data() {
            return [
                {tag: "targets", picker: "scanTargetCsvPicker", field: "targetsCsvPath", kind: "targets"},
                {tag: "talkgroups", picker: "scanFile_groupCsvPath", field: "groupCsvPath", kind: "group"}
            ];
        }
        function test_scan_list_choice_stays_with_its_file(data) {
            var record = "kind = " + data.kind + "\nsid = 0\nrows = 1 0\n";
            verify(sharedFolder.put("m.csv", tc.group, record) && sharedFolder.put("n.csv", tc.group, record));
            awaitCount(2);
            var screen = pickerScreen("ScanListScreen.qml");
            screen.draft = Object.assign({}, screen.draft, {targetSource: "csv"});
            var picker = findChild(screen, data.picker);
            // As a user does: an assignment would end the binding that is under test.
            for (var up = picker.parent; up; up = up.parent)
                up.visible = true;
            picker.forceActiveFocus();
            keyClick(Qt.Key_Down);
            keyClick(Qt.Key_Down);
            compare(picker.currentText, "n.csv");
            compare(screen.draft[data.field], sharedFolder.path("imports/n.csv"));
            verify(sharedFolder.put("a.csv", tc.group, record));
            awaitCount(3);
            compare(picker.currentText, "n.csv");
            compare(screen.draft[data.field], sharedFolder.path("imports/n.csv"));
            // The list can have the path in another form than the folder gives it.
            screen.setDraft(data.field, sharedFolder.path("imports/../imports/m.csv"));
            compare(picker.currentText, "m.csv");
            // On macOS a letter with its mark is one sign or two, and the file is the same.
            if (Qt.platform.os !== "osx")
                return;
            for (var name of ["Caf\u00e9.csv", "Cafe\u0301.csv"]) {
                verify(sharedFolder.put(name, tc.group, record));
                awaitCount(4);
                for (var form of ["Caf\u00e9.csv", "Cafe\u0301.csv"]) {
                    screen.setDraft(data.field, sharedFolder.path("imports/" + form));
                    compare(picker.currentText.normalize("NFC"), "Caf\u00e9.csv");
                }
                verify(sharedFolder.remove(name));
                awaitCount(3);
            }
        }

        // Said where the user looks: in the sheet that is open, also over files that were listed before.
        function test_profile_editor_says_why_it_has_no_files() {
            verify(sharedFolder.put("k.csv", tc.keys, tc.keysRecord));
            awaitCount(1);
            var profile = pickerScreen("DecryptionProfileEditor.qml");
            profile.open("", "dmr");
            var note = findChild(profile, "choiceSheetNote");
            verify(sharedFolder.setReadable(false));
            tryCompare(importedFiles, "readError", tc.unread, 20000);
            profile.chooseFile("Imported key collection", "keys", ["keysDec", "keysHex"], [], function () {});
            verify(note.visible);
            compare(note.text, tc.unread);
            compare(note.Accessible.role, Accessible.AlertMessage);
            compare(buttons(profile, "k.csv").length, 1);
            compare(profile.errorText, "");
            verify(sharedFolder.setReadable(true));
            tryVerify(function () { return !note.visible; }, 20000, "the error stays");
            buttons(profile, "k.csv")[0].clicked();
            // What is no file can be chosen whatever is known of the files.
            verify(sharedFolder.setReadable(false));
            tryCompare(importedFiles, "readError", tc.unread, 20000);
            var chosen = "nothing";
            profile.chooseFile("DMR talkgroup overrides", "mapping", ["dmrTgKeys"], ["Manage overrides here"], function (file) {
                chosen = file;
            });
            compare(note.text, tc.unread);
            buttons(profile, "Manage overrides here")[0].clicked();
            compare(chosen, null);
            verify(sharedFolder.setReadable(true));
            tryCompare(importedFiles, "readError", "", 20000);
        }

        // The visible buttons below @p item that say @p text.
        function buttons(item, text) {
            var found = [];
            for (var i = 0; i < item.children.length; i++) {
                var child = item.children[i];
                if (child.visible && child.text === text && child.clicked)
                    found.push(child);
                found = found.concat(buttons(child, text));
            }
            return found;
        }

        // The rows of @p name as another program leaves them, and the wait until the window has seen it.
        function replaceWith(name, text, record) {
            var before = importedFiles.markOf(sharedFolder.path("imports/" + name));
            verify(before.length > 0);
            verify(sharedFolder.put(name, text, record));
            tryVerify(function () {
                return importedFiles.markOf(sharedFolder.path("imports/" + name)) !== before;
            }, 20000, "the window did not see the new file");
        }

        readonly property string changed: "This file changed meanwhile. Look at it again."
        readonly property string keys: "id,key\n1,12345\n"
        readonly property string keysRecord: "kind = keysDec\nsid = 0\nrows = 1 0\n"

        function test_profile_takes_the_file_that_was_shown() {
            verify(sharedFolder.put("k.csv", tc.keys, tc.keysRecord));
            awaitCount(1);
            var profile = pickerScreen("DecryptionProfileEditor.qml");
            profile.open("", "dmr");
            var chosen = [];
            function choose() {
                profile.chooseFile("Imported key collection", "keys", ["keysDec"], [], function (file) { chosen.push(file.path); });
            }
            // It is another one while the choice is open, and the window has not looked since.
            choose();
            verify(sharedFolder.put("k.csv", "id,key\n1,54321\n", tc.keysRecord));
            buttons(profile, "k.csv")[0].clicked();
            compare(chosen, []);
            compare(profile.errorText, tc.changed);
            // A file that comes while the choice is open is in it.
            choose();
            verify(sharedFolder.put("j.csv", tc.keys, tc.keysRecord));
            tryVerify(function () { return buttons(profile, "j.csv").length === 1; }, 20000, "the choice does not follow");
            buttons(profile, "k.csv")[0].clicked();
            compare(chosen, [sharedFolder.path("imports/k.csv")]);
            compare(profile.errorText, "");
            profile.draft = Object.assign({}, profile.draft, {label: "P", keySource: "csv", legacyCsvPath: chosen[0]});
            var profiles = decryptionProfiles.count;
            // It is another one before the profile is saved.
            replaceWith("k.csv", "id,key\n1,99\n", tc.keysRecord);
            profile.save();
            verify(profile.visible, "the profile was saved with another file");
            compare(profile.errorText, tc.changed);
            compare(decryptionProfiles.count, profiles);
            // With keys of its own the file is of no matter.
            var uid = "";
            profile.saved.connect(function (saved) { uid = saved; });
            profile.setField("keySource", "managed");
            profile.save();
            verify(!profile.visible, "a file that is not used keeps the profile from being saved");
            verify(decryptionProfiles.removeProfile(uid).ok);
        }

        function test_wizard_takes_the_file_that_was_shown() {
            putMany(1);
            var wizard = pickerScreen("WizardScreen.qml");
            wizard.openForAdd(false);
            wizard.pickerTarget = "group";
            var sheet = findChild(wizard, "wizardCsvSheet");
            var line = findChild(wizard, "wizardCsvReadError");
            sheet.visible = true;
            var name = "m10.csv";
            // The picker still shows the one of before: the window has not looked since.
            var row = findRow(sheet, name);
            verify(sharedFolder.put(name, "id,mode,name\n7,A,Other\n", tc.own));
            row.choose();
            verify(sheet.visible && line.visible);
            compare(line.text, tc.changed);
            compare(wizard.groupCsvPath, "");
            tryVerify(function () { return findRow(sheet, name) !== null && findRow(sheet, name) !== row; }, 20000);
            findRow(sheet, name).choose();
            verify(!sheet.visible);
            compare(wizard.groupCsvPath, sharedFolder.path("imports/" + name));

            var systems = savedSystems.count;
            wizard.sourceType = "rtltcp";
            wizard.hostText = "example.invalid";
            wizard.portText = "1234";
            wizard.freqText = "450";
            wizard.nameText = "S";
            // Nobody watches the files now: Save looks itself.
            verify(sharedFolder.put(name, "id,mode,name\n8,A,Third\n", tc.own));
            wizard.commit();
            compare(savedSystems.count, systems);
            compare(wizard.saveProblem, tc.changed);
            // Without the file it is saved.
            wizard.assignCsvPath("group", "", false);
            wizard.commit();
            compare(savedSystems.count, systems + 1);
            savedSystems.remove(systems);
        }

        // A channel map goes, a talkgroup list comes to its path and is picked too: the map is still not what was
        // picked.
        function test_each_field_keeps_its_own_file() {
            var path = sharedFolder.path("imports/one.csv");
            verify(sharedFolder.put("one.csv", "channel,frequency\n1,450000000\n", "kind = chan\nsid = 0\nrows = 1 0\n"));
            awaitCount(1);
            var wizard = pickerScreen("WizardScreen.qml");
            wizard.openForAdd(false);
            verify(wizard.takeCsvFile("chan", importedFiles.entriesForType("chan")[0], false));
            verify(wizard.pickedFiles.chan.mark.length > 0 && importedFiles.arePicked(wizard.pickedFiles));
            verify(sharedFolder.put("one.csv", tc.group, tc.own));
            var viewer = createTemporaryQmlObject("import QtQuick; Item {}", root);
            importedFiles.watch(viewer, true);
            tryVerify(function () { return importedFiles.entriesForType("group").length === 1; }, 20000);
            verify(wizard.takeCsvFile("group", importedFiles.entriesForType("group")[0], false));
            compare([wizard.chanCsvPath, wizard.groupCsvPath], [path, path]);
            verify(!importedFiles.arePicked(wizard.pickedFiles), "the map is taken for the list");
            wizard.assignCsvPath("chan", "", false);
            verify(importedFiles.arePicked(wizard.pickedFiles));
        }

        // The import was through, and another file is in its place before the form hears of it; or nobody knows what it
        // was.
        function test_an_import_that_is_another_file_by_now_data() {
            return [{tag: "another one", mark: "1 2 3"}, {tag: "no mark", mark: undefined}];
        }
        function test_an_import_that_is_another_file_by_now(data) {
            putMany(1);
            var result = {ok: true, error: "", type: "group", name: "m10.csv", accepted: 1, skipped: 0, path: sharedFolder.path("imports/m10.csv")};
            if (data.mark !== undefined)
                result.mark = data.mark;
            var wizard = pickerScreen("WizardScreen.qml");
            wizard.openForAdd(false);
            wizard.pickerTarget = "group";
            var flow = findChild(wizard, "wizardCsvImport");
            flow.finished(result, wizard.csvContext());
            compare(wizard.groupCsvPath, "");
            compare(wizard.csvNotice, tc.changed);
            result.mark = importedFiles.markOf(result.path);
            flow.finished(result, wizard.csvContext());
            compare(wizard.groupCsvPath, result.path);
            compare(wizard.csvNotice, "");
            wizard.visible = false;

            var screen = pickerScreen("ScanListScreen.qml");
            screen.openFor(-1);
            result.type = "trunkTargets";
            result.mark = data.mark;
            findChild(screen, "targetCsvImport").finished(result, screen.importContext());
            compare(screen.draft.targetsCsvPath || "", "");
            compare(screen.validationText, tc.changed);
        }
        function findRow(item, name) {
            for (var i = 0; i < item.children.length; i++) {
                var child = item.children[i];
                var found = child.choose !== undefined && child.modelData && child.modelData.name === name ? child : findRow(child, name);
                if (found)
                    return found;
            }
            return null;
        }

        readonly property string targets: "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
        readonly property string targetsRecord: "kind = targets\nsid = 0\nrows = 1 0\n"

        readonly property string oneTarget: tc.targets + "one,p25-trunk,450000000,,250,2000,x\n"
        readonly property string twoTargets: tc.targets + "one,p25-trunk,460000000,,250,2000,x\ntwo,tetra-dmo-conventional,433400000,,600,1200,x\n"

        // The scan list editor over @p name, picked as a user does.
        function targetsScreen(name) {
            verify(sharedFolder.put(name, tc.oneTarget, tc.targetsRecord));
            awaitCount(1);
            var screen = pickerScreen("ScanListScreen.qml");
            screen.openFor(-1);
            screen.draft = Object.assign({}, screen.draft, {name: "L", sourceType: "rtltcp", host: "example.invalid", port: 1234});
            pickTargets(screen);
            compare(screen.targetRows.length, 1);
            return screen;
        }
        function pickTargets(screen) {
            var file = importedFiles.entriesForType("trunkTargets")[0];
            verify(screen.takePicked("targetsCsvPath", file));
            screen.selectTargets(file.path);
        }

        function test_scan_preview_follows_its_file() {
            var screen = targetsScreen("t.csv");
            var count = findChild(screen, "scanTargetCount");
            compare(count.text, "1 targets");
            verify(!screen.tetraTargets);
            verify(screen.validate());
            verify(screen.validationText.indexOf("1 targets ready.") === 0, screen.validationText);
            replaceWith("t.csv", tc.twoTargets, tc.targetsRecord.replace("1 0", "2 0"));
            tryCompare(screen.targetRows, "length", 2, 5000);
            compare(count.text, "2 targets");
            verify(screen.tetraTargets, "what the new targets need is not known");
            compare(screen.validationText, "", "the answer about the file of before stays");
            // What is about something else stays.
            screen.showValidation("Name this scan list.");
            replaceWith("t.csv", tc.oneTarget, tc.targetsRecord);
            tryCompare(screen.targetRows, "length", 1, 5000);
            verify(!screen.tetraTargets);
            compare(screen.validationText, "Name this scan list.");
        }

        // The window has not looked since the file was replaced: what is said of the new one is not said beside the
        // old.
        function test_validate_shows_what_it_checks() {
            var screen = targetsScreen("t.csv");
            verify(sharedFolder.put("t.csv", tc.twoTargets, tc.targetsRecord.replace("1 0", "2 0")));
            screen.setDraft("name", "Other");
            compare(screen.targetRows.length, 1);
            verify(!screen.tetraTargets, "the advice is about another file than the preview");
            verify(screen.validate());
            verify(screen.validationText.indexOf("2 targets ready.") === 0, screen.validationText);
            compare(screen.targetRows.length, 2);
            verify(screen.tetraTargets);
        }

        // The file stays the same and can be read again: no mark changes with that.
        function test_scan_preview_of_a_file_that_can_be_read_again() {
            verify(sharedFolder.put("t.csv", tc.oneTarget, "kind = targets\nsid = 0\n"));
            if (!sharedFolder.setFileReadable("t.csv", false)) {
                sharedFolder.setFileReadable("t.csv", true);
                skip("every file can be read here");
            }
            awaitCount(1);
            var screen = pickerScreen("ScanListScreen.qml");
            screen.openFor(-1);
            screen.draft = Object.assign({}, screen.draft, {targetSource: "csv", targetsCsvPath: sharedFolder.path("imports/t.csv")});
            var count = findChild(screen, "scanTargetCount");
            verify(screen.validationText.length > 0, "nothing is said of a file that cannot be read");
            verify(!count.visible, "a number is said that nobody knows");
            verify(sharedFolder.setFileReadable("t.csv", true));
            tryVerify(function () { return screen.targetRows.length === 1; }, 20000, "the preview does not follow");
            compare(count.text, "1 targets");
            compare(screen.validationText, "");
        }

        // It is not the one that was chosen, so neither is saved.
        function test_scan_list_is_not_saved_with_another_file_data() {
            return [{tag: "save"}, {tag: "saveDraft"}];
        }
        function test_scan_list_is_not_saved_with_another_file(data) {
            var screen = targetsScreen("t.csv");
            var lists = scanLists.count;
            var file = importedFiles.entriesForType("trunkTargets")[0];
            replaceWith("t.csv", tc.twoTargets, tc.targetsRecord.replace("1 0", "2 0"));
            screen[data.tag]();
            compare(scanLists.count, lists);
            compare(screen.validationText, tc.changed);
            verify(!screen.takePicked("targetsCsvPath", file));
            // With targets of its own it does not matter.
            verify(screen.pickedStay() === false);
            screen.setDraft("targetSource", "entries");
            verify(screen.pickedStay());
            screen.setDraft("targetSource", "csv");
            pickTargets(screen);
            screen[data.tag]();
            compare(scanLists.count, lists + 1);
            compare(scanLists.get(lists).targetsCsvPath, sharedFolder.path("imports/t.csv"));
            scanLists.remove(lists);
        }

        function test_scan_preview_of_a_file_that_goes_data() {
            return [{tag: "while it shows", away: false}, {tag: "while the list has targets of its own", away: true}];
        }
        function test_scan_preview_of_a_file_that_goes(data) {
            var screen = targetsScreen("t.csv");
            if (data.away)
                screen.setDraft("targetSource", "entries");
            verify(sharedFolder.remove("t.csv"));
            awaitCount(0);
            compare(screen.validationText, data.away ? "" : "Select an imported target CSV.");
            screen.setDraft("targetSource", "csv");
            compare(screen.targetRows.length, 0);
            compare(screen.validationText, "Select an imported target CSV.");
        }

        // The header does not say that there is none when a later listing failed.
        function test_no_files_is_no_count_beside_an_error() {
            var count = findChild(tc.screen, "importsCount");
            verify(count.visible);
            compare(count.text, "0 files");
            verify(sharedFolder.setReadable(false));
            tryCompare(importedFiles, "readError", tc.unread, 20000);
            verify(!count.visible);
            verify(sharedFolder.setReadable(true));
            tryVerify(function () { return count.visible; }, 20000);
        }

        function test_rows_that_nobody_counted() {
            compare(tc.screen.summaryFor("group", -1, 0, 0).split(" · ")[0], "Rows not counted");
            var wizard = pickerScreen("WizardScreen.qml");
            wizard.pickerTarget = "group";
            compare(findChild(wizard, "wizardCsvSheet").entrySummary({accepted: -1, type: "group"}), "Rows not counted");
            var card = createTemporaryQmlObject("import QtQuick; Loader {}", root);
            card.setSource(uiDir + "/ScanListCard.qml", {listName: "Tour", entryCount: -1});
            compare(findChild(card.item, "scanListCount").text, "Entries not counted");
        }

        function test_pickers_say_why_they_are_empty_data() {
            return [
                {tag: "wizard", file: "WizardScreen.qml", text: "wizardCsvReadError"},
                {tag: "scan list", file: "ScanListScreen.qml", text: "scanTargetReadError"}
            ];
        }
        function test_pickers_say_why_they_are_empty(data) {
            var picker = pickerScreen(data.file);
            if (data.tag === "wizard") {
                picker.openForAdd(false);
                picker.pickerTarget = "group";
                findChild(picker, "wizardCsvSheet").visible = true;
            } else {
                picker.draft = Object.assign({}, picker.draft, {targetSource: "csv"});
            }
            var line = findChild(picker, data.text);
            verify(line !== null && !line.visible);
            verify(sharedFolder.setReadable(false));
            tryCompare(line, "text", tc.unread, 20000);
            verify(line.visible);
            verify(sharedFolder.setReadable(true));
            tryVerify(function () { return !line.visible; }, 20000, "the picker does not read the list");
        }
    }
}
