// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// A restore into the library that the programs share, from Settings: the question and what it says, adding, putting the
// backup in the place of everything, a backup that is made before that, and every answer of the model. `backup` is the
// recording stand-in (qml_backup_recorder.h); what the model does is UI_QT_LIBRARY_RESTORE.
Item {
    width: 360
    height: 800

    Loader {
        id: appLoader

        anchors.fill: parent
    }

    TestCase {
        id: tc

        name: "LibraryRestore"
        when: windowShown

        property var app: null
        property var flow: null
        property var settings: null
        readonly property var sheet: findChild(flow, "libraryRestoreSheet")
        readonly property string pass: "correct horse battery"
        readonly property var summary: ({systems: 14, scanLists: 2, profiles: 1, recordingsToChoose: 1, systemsWithExtraArgs: 2, appExtraArgs: true, notIncluded: ["notes.csv"]})
        readonly property var some: ({
                adds: {systems: 12, scanLists: 2, profiles: 1, files: 4},
                here: {systems: 3, scanLists: 0, profiles: 0, files: 1},
                goes: {systems: 20, scanLists: 3, profiles: 2},
                versions: 2, recordings: 1, extras: 2, addText: "", replaceText: "", settingsUnread: false, addCutOff: [], replaceCutOff: [], damaged: false
            })
        readonly property var none: ({
                adds: {systems: 0, scanLists: 0, profiles: 0, files: 0},
                here: {systems: 14, scanLists: 2, profiles: 1, files: 4},
                goes: {systems: 1, scanLists: 0, profiles: 0},
                versions: 0, recordings: 0, extras: 0, addText: "", replaceText: "", settingsUnread: false, addCutOff: [], replaceCutOff: [], damaged: false
            })

        function init() {
            testContext.useLifecycleHost(true);
            testContext.resetBackup();
            testContext.setBackup("shared", true);
            prefs.onboardingDone = true;
            appLoader.source = uiDir + "/Main.qml";
            app = appLoader.item;
            app.width = 360;
            app.height = 800;
            app.currentTab = 2;
            settings = findChild(app, "idleSettingsScreen");
            flow = findChild(app, "backupFlow");
            app.requestActivate();
            tryCompare(app, "active", true);
            tryCompare(app.contentItem, "activeFocus", true);
        }
        function cleanup() {
            Ui.Navigation.clearInput(app);
            for (var modal of Ui.Navigation.modals.slice())
                modal.visible = false;
            appLoader.source = "";
            app = flow = settings = null;
            testContext.setLifecyclePhase(0);
            testContext.resetBackup();
            testContext.useLifecycleHost(false);
        }

        function part(name) {
            var found = findChild(flow, name);
            verify(found !== null, name);
            return found;
        }
        function text(name) {
            return part(name).visible ? part(name).text : "";
        }
        function calls(name) {
            return testContext.backupCalls().filter(function (call) { return call.name === name; }).length;
        }
        // A case that is not about the time in which no press counts makes it short.
        function ask(question) {
            sheet.settlesAfter = 1;
            verify(flow.restoreFromReference("content://test/own.dsdbak"));
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            verify(testContext.emitBackup("inspectFinished", {ok: true, error: "", summary: summary, question: question}));
            tryCompare(sheet, "visible", true);
            verify(!part("backupUnlockSheet").visible);
            compare(part("backupUnlockField").text, "");
        }
        // Presses @p name once the question has stood long enough to be answered.
        function press(name) {
            tryCompare(sheet, "settled", true);
            part(name).activate();
        }
        function answer(result) {
            verify(testContext.emitBackup("restoreFinished", result));
        }
        // Each button that shows is whole and inside the sheet's width.
        function verifyFits() {
            waitForRendering(app.contentItem);
            for (var name of ["libraryRestoreAdd", "libraryRestoreReplace", "libraryRestoreReplaceNow", "libraryRestoreBackUp", "libraryRestoreBack", "libraryRestoreCancel"]) {
                var button = part(name);
                if (!button.visible)
                    continue;
                var left = button.mapToItem(app.contentItem, 0, 0).x;
                verify(left >= 0 && left + button.width <= 360, name);
                verify(button.height >= Ui.Theme.minimumTouchSize, name);
            }
        }

        function test_card() {
            compare(findChild(settings, "settingsBackupHeader").text, "Backup and lists");
            var row = findChild(settings, "settingsBackupRestoreRow");
            compare(row.subtitle, "Adds to your lists, or replaces everything");
            testContext.setLifecyclePhase(2);
            verify(flow.restoreOpen(), "a session refuses it");
            testContext.setLifecyclePhase(0);
            // One from before the library is in nobody's way.
            testContext.setBackup("restorePending", true);
            var incoming = findChild(app, "incomingDocumentFlow");
            incoming.kind = "backup";
            compare(incoming.backupState, "open");
            testContext.setLifecyclePhase(2);
            compare(incoming.backupState, "open");
            testContext.setLifecyclePhase(0);
            incoming.kind = "";
            verify(row.enabled && flow.restoreOpen());
            var line = findChild(settings, "settingsBackupPendingNotice");
            compare(line.text, "A restore from Oct 9, 2025 was never finished. Restore the backup again, or discard it.");
            testContext.setBackup("restoreCancellable", false);
            var discard = findChild(settings, "settingsBackupCancelRestore");
            verify(discard.visible);
            compare(discard.text, "Discard");
            discard.activate();
            compare(calls("discardDeferredRestore"), 1);
            compare(calls("discardRestore"), 0);
            compare(findChild(settings, "settingsBackupNotice").text, "The old restore was discarded.");
        }

        function test_question_and_add() {
            ask(some);
            compare(text("libraryRestoreTitle"), "Add this backup?");
            compare(text("libraryRestoreMessage"), "This backup adds 12 systems, 2 scan lists, 1 decryption profile and 4 imported files. 3 systems and 1 imported file are here already. 2 are other versions of ones you have; both stay. Your settings stay."
                + "\n\n1 replay system will need its recording chosen again. 2 systems in it carry extra decoder options."
                + "\n\nNot included:\nnotes.csv");
            compare(sheet.announced.indexOf("Add this backup?\nThis backup adds 12 systems"), 0);
            verifyFits();
            press("libraryRestoreAdd");
            compare(calls("addRestore"), 1);
            compare(text("libraryRestoreTitle"), "Adding…");
            verify(!part("libraryRestoreCancel").visible);
            Ui.Navigation.back(app);
            verify(sheet.visible, "it cannot be left while it is put in");
            answer({ok: true, action: "add", "in": {systems: 12, scanLists: 2, profiles: 1, files: 4}});
            verify(!sheet.visible && !flow.active);
            compare(findChild(settings, "settingsBackupNotice").text, "Added 12 systems, 2 scan lists, 1 decryption profile and 4 imported files.");
        }

        function test_other_questions_data() {
            return [
                {tag: "one", change: {adds: {systems: 1}, here: {scanLists: 1}, versions: 1},
                    said: "This backup adds 1 system. 1 scan list is here already. 1 is another version of one you have; both stay. Your settings stay."},
                {tag: "files", change: {adds: {files: 2}, here: {files: 1}, versions: 0},
                    said: "This backup adds 2 imported files. 1 imported file is here already. Your settings stay."},
                {tag: "cut off", change: {addCutOff: ["Channels"], replaceCutOff: ["Targets"]},
                    said: "These lists may not find a file that they name. Import them again together with that file:\nChannels", unsaid: "Targets"},
                {tag: "only what comes in", change: {recordings: 0, extras: 1}, said: "1 system in it carries extra decoder options.", unsaid: "recording"},
                {tag: "not known of which", change: {recordings: -1, extras: -1}, said: "Replay systems in it may need their recording chosen again. Systems in it may carry extra decoder options."},
                {tag: "cannot", change: {addText: "Your lists cannot be read now."}, said: "Your lists cannot be read now."}
            ];
        }
        function test_other_questions(data) {
            ask(Object.assign({}, some, data.change));
            verify(text("libraryRestoreMessage").indexOf(data.said) >= 0, text("libraryRestoreMessage"));
            if (data.unsaid)
                compare(text("libraryRestoreMessage").indexOf(data.unsaid), -1);
            compare(part("libraryRestoreAdd").visible, data.tag !== "cannot");
            verify(part("libraryRestoreReplace").enabled);
        }

        // Settings are not compared, so a backup with nothing new can still differ in them.
        function test_nothing_new() {
            ask(none);
            compare(text("libraryRestoreTitle"), "Nothing new to add");
            compare(text("libraryRestoreMessage"), "There is nothing new to add. Replacing also brings back its settings.\n\nNot included:\nnotes.csv");
            verify(!part("libraryRestoreAdd").visible);
            compare(text("libraryRestoreCancel"), "Close");
            press("libraryRestoreCancel");
            verify(!sheet.visible && !flow.active);
            compare(calls("discardRestore"), 1);
        }

        function test_replace() {
            ask(Object.assign({}, some, {addCutOff: ["Channels"], replaceCutOff: ["Targets"]}));
            press("libraryRestoreReplace");
            compare(text("libraryRestoreTitle"), "Replace everything?");
            verify(text("libraryRestoreMessage").indexOf("This removes 20 systems, 3 scan lists and 2 decryption profiles, and takes the backup's settings, search ranges and avoided frequencies. Imported files stay.\n\nCall recordings are kept up to the backup's Storage limit;") === 0);
            verify(text("libraryRestoreMessage").indexOf("together with that file:\nTargets") > 0, "the warnings of the other question");
            verifyFits();
            // Back is the question before, and the passphrase is not asked again.
            Ui.Navigation.back(app);
            compare(text("libraryRestoreTitle"), "Add this backup?");
            press("libraryRestoreReplace");
            press("libraryRestoreReplaceNow");
            compare(calls("replaceRestore"), 1);
            compare(calls("inspectRestore"), 1);
            compare(text("libraryRestoreTitle"), "Replacing…");
            answer({ok: true, action: "replace", settingsSaved: true});
            verify(!flow.active);
            compare(findChild(settings, "settingsBackupNotice").text, "Your lists are the backup's now.");
        }

        // Wherever a question appears or changes, the focus is on what changes nothing.
        function test_focus_changes_nothing() {
            ask(some);
            verify(part("libraryRestoreCancel").activeFocus);
            press("libraryRestoreReplace");
            verify(part("libraryRestoreBack").activeFocus);
            press("libraryRestoreBack");
            verify(part("libraryRestoreCancel").activeFocus);
            press("libraryRestoreAdd");
            answer({ok: false, action: "add", error: "Changed", question: some});
            verify(part("libraryRestoreCancel").activeFocus);
            press("libraryRestoreAdd");
            answer({ok: false, action: "add", error: "Uncertain"});
            verify(part("libraryRestoreCancel").activeFocus);
        }

        // Two clicks at one place: the second finds another question there, and answers nothing.
        function test_double_click() {
            compare(sheet.settlesAfter, Math.max(500, Application.styleHints.mouseDoubleClickInterval + 100));
            ask(some);
            tryCompare(sheet, "settled", true);
            // However slow the machine is, the next clicks come before that.
            sheet.settlesAfter = 600000;
            waitForRendering(app.contentItem);
            var opens = part("libraryRestoreReplace");
            var at = opens.mapToItem(app.contentItem, opens.width / 2, opens.height / 2);
            mouseClick(app.contentItem, at.x, at.y);
            compare(text("libraryRestoreTitle"), "Replace everything?");
            waitForRendering(app.contentItem);
            for (var name of ["libraryRestoreReplaceNow", "libraryRestoreBackUp", "libraryRestoreBack"]) {
                var button = part(name);
                mouseClick(button, button.width / 2, button.height / 2);
            }
            compare(calls("replaceRestore"), 0);
            compare(text("libraryRestoreTitle"), "Replace everything?");
            verify(sheet.visible);
            // A press that begins too early is none, however long it is held.
            var now = part("libraryRestoreReplaceNow");
            mousePress(now, now.width / 2, now.height / 2);
            sheet.settlesAfter = 1;
            tryCompare(sheet, "settled", true);
            mouseRelease(now, now.width / 2, now.height / 2);
            compare(calls("replaceRestore"), 0);
            mouseClick(now, now.width / 2, now.height / 2);
            compare(calls("replaceRestore"), 1);
        }

        // Return that is held on Add: it adds once, and the question that comes then is not answered by it.
        function test_held_return() {
            ask(some);
            tryCompare(sheet, "settled", true);
            var add = part("libraryRestoreAdd");
            add.forceActiveFocus();
            testContext.sendKey(add, Qt.Key_Return, Qt.NoModifier, true, false);
            compare(calls("addRestore"), 1);
            answer({ok: false, action: "add", error: "Changed", question: some});
            add.forceActiveFocus();
            testContext.sendKey(add, Qt.Key_Return, Qt.NoModifier, true, true);
            tryCompare(sheet, "settled", true);
            testContext.sendKey(add, Qt.Key_Return, Qt.NoModifier, true, true);
            compare(calls("addRestore"), 1);
            testContext.sendKey(add, Qt.Key_Return, Qt.NoModifier, false, false);
        }

        // What keeps everything from being replaced is read out with the question, and again when it changes. The session
        // can be stopped here, and the staged backup stays.
        function test_replace_waits_for_a_session() {
            testContext.setLifecyclePhase(2);
            ask(some);
            verify(part("libraryRestoreAdd").enabled, "adding waits too");
            verify(!part("libraryRestoreReplace").enabled);
            compare(text("libraryRestoreObstacle"), "Replacing everything: Stop listening first.");
            verify(sheet.announced.indexOf("Replacing everything: Stop listening first.") > 0);
            compare(text("libraryRestoreStop"), "Stop listening");
            part("libraryRestoreStop").forceActiveFocus();
            var stops = decoderHost.stopCalls();
            part("libraryRestoreStop").activate();
            compare(decoderHost.stopCalls(), stops + 1);
            testContext.setLifecyclePhase(0);
            tryCompare(part("libraryRestoreReplace"), "enabled", true);
            compare(text("libraryRestoreObstacle"), "");
            compare(sheet.announced, "Everything can be replaced now.");
            verify(part("libraryRestoreCancel").activeFocus, "the keyboard stays on a button that is gone");
            verify(!part("libraryRestoreStop").visible);
            compare(calls("discardRestore"), 0);
            tryCompare(sheet, "settled", true);
            testContext.setLifecyclePhase(2);
            compare(sheet.announced, "Replacing everything: Stop listening first.");
            verify(!sheet.settled, "what changed has not stood yet");
        }

        function test_settings_that_cannot_be_read() {
            ask(Object.assign({}, some, {settingsUnread: true}));
            verify(part("libraryRestoreAdd").visible);
            verify(!part("libraryRestoreReplace").enabled);
            compare(text("libraryRestoreObstacle"), "Replacing everything: The backup's settings can't be read now. Try again, or choose the file again.");
        }

        function test_damaged_lists() {
            ask(Object.assign({}, some, {damaged: true}));
            press("libraryRestoreReplace");
            verify(text("libraryRestoreMessage").indexOf("What can't be read here goes too.") > 0);
        }

        function test_back_up_first_data() {
            return [{tag: "saved"}, {tag: "not saved"}, {tag: "cancelled"}];
        }
        function test_back_up_first(data) {
            ask(some);
            press("libraryRestoreReplace");
            press("libraryRestoreBackUp");
            verify(!sheet.visible);
            tryCompare(part("backupPassphraseSheet"), "visible", true);
            compare(part("backupPassphraseField").text, "");
            if (data.tag === "cancelled") {
                part("backupExportCancel").activate();
            } else {
                part("backupPassphraseField").text = pass;
                part("backupConfirmField").text = pass;
                part("backupEncryptButton").activate();
                compare(calls("prepareExport"), 1);
                verify(testContext.emitBackup("exportPrepared", {ok: true, error: "", summary: {}, notIncluded: []}));
                var picker = part("backupSavePicker");
                tryCompare(picker, "visible", true);
                var request = testContext.lastDocumentRequest();
                compare(request.kind, "save");
                testContext.answerDocumentPicked(request.id, "content://test/mine.dsdbak", "mine.dsdbak", false);
                compare(calls("saveExport"), 1);
                verify(testContext.emitBackup("exportFinished", {ok: data.tag === "saved", error: data.tag === "saved" ? "" : "Io", summary: {}, notIncluded: []}));
            }
            // What goes can be another number by now, so it is asked anew, and nothing but leaving can be pressed meanwhile.
            tryCompare(sheet, "visible", true);
            compare(calls("askRestore"), 1);
            compare(text("libraryRestoreTitle"), "Looking at your lists…");
            verify(part("libraryRestoreCancel").visible && part("libraryRestoreCancel").activeFocus);
            verify(!part("libraryRestoreAdd").visible && !part("libraryRestoreReplace").visible && !part("libraryRestoreReplaceNow").visible && !part("libraryRestoreAsk").visible);
            answer({ok: true, action: "ask", question: Object.assign({}, some, {goes: {systems: 21}})});
            compare(calls("inspectRestore"), 1, "the backup was opened again");
            compare(calls("discardRestore"), 0, "the staged backup went");
            tryCompare(sheet, "visible", true);
            verify(!part("backupPassphraseSheet").visible && !part("backupSavingSheet").visible);
            compare(part("backupPassphraseField").text, "");
            compare(text("libraryRestoreTitle"), "Replace everything?");
            verify(text("libraryRestoreMessage").indexOf("This removes 21 systems,") === 0, text("libraryRestoreMessage"));
            compare(text("libraryRestoreLine"), data.tag === "saved" ? "Backup saved." : data.tag === "cancelled" ? "" : "Couldn't save the backup there. Try again, or choose another place.");
            verify(part("libraryRestoreBack").activeFocus);
            press("libraryRestoreReplaceNow");
            compare(calls("replaceRestore"), 1);
        }

        readonly property var rest: Object.assign({}, some, {adds: {scanLists: 1, files: 1}, versions: 0})
        readonly property string unknown: "Your lists could not be read just now. Try again."
        function test_answers_data() {
            return [
                {tag: "changed", result: {error: "Changed", question: none}, title: "Nothing new to add", line: "Something changed meanwhile. Look at it again."},
                {tag: "changed, replacing", replaces: true, result: {error: "Changed", question: none}, title: "Replace everything?", line: "Something changed meanwhile. Look at it again."},
                {tag: "partly", result: {error: "Partly", "in": {profiles: 1, files: 4}, question: rest}, title: "Add this backup?",
                    line: "Added 1 decryption profile and 4 imported files. 1 scan list and 1 imported file are still to add. Try again to add the rest."},
                {tag: "partly, and no new plan", result: {error: "Partly", "in": {systems: 2}}, unknown: true,
                    line: "Added 2 systems. The rest is still to add. Try again to add the rest."},
                {tag: "nothing yet", result: {error: "Partly", "in": {systems: 0, files: 0}, question: Object.assign({}, some, {adds: {systems: 1}})}, title: "Add this backup?",
                    line: "Nothing was added yet. 1 system is still to add. Try again to add the rest."},
                {tag: "files alone", result: {error: "Partly", "in": {files: 2}, leftFiles: 1, question: rest}, title: "Add this backup?",
                    line: "Added 2 imported files. 1 scan list and 1 imported file are still to add. Try again to add the rest. 1 file couldn't be put back as it was. The log names it."},
                {tag: "uncertain", result: {error: "Uncertain"}, unknown: true,
                    line: "The system reported an error, and it can't be told whether the rest was added. Try again to add the rest."},
                {tag: "uncertain, with what is known", result: {error: "Uncertain", "in": {systems: 2, files: 1}}, unknown: true,
                    line: "Added 2 systems and 1 imported file. The system reported an error, and it can't be told whether the rest was added. Try again to add the rest."},
                {tag: "uncertain, but it is in", result: {error: "Uncertain", "in": {systems: 2}, question: none}, title: "Nothing new to add",
                    line: "All saved lists and files of this backup are here now."},
                {tag: "uncertain, and no plan to add", result: {error: "Uncertain", question: Object.assign({}, none, {addText: "Your lists cannot be read now."})}, title: "Add this backup?",
                    line: "The system reported an error, and it can't be told whether the rest was added. Try again to add the rest."},
                {tag: "not replaced", replaces: true, result: {error: "NotReplaced", text: "It was not saved. The log says why.", question: some}, title: "Replace everything?",
                    line: "It was not saved. The log says why. Imported files of this backup can be here now."},
                {tag: "in use", replaces: true, result: {error: "InUse", usedBy: "in use by the terminal program", question: some}, title: "Replace everything?",
                    line: "The terminal program is running a session. Stop it there, then try again."},
                {tag: "in use by one that starts", replaces: true, result: {error: "InUse", usedBy: "in use by the desktop window, which is starting; try again", question: some}, title: "Replace everything?",
                    line: "Another DSD-neo is starting. Try again in a moment."},
                {tag: "the library's reason", result: {error: "Library", text: "Your lists cannot be read now.", question: some}, title: "Add this backup?", line: "Your lists cannot be read now."},
                {tag: "in use, and no new plan", replaces: true, result: {error: "InUse", usedBy: "in use by the terminal program"}, unknown: true,
                    line: "The terminal program is running a session. Stop it there, then try again."}
            ];
        }
        function test_answers(data) {
            ask(some);
            if (data.replaces)
                press("libraryRestoreReplace");
            press(data.replaces ? "libraryRestoreReplaceNow" : "libraryRestoreAdd");
            answer(Object.assign({ok: false, action: data.replaces ? "replace" : "add"}, data.result));
            verify(sheet.visible && flow.active, "the staged backup stays");
            compare(text("libraryRestoreLine"), data.line);
            compare(sheet.announced.indexOf(data.line), 0, "it is not read out");
            if (!data.unknown) {
                compare(text("libraryRestoreTitle"), data.title);
                return;
            }
            // No number of before is shown, and nothing can be answered but to look again.
            compare(text("libraryRestoreMessage"), unknown);
            verify(!part("libraryRestoreAdd").visible && !part("libraryRestoreReplace").visible);
            press("libraryRestoreAsk");
            compare(calls("askRestore"), 1);
            compare(text("libraryRestoreTitle"), "Looking at your lists…");
            answer({ok: false, action: "ask", error: "Library", text: "Your lists cannot be read now."});
            compare(text("libraryRestoreMessage"), unknown);
            compare(text("libraryRestoreLine"), "Your lists cannot be read now.");
            press("libraryRestoreAsk");
            answer({ok: true, action: "ask", question: some});
            compare(text("libraryRestoreTitle"), data.replaces ? "Replace everything?" : "Add this backup?");
            compare(text("libraryRestoreLine"), "");
            press(data.replaces ? "libraryRestoreReplaceNow" : "libraryRestoreAdd");
            compare(calls(data.replaces ? "replaceRestore" : "addRestore"), 2);
        }

        // One of the two could not be worked out: it can be tried again, for both.
        function test_half_a_question_data() {
            return [{tag: "add", change: {addText: "Another program is using your lists right now. Try again."}},
                    {tag: "replace", change: {replaceText: "Another program is using your lists right now. Try again."}},
                    {tag: "its settings", change: {settingsUnread: true}}];
        }
        function test_half_a_question(data) {
            ask(Object.assign({}, some, data.change));
            verify(part("libraryRestoreAsk").visible);
            compare(part("libraryRestoreAdd").visible, data.tag !== "add");
            compare(part("libraryRestoreReplace").enabled, data.tag === "add");
            press("libraryRestoreAsk");
            compare(calls("askRestore"), 1);
            answer({ok: true, action: "ask", question: some});
            verify(!part("libraryRestoreAsk").visible);
            press("libraryRestoreAdd");
            compare(calls("addRestore"), 1);
        }

        // It can be left while the lists are looked at, and is over once that is done: nothing is asked any more.
        function test_left_while_looking_data() {
            return [{tag: "button", back: false}, {tag: "back", back: true}];
        }
        function test_left_while_looking(data) {
            ask(Object.assign({}, some, {settingsUnread: true}));
            press("libraryRestoreAsk");
            if (data.back)
                Ui.Navigation.back(app);
            else
                press("libraryRestoreCancel");
            verify(!sheet.visible);
            compare(calls("discardRestore"), 0, "the worker reads it");
            answer({ok: true, action: "ask", question: some});
            verify(!sheet.visible && !flow.active);
            compare(calls("discardRestore"), 1);
        }

        // A session began before the press came through: nobody looked at the lists, so that comes first.
        function test_refused_for_a_session() {
            ask(some);
            press("libraryRestoreReplace");
            press("libraryRestoreReplaceNow");
            answer({ok: false, action: "replace", error: "SessionActive"});
            compare(calls("askRestore"), 1);
            compare(text("libraryRestoreTitle"), "Looking at your lists…");
            answer({ok: true, action: "ask", question: some});
            compare(text("libraryRestoreTitle"), "Replace everything?");
            verify(text("libraryRestoreLine").length > 0);
        }

        // Stop goes, and what is under it moves up: the second click of a pair finds another button there. So it is also when
        // something else keeps everything from being replaced, which does not change then.
        function test_stop_goes() {
            testContext.setLifecyclePhase(2);
            ask(Object.assign({}, some, {settingsUnread: true}));
            tryCompare(sheet, "settled", true);
            part("libraryRestoreStop").forceActiveFocus();
            sheet.settlesAfter = 600000;
            testContext.setLifecyclePhase(0);
            tryCompare(part("libraryRestoreStop"), "visible", false);
            verify(!sheet.settled, "the buttons moved");
            verify(part("libraryRestoreCancel").activeFocus);
            waitForRendering(app.contentItem);
            mouseClick(part("libraryRestoreAdd"));
            compare(calls("addRestore"), 0);
            sheet.settlesAfter = 1;
            tryCompare(sheet, "settled", true);
            // As does a sheet of another width, where the text needs more lines.
            sheet.settlesAfter = 600000;
            app.width = 420;
            tryCompare(sheet, "settled", false);
        }

        // A receiver that never answers: a desktop session can be stopped while it starts, as on the Monitor.
        function test_stop_while_it_starts_data() {
            return [{tag: "desktop", desktop: true}, {tag: "phone", desktop: false}];
        }
        function test_stop_while_it_starts(data) {
            testContext.setDesktopHost(data.desktop);
            testContext.setLifecyclePhase(1);
            ask(some);
            verify(part("libraryRestoreStop").visible);
            compare(part("libraryRestoreStop").enabled, data.desktop);
            testContext.setDesktopHost(false);
        }

        function test_settings_not_saved() {
            ask(some);
            press("libraryRestoreReplace");
            press("libraryRestoreReplaceNow");
            answer({ok: true, action: "replace", settingsSaved: false});
            compare(findChild(settings, "settingsBackupNotice").text, "Your lists are the backup's now. Some settings of this window couldn't be saved. Look through Settings.");
        }

        function test_unreadable_lists() {
            testContext.setBackup("unreadableFiles", ["library/scan_lists.json"]);
            flow.beginExport();
            verify(!flow.active);
            compare(findChild(settings, "settingsBackupNotice").text, "Your lists can't be read now, so no backup was made. Try again.");
        }
    }
}
