// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// The sheets of Imported files while the terminal program has the same files: each stays with the file that its row was
// when it was pressed, and a removal takes what its question said and nothing else.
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

        name: "SharedSheets"
        when: windowShown

        readonly property string group: "id,mode,name\n1001,A,Dispatch\n"
        readonly property string other: "id,mode,name\n2001,B,Works\n"
        readonly property string own: "kind = group\nsid = 0\nrows = 1 0\nimported_at = 1700000000\n"
        readonly property string changed: "This file changed meanwhile. Look at it again."
        property var screen: null

        function initTestCase() {
            tc.screen = screenLoader.item;
            sharedFolder.setBusy(false);
            verify(tc.screen !== null, "ImportsScreen.qml failed to load");
        }
        function init() {
            verify(sharedFolder.clear());
            tc.screen.notice = "";
            tc.screen.noticeIsProblem = false;
            tc.screen.actionRow = -1;
            awaitNames([]);
        }
        function cleanup() {
            actions().visible = false;
            question().visible = false;
            testContext.useLifecycleHost(false);
        }

        function names() {
            var out = [];
            for (var i = 0; i < importedFiles.count; i++)
                out.push(importedFiles.get(i).name);
            return out;
        }
        function awaitNames(expected) {
            tryVerify(function () { return JSON.stringify(names()) === JSON.stringify(expected); }, 20000, "the list did not follow");
        }
        function actions() {
            return findChild(tc.screen, "importsActionSheet");
        }
        function question() {
            return findChild(tc.screen, "importsRemoveSheet");
        }
        function part(sheet, name) {
            var found = findChild(sheet, name);
            verify(found !== null, name + " is missing");
            return found;
        }
        // Press the row of the file @p name, as a tap does.
        function press(name) {
            var view = findChild(tc.screen, "importedFilesList");
            tryVerify(function () { return view.itemAtIndex(names().indexOf(name)) !== null; }, 5000, "no row for " + name);
            var row = view.itemAtIndex(names().indexOf(name));
            row.node.forceActiveFocus();
            row.activate();
            verify(actions().visible);
        }
        function rowOf(name) {
            var view = findChild(tc.screen, "importedFilesList");
            tryVerify(function () { return view.itemAtIndex(names().indexOf(name)) !== null; }, 5000, "no row for " + name);
            waitForRendering(view);
            return view.itemAtIndex(names().indexOf(name));
        }
        function putBoth() {
            verify(sharedFolder.put("b.csv", tc.group, tc.own) && sharedFolder.put("c.csv", tc.group, tc.own));
            awaitNames(["b.csv", "c.csv"]);
        }
        // Another program imports a file that comes in above the one in question.
        function putAbove() {
            verify(sharedFolder.put("a.csv", tc.group, tc.own));
            awaitNames(["a.csv", "b.csv", "c.csv"]);
        }
        function systemNaming(uid, name, file) {
            return {uid: "0a0b0c0d-0000-4000-8000-00000000000" + uid, name: name, groupCsvPath: sharedFolder.path("imports/" + file)};
        }
        function putSystems(systems) {
            verify(sharedFolder.write("library/saved_systems.json", JSON.stringify(systems)));
        }
        function storedPaths() {
            return JSON.parse(sharedFolder.read("library/saved_systems.json")).map(function (system) { return system.groupCsvPath; });
        }
        function askToRemove(name) {
            press(name);
            part(actions(), "importsRemoveButton").clicked();
            verify(!actions().visible);
            tryVerify(function () { return question().visible; }, 20000, "nobody asks");
        }
        function confirm() {
            var button = part(question(), "importsRemoveFileButton");
            verify(button.enabled, "Remove file is off");
            button.clicked();
        }

        // ---- The action sheet ----

        function test_update_goes_to_the_file_that_was_pressed() {
            putBoth();
            press("b.csv");
            putAbove();
            compare(actions().accessibleName, "b.csv");
            part(actions(), "updateFromFileButton").clicked();
            verify(!actions().visible);
            var request = testContext.lastDocumentRequest();
            compare(request.kind, "open");
            var picked = testContext.writeFixtureCsv("picked.csv", tc.other);
            verify(sharedFolder.put("a0.csv", tc.group, tc.own));
            awaitNames(["a.csv", "a0.csv", "b.csv", "c.csv"]);
            testContext.answerDocumentPicked(request.id, testContext.fileUrl(picked), "picked.csv", false);
            tryCompare(tc.screen, "notice", "Updated · 1 talkgroup", 20000);
            compare(sharedFolder.read("imports/b.csv"), tc.other);
            compare(sharedFolder.read("imports/a.csv"), tc.group);
            compare(sharedFolder.read("imports/c.csv"), tc.group);
        }

        // Replaced by the other program, before the press and while the picker is open.
        function test_a_file_that_changed_is_not_updated_data() {
            return [{tag: "before the press", early: true}, {tag: "in the picker", early: false}];
        }
        function test_a_file_that_changed_is_not_updated(data) {
            putBoth();
            press("b.csv");
            var replacement = "id,mode,name\n3001,A,Third\n";
            if (data.early)
                verify(sharedFolder.put("b.csv", replacement, tc.own));
            var requests = testContext.lastDocumentRequest().id;
            part(actions(), "updateFromFileButton").clicked();
            if (!data.early) {
                var request = testContext.lastDocumentRequest();
                var mark = importedFiles.get(0).mark;
                verify(sharedFolder.put("b.csv", replacement, tc.own));
                tryVerify(function () { return importedFiles.get(0).mark !== mark; }, 20000, "the list did not follow");
                testContext.answerDocumentPicked(request.id, testContext.fileUrl(testContext.writeFixtureCsv("picked.csv", tc.other)), "picked.csv", false);
            }
            tryCompare(tc.screen, "notice", tc.changed, 20000);
            verify(tc.screen.noticeIsProblem);
            compare(tc.screen.announced, tc.changed);
            if (data.early)
                compare(testContext.lastDocumentRequest().id, requests, "a file was asked for all the same");
            compare(sharedFolder.read("imports/b.csv"), replacement);
        }

        // The keys that a map names are chosen among the imports, and go in as they were offered or not at all.
        function test_companions_are_those_that_were_offered_data() {
            return [
                {tag: "as offered", changed: false, rows: "rows = 1 0\n", offer: "Use imported keys.csv (hex keys, 1 row)"},
                {tag: "replaced meanwhile", changed: true, rows: "rows = 1 0\n", offer: "Use imported keys.csv (hex keys, 1 row)"},
                {tag: "rows not counted", changed: false, rows: "", offer: "Use imported keys.csv (hex keys)"}
            ];
        }
        function test_companions_are_those_that_were_offered(data) {
            var keys = "id,value\n01,0A0A0B0B0C\n";
            verify(sharedFolder.put("keys.csv", keys, "kind = keysHex\nsid = 0\n" + data.rows));
            if (data.rows.length === 0 && !sharedFolder.setFileReadable("keys.csv", false))
                skip("this user can read every file");
            awaitNames(["keys.csv"]);
            tc.screen.pendingRow = -1;
            tc.screen.pendingType = "chan";
            tc.screen.importPickedFile();
            var picked = testContext.writeFixtureCsv("with.csv", "channel,frequency,keys_hex_csv\n1,450000000,not-here.csv\n");
            testContext.answerDocumentPicked(testContext.lastDocumentRequest().id, testContext.fileUrl(picked), "with.csv", false);
            var sheet = findChild(tc.screen, "csvCompanionSheet");
            tryVerify(function () { return findChild(sheet, "csvLibraryChoice_0_0") !== null; }, 20000, "the keys are not offered");
            var choice = findChild(sheet, "csvLibraryChoice_0_0");
            compare(choice.accessibleName, data.offer);
            verify(!sharedFolder.exists("imports/bundles"));
            choice.clicked();
            if (data.rows.length === 0) {
                verify(sharedFolder.setFileReadable("keys.csv", true));
                findChild(tc.screen, "importsCsvImport").cancel();
                return;
            }
            if (data.changed)
                verify(sharedFolder.put("keys.csv", keys + "02,0C0C0D0D0E\n", "kind = keysHex\nsid = 0\nrows = 2 0\n"));
            part(sheet, "csvCompleteBundle").clicked();
            tryCompare(tc.screen, "notice", data.changed ? tc.changed : "Imported · 1 channel", 20000);
            compare(sharedFolder.exists("imports/bundles"), !data.changed);
        }

        // A map asked for keys that nobody has, and another map without any is chosen in its place.
        function test_another_map_takes_the_questions_along() {
            var record = "kind = chan\nsid = 0\nrows = 1 0\n";
            verify(sharedFolder.put("a.csv", "channel,frequency,keys_hex_csv\n1,450000000,absent.csv\n", record));
            verify(sharedFolder.put("b.csv", "channel,frequency\n1,450000000\n", record));
            awaitNames(["a.csv", "b.csv"]);
            tc.screen.pendingRow = -1;
            tc.screen.pendingType = "trunkTargets";
            tc.screen.importPickedFile();
            var picked = testContext.writeFixtureCsv("tour.csv", "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-trunk,851012500,not-here.csv,600,1200,x\n");
            testContext.answerDocumentPicked(testContext.lastDocumentRequest().id, testContext.fileUrl(picked), "tour.csv", false);
            var sheet = findChild(tc.screen, "csvCompanionSheet");
            var complete = part(sheet, "csvCompleteBundle");
            tryVerify(function () { return findChild(sheet, "csvLibraryChoice_0_1") !== null; }, 20000, "the maps are not offered");
            findChild(sheet, "csvLibraryChoice_0_0").clicked();
            complete.clicked();
            tryVerify(function () { return findChild(sheet, "csvCompanionLabel_1") !== null; }, 20000, "the keys are not asked for");
            verify(findChild(sheet, "csvCompanionLabel_1").visible && !complete.enabled);
            var other = findChild(sheet, "csvLibraryChoice_0_1");
            other.forceActiveFocus();
            other.clicked();
            verify(!findChild(sheet, "csvCompanionLabel_1").visible, "the keys of the other map are asked for");
            verify(other.activeFocus, "the keyboard is nowhere");
            compare(findChild(sheet, "csvCompanionIntro").text, "tour.csv needs 1 more file. Choose it below; DSD-neo keeps its own copy.");
            // Back to the first one, and its question is there again.
            findChild(sheet, "csvLibraryChoice_0_0").clicked();
            verify(findChild(sheet, "csvCompanionLabel_1").visible && !complete.enabled);
            other.clicked();
            verify(complete.enabled);
            complete.clicked();
            tryCompare(tc.screen, "notice", "Imported · 1 target", 20000);
        }

        // The press began on one file, and another one was in its place when the button came up.
        function test_a_press_is_about_the_file_it_began_on() {
            putBoth();
            var row = rowOf("b.csv");
            // Sees what the card's own handler sees. A press that lasts too long on a slow machine is no tap: once
            // more.
            var taps = createTemporaryQmlObject("import QtQuick; TapHandler { property int count: 0; onTapped: count++ }", row);
            for (var i = 0; i < 20 && taps.count === 0; i++) {
                mousePress(row, 40, row.height / 2);
                var mark = importedFiles.get(0).mark;
                verify(sharedFolder.put("b.csv", tc.other, tc.own));
                importedFiles.rowStill(importedFiles.get(0).path, ""); // has the list read at once
                tryVerify(function () { return importedFiles.get(0).mark !== mark; }, 20000, "the list did not follow");
                mouseRelease(row, 40, row.height / 2);
                verify(!actions().visible, "the sheet of another file came up");
            }
            verify(taps.count > 0, "no press was a tap");
            mouseClick(rowOf("b.csv"), 40, row.height / 2);
            verify(actions().visible);
        }

        // A sheet that closes for it has the reason read out after that: nothing behind a sheet is.
        function test_profiles_of_a_map_that_changed() {
            var map = "channel,frequency\n1,450000000\n";
            var record = "kind = chan\nsid = 0\nrows = 1 0\n";
            verify(sharedFolder.put("m.csv", map, record));
            awaitNames(["m.csv"]);
            press("m.csv");
            verify(sharedFolder.put("m.csv", map + "2,451000000\n", record));
            var said = tc.screen.announcements;
            part(actions(), "channelProfilesButton").clicked();
            verify(!actions().visible && !findChild(tc.screen, "channelReviewSheet").visible);
            compare(tc.screen.notice, tc.changed);
            compare(tc.screen.announcements, said + 1);
            compare(tc.screen.announced, tc.changed);
        }

        function test_apply_sends_the_file_that_was_pressed() {
            putBoth();
            testContext.useLifecycleHost(true, false, true);
            press("b.csv");
            // A target list, which no running session takes, is under the number now.
            verify(sharedFolder.put("a.csv", "id\n", "kind = targets\nsid = 0\nrows = 1 0\n"));
            awaitNames(["a.csv", "b.csv", "c.csv"]);
            verify(decoderHost.start([]), "the fixture host starts");
            verify(part(actions(), "applyToSessionButton").visible, "the sheet is about another file");
            testContext.resetCommands();
            part(actions(), "applyToSessionButton").clicked();
            compare(commands.listCommands(), [], "it was sent before it was protected");
            press("c.csv");
            verify(!part(actions(), "applyToSessionButton").enabled, "another file can take its place");
            actions().visible = false;
            tryCompare(tc.screen, "notice", "Sent to decoder", 20000);
            compare(commands.listCommands(), ["importGroupList " + sharedFolder.path("imports/b.csv")]);
            press("b.csv");
            var mark = importedFiles.markOf(sharedFolder.path("imports/b.csv"));
            verify(sharedFolder.put("b.csv", tc.other, tc.own));
            testContext.resetCommands();
            part(actions(), "applyToSessionButton").clicked();
            compare(tc.screen.notice, tc.changed);
            compare(commands.listCommands(), []);
            // Left before the file was protected: nothing is sent, and nothing said.
            tryVerify(function () { return importedFiles.markOf(sharedFolder.path("imports/b.csv")) !== mark; }, 20000);
            press("b.csv");
            part(actions(), "applyToSessionButton").clicked();
            verify(tc.screen.applying !== 0);
            screenLoader.item.visible = false;
            screenLoader.item.visible = true;
            tryCompare(tc.screen, "applying", 0, 20000);
            compare(tc.screen.notice, "");
            verify(sharedFolder.put("d.csv", tc.group, tc.own));
            awaitNames(["a.csv", "b.csv", "c.csv", "d.csv"]);
            compare(commands.listCommands(), []);
            decoderHost.stop();
        }

        // The update was through before the screen was left: the session that uses the file reads it again.
        function test_update_of_a_screen_that_was_left_reaches_the_session() {
            putBoth();
            testContext.useLifecycleHost(true, false, true);
            verify(decoderHost.start([]), "the fixture host starts");
            var flow = findChild(tc.screen, "importsCsvImport");
            var result = {ok: true, error: "", type: "group", accepted: 1, skipped: 0, path: sharedFolder.path("imports/b.csv")};
            testContext.resetCommands();
            flow.finished(result, {replacing: true, generation: tc.screen.generation - 1});
            compare(commands.listCommands(), ["reloadGroupList " + result.path]);
            compare(tc.screen.notice, "");
            testContext.resetCommands();
            flow.finished(Object.assign({}, result, {ok: false, error: "cancelled"}), {replacing: true, generation: tc.screen.generation - 1});
            flow.finished(result, {replacing: false, generation: tc.screen.generation - 1});
            compare(commands.listCommands(), []);
            decoderHost.stop();
        }

        // An update that is through while the session starts: that can have read the old file already.
        function test_update_while_the_session_starts_data() {
            return [{tag: "it runs", phase: 2, sent: true}, {tag: "it failed", phase: 4, sent: false}];
        }
        function test_update_while_the_session_starts(data) {
            putBoth();
            testContext.useLifecycleHost(true, false, true);
            verify(decoderHost.start([]), "the fixture host starts");
            testContext.setLifecyclePhase(1);
            testContext.resetCommands();
            var flow = findChild(tc.screen, "importsCsvImport");
            var result = {ok: true, error: "", type: "group", accepted: 1, skipped: 0, path: sharedFolder.path("imports/b.csv")};
            flow.finished(result, {replacing: true, generation: tc.screen.generation});
            compare(tc.screen.notice, "Updated · 1 talkgroup");
            compare(commands.listCommands(), []);
            testContext.setLifecyclePhase(data.phase);
            compare(commands.listCommands(), data.sent ? ["reloadGroupList " + result.path] : []);
            compare(tc.screen.notice, data.sent ? "Updated · 1 talkgroup · sent to the running session" : "Updated · 1 talkgroup");
            testContext.setLifecyclePhase(1);
            testContext.setLifecyclePhase(2);
            compare(commands.listCommands().length, data.sent ? 1 : 0, "it was sent again");
            decoderHost.stop();
        }

        // What was said since, or on another visit, stays what it is when the session gets the file.
        function test_a_late_reload_changes_no_other_notice_data() {
            return [{tag: "of a visit before", left: true}, {tag: "before another notice", left: false}];
        }
        function test_a_late_reload_changes_no_other_notice(data) {
            putBoth();
            testContext.useLifecycleHost(true, false, true);
            verify(decoderHost.start([]), "the fixture host starts");
            testContext.setLifecyclePhase(1);
            testContext.resetCommands();
            var flow = findChild(tc.screen, "importsCsvImport");
            var result = {ok: true, error: "", type: "group", accepted: 1, skipped: 0, path: sharedFolder.path("imports/b.csv")};
            flow.finished(result, {replacing: true, generation: tc.screen.generation - (data.left ? 1 : 0)});
            compare(tc.screen.notice, data.left ? "" : "Updated · 1 talkgroup");
            tc.screen.notice = "Something else went wrong";
            tc.screen.noticeIsProblem = true;
            testContext.setLifecyclePhase(2);
            compare(commands.listCommands(), ["reloadGroupList " + result.path]);
            compare(tc.screen.notice, "Something else went wrong");
            verify(tc.screen.noticeIsProblem);
            decoderHost.stop();
        }

        function test_unreadable_can_only_be_removed() {
            verify(sharedFolder.put("damaged.csv", tc.group, "sid = 1\n"));
            awaitNames(["damaged.csv"]);
            press("damaged.csv");
            verify(!part(actions(), "updateFromFileButton").visible);
            verify(!part(actions(), "refreshFromRadioReferenceButton").visible);
            verify(!part(actions(), "applyToSessionButton").visible);
            part(actions(), "importsRemoveButton").clicked();
            tryVerify(function () { return question().visible; }, 20000);
            confirm();
            tryCompare(tc.screen, "notice", "Removed", 20000);
            verify(!sharedFolder.exists("imports/damaged.csv") && !sharedFolder.exists("imports/damaged.csv.rr"));
        }

        // ---- The question ----

        function test_removal_takes_the_file_of_the_question() {
            putBoth();
            putSystems([systemNaming(1, "North", "b.csv"), systemNaming(2, "South", "c.csv")]);
            askToRemove("b.csv");
            compare(question().accessibleName, "Remove b.csv?");
            putAbove();
            compare(question().accessibleName, "Remove b.csv?");
            compare(part(question(), "removeUsedBy").text, "Used by North — removing clears it from that system.");
            verify(!part(question(), "importsRemoveAgain").visible);
            confirm();
            tryCompare(tc.screen, "notice", "Removed", 20000);
            awaitNames(["a.csv", "c.csv"]);
            compare(storedPaths(), ["", sharedFolder.path("imports/c.csv")]);
            compare(tc.screen.actionRow, -1);
            var focus = tc.screen.Window.window.activeFocusItem;
            while (focus && focus !== tc.screen)
                focus = focus.parent;
            verify(focus === tc.screen, "the keyboard is nowhere after the file went");
        }

        // Another file is opened before the question comes: then nobody is asked any more.
        function test_another_file_ends_the_question() {
            putBoth();
            press("b.csv");
            part(actions(), "importsRemoveButton").clicked();
            press("c.csv");
            verify(sharedFolder.put("a.csv", tc.group, tc.own));
            awaitNames(["a.csv", "b.csv", "c.csv"]);
            verify(!question().visible, "a question about another file came up");
            compare(actions().accessibleName, "c.csv");
            part(actions(), "importsRemoveButton").clicked();
            tryVerify(function () { return question().visible; }, 20000);
            compare(question().accessibleName, "Remove c.csv?");
            confirm();
            tryCompare(tc.screen, "notice", "Removed", 20000);
            awaitNames(["a.csv", "b.csv"]);
        }

        // Something is in front when it is known what became of a removal: it is told once that is gone, whatever else
        // was said meanwhile, and no other removal begins before.
        function test_a_removal_is_told_in_front_data() {
            return [
                {tag: "it went, behind a sheet", again: false, layer: false},
                {tag: "others use it, behind a sheet", again: true, layer: false},
                {tag: "it went, behind a screen", again: false, layer: true},
                {tag: "others use it, behind a screen", again: true, layer: true}
            ];
        }
        function test_a_removal_is_told_in_front(data) {
            putBoth();
            askToRemove("b.csv");
            if (data.again)
                putSystems([systemNaming(1, "North", "b.csv")]);
            confirm();
            var cover = createTemporaryQmlObject("import QtQuick; Item {}", root);
            if (data.layer) {
                Ui.Navigation.addLayer({surface: cover});
            } else {
                press("c.csv");
                compare(part(actions(), "importsRemoveButton").text, "Removing b.csv…");
            }
            tryVerify(function () { return tc.screen.removalAnswer !== null; }, 20000, "nobody answers");
            verify(!question().visible, "a question came up over what is in front");
            compare(tc.screen.notice, "");
            verify(tc.screen.removing && !part(actions(), "importsRemoveButton").enabled, "another removal can begin");
            // As of an import that ends then.
            tc.screen.notice = "Imported";
            if (data.layer)
                Ui.Navigation.removeLayer(Ui.Navigation.layers[Ui.Navigation.layers.length - 1]);
            actions().visible = false;
            if (data.again) {
                tryVerify(function () { return question().visible; }, 5000, "it is not asked again");
                compare(question().accessibleName, "Remove b.csv?");
                compare(tc.screen.notice, "Imported");
            } else {
                tryCompare(tc.screen, "notice", "Imported\nRemoved", 5000);
                verify(!tc.screen.noticeIsProblem);
            }
            verify(!tc.screen.removing);
        }

        // Somebody else names the file by now: it is asked again, with the names as they are.
        function test_question_comes_again() {
            putBoth();
            askToRemove("b.csv");
            verify(!part(question(), "removeUsedBy").visible);
            putSystems([systemNaming(1, "North", "b.csv")]);
            confirm();
            verify(!question().visible);
            tryVerify(function () { return question().visible; }, 20000, "it is not asked again");
            var again = part(question(), "importsRemoveAgain");
            verify(again.visible);
            compare(again.Accessible.role, Accessible.AlertMessage);
            compare(again.text, "Nothing was removed, since the file is used by others by now: North.");
            compare(part(question(), "removeUsedBy").text, "Used by North — removing clears it from that system.");
            verify(sharedFolder.exists("imports/b.csv"));
            compare(storedPaths(), [sharedFolder.path("imports/b.csv")]);
            confirm();
            tryCompare(tc.screen, "notice", "Removed", 20000);
            verify(!sharedFolder.exists("imports/b.csv"));
            compare(storedPaths(), [""]);
        }

        // With more systems than are named, those who are new are.
        function test_the_new_ones_are_named_first() {
            putBoth();
            var systems = [];
            for (var i = 1; i < 5; i++)
                systems.push(systemNaming(i, "Old " + i, "b.csv"));
            putSystems(systems);
            askToRemove("b.csv");
            compare(part(question(), "removeUsedBy").text, "Used by 4 saved systems — removing clears it from them.");
            for (var j = 5; j < 9; j++)
                systems.push(systemNaming(j, "New " + j, "b.csv"));
            putSystems(systems);
            confirm();
            tryVerify(function () { return question().visible; }, 20000);
            compare(part(question(), "importsRemoveAgain").text, "Nothing was removed, since the file is used by others by now: New 5, New 6, New 7 and 1 more.");
            verify(sharedFolder.write("library/mark", "0f0e0d0c0f0e0d0c0f0e0d0c0f0e0d0c"));
            confirm();
            tryVerify(function () { return question().visible; }, 20000);
            compare(part(question(), "importsRemoveAgain").text, "The saved systems, scan lists and decryption profiles are others than before, so nothing was removed. Look at who uses this file now.");
        }

        function test_a_place_is_said_to_go() {
            verify(sharedFolder.put("m.csv", tc.group, tc.own));
            awaitNames(["m.csv"]);
            var system = {uid: "0a0b0c0d-0000-4000-8000-000000000001", name: "Repeaters", place: {states: [{stid: 1}]}, chanCsvPath: sharedFolder.path("imports/m.csv")};
            putSystems([system]);
            askToRemove("m.csv");
            compare(part(question(), "removeUsedBy").text, "Used by Repeaters — removing clears it from that system. One system also loses its place from RadioReference.");
        }

        function test_a_site_is_said_to_end() {
            verify(sharedFolder.put("b.csv", tc.group, "kind = group\nsid = 7\nsite_ids = 3\nrows = 1 0\n"));
            awaitNames(["b.csv"]);
            putSystems([Object.assign(systemNaming(1, "North", "b.csv"), {rrSid: 7, rrSiteId: 3}), systemNaming(2, "South", "b.csv")]);
            askToRemove("b.csv");
            compare(part(question(), "removeUsedBy").text, "Used by North, South — removing clears it from those systems. The RadioReference site among them also loses its site details and leaves its card.");
        }

        function test_who_cannot_let_go_turns_it_off() {
            verify(sharedFolder.put("k.csv", "id,key\n1,12345\n", "kind = keysDec\nsid = 0\nrows = 1 0\n"));
            awaitNames(["k.csv"]);
            verify(sharedFolder.write("library/decryption_profiles.json", JSON.stringify([{uid: "p1", label: "Mine", legacyCsvPath: sharedFolder.path("imports/k.csv")}])));
            askToRemove("k.csv");
            verify(part(question(), "importsRemoveProfiles").text.indexOf("Used by decryption profiles: Mine.") === 0);
            verify(!part(question(), "importsRemoveFileButton").enabled);
            question().visible = false;
            verify(sharedFolder.write("library/decryption_profiles.json", "[]"));
            verify(sharedFolder.put("k.csv", "id,key\n1,12345\n", "kind = what\n"));
            putSystems([systemNaming(1, "North", "k.csv")]);
            tryVerify(function () { return importedFiles.get(0).unreadable; }, 20000);
            askToRemove("k.csv");
            var held = part(question(), "importsRemoveHeldBy");
            verify(held.visible);
            compare(held.text, "Used by North. Choose another file there first.");
            verify(!part(question(), "importsRemoveFileButton").enabled);
        }

        // The session's own list stays while it runs, as when the files are the window's alone.
        function test_session_file_stays_while_listening() {
            putBoth();
            askToRemove("b.csv");
            testContext.useLifecycleHost(true, false, true);
            verify(decoderHost.start([]), "the fixture host starts");
            tryVerify(function () { return part(question(), "importsRemoveSessionFile").visible; }, 5000);
            verify(!part(question(), "importsRemoveFileButton").enabled);
            decoderHost.stop();
            tryVerify(function () { return part(question(), "importsRemoveFileButton").enabled; }, 5000);
        }

        // What the user agreed to is told on the next visit.
        function test_leaving_keeps_a_removal() {
            putBoth();
            askToRemove("b.csv");
            confirm();
            screenLoader.item.visible = false;
            tryVerify(function () { return tc.screen.removalAnswer !== null; }, 20000, "nobody answers");
            compare(tc.screen.notice, "");
            screenLoader.item.visible = true;
            tryCompare(tc.screen, "notice", "Removed", 5000);
            verify(!tc.screen.removing);
        }

        // Left while it is asked, the screen has nothing to say when it comes back.
        function test_leaving_drops_the_question() {
            putBoth();
            press("b.csv");
            part(actions(), "importsRemoveButton").clicked();
            screenLoader.item.visible = false;
            screenLoader.item.visible = true;
            verify(sharedFolder.put("a.csv", tc.group, tc.own));
            awaitNames(["a.csv", "b.csv", "c.csv"]);
            verify(!question().visible);
            compare(tc.screen.notice, "");
        }
    }
}
