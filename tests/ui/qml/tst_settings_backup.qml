// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #580: the Settings Backup card, the one backup flow Main owns for both
// Settings instances, and the restore result card on Home. `backup` is the
// recording fake in qml_backup_recorder.h (qml_test_context.h installs it); a
// case drives its results through testContext and reads back what the screens
// asked for. The pickers ask the host (issue #829), which a case answers
// through testContext as Android's picker would.
Item {
    width: 420
    height: 900
    Loader {
        id: appLoader
        anchors.fill: parent
    }

    TestCase {
        name: "SettingsBackup"
        when: windowShown
        property var app: null
        property var flow: null
        property var settings: null
        property int usbRow: -1
        property bool savedAutoStart: false
        property bool savedOnboarding: false
        readonly property string pass: "correct horse battery"
        // Mixed case and escapes, which a QUrl would rewrite (#829 B1): the model gets it as picked.
        readonly property string pickedReference: "content://com.Example.Documents/document/primary%3ABackups%2Fmy%20phone.dsdbak"
        readonly property var fullSummary: ({
                createdAt: 1760000000,
                app: "1.4.0",
                systems: 3,
                scanLists: 2,
                libraryFiles: 5,
                profiles: 1,
                ranges: 2,
                avoids: 4,
                recordingsToChoose: 2,
                systemsWithExtraArgs: 1,
                appExtraArgs: false,
                notIncluded: []
            })

        function init() {
            testContext.useLifecycleHost(true);
            testContext.resetBackup();
            testContext.resetHostPlayback();
            savedAutoStart = prefs.autoStartOnAttach;
            savedOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            loadMain();
        }

        function loadMain() {
            appLoader.source = uiDir + "/Main.qml";
            app = appLoader.item;
            verify(app !== null);
            app.currentTab = 2;
            settings = findChild(app, "idleSettingsScreen");
            flow = findChild(app, "backupFlow");
            verify(settings !== null);
            verify(flow !== null);
            // Keys and taps go to the active window, and Main is its own. The
            // first window a run activates reports active a turn before its
            // focus-in lands, and only then can an item take keyboard focus.
            app.requestActivate();
            tryCompare(app, "active", true);
            tryCompare(app.contentItem, "activeFocus", true);
            tryVerify(function () {
                return settings.visible && settings.opacity > 0.9;
            });
        }

        function cleanup() {
            // Close what a case left open before Main goes, so no field keeps focus through teardown.
            Ui.Navigation.clearInput(app);
            for (var modal of Ui.Navigation.modals.slice())
                modal.visible = false;
            appLoader.source = "";
            app = null;
            flow = null;
            settings = null;
            testContext.setDocumentPickerSupported(true);
            testContext.resetLocalDay();
            if (Ui.FileBrowser.request)
                Ui.FileBrowser.dismiss(Ui.FileBrowser.request.token);
            testContext.setFileBrowserSupported(false);
            testContext.setPrefs("chooseFilesInApp", false);
            testContext.resetBackup();
            testContext.setScanTestUsb(false, false);
            testContext.setLifecyclePhase(0);
            if (usbRow >= 0)
                savedSystems.remove(usbRow);
            usbRow = -1;
            prefs.autoStartOnAttach = savedAutoStart;
            prefs.onboardingDone = savedOnboarding;
            prefs.lastStartedKind = "";
            prefs.lastStartedUid = "";
            testContext.useLifecycleHost(false);
        }

        // ---- helpers ----

        function calls(name) {
            return testContext.backupCalls().filter(function (call) {
                return call.name === name;
            });
        }
        function lastFlowActive() {
            var list = calls("setFlowActive");
            return list.length ? list[list.length - 1].args[0] : undefined;
        }
        function part(name) {
            var found = findChild(flow, name);
            verify(found !== null, name);
            return found;
        }
        function count(item, name) {
            var n = item.objectName === name ? 1 : 0;
            for (var child of item.children || [])
                n += count(child, name);
            return n;
        }
        // Accessible names of the buttons a surface offers right now.
        function buttons(item) {
            var names = [];
            for (var child of item.children || []) {
                if (!child.visible)
                    continue;
                if (child.Accessible.role === Accessible.Button)
                    names.push(child.Accessible.name);
                names = names.concat(buttons(child));
            }
            return names;
        }
        function typePassphrases(first, second) {
            part("backupPassphraseField").text = first;
            part("backupConfirmField").text = second;
        }
        function openExport() {
            findChild(settings, "settingsBackupExportRow").activate();
            tryCompare(part("backupPassphraseSheet"), "visible", true);
        }
        function encrypt() {
            openExport();
            typePassphrases(pass, pass);
            part("backupEncryptButton").activate();
            compare(calls("prepareExport").length, 1);
        }
        function toSavePicker(notIncluded) {
            encrypt();
            verify(testContext.emitBackup("exportPrepared", {ok: true, error: "", summary: {}, notIncluded: notIncluded || []}));
            var picker = part("backupSavePicker");
            tryCompare(picker, "visible", true);
            return picker;
        }
        // The host's last request, which must be the kind the picker asks for.
        function request(kind) {
            var last = testContext.lastDocumentRequest();
            compare(last.kind, kind);
            return last;
        }
        // The answers Android's picker gives the request a picker waits on.
        function pick(picker, reference, displayName, inDownloads) {
            verify(picker.visible);
            testContext.answerDocumentPicked(request(picker.mode).id, reference, displayName || "phone.dsdbak", inDownloads === true);
        }
        function backOut(picker) {
            verify(picker.visible);
            testContext.answerDocumentCancelled(request(picker.mode).id);
        }
        function fail(picker, reason) {
            verify(picker.visible);
            testContext.answerDocumentUnavailable(request(picker.mode).id, reason);
        }
        function toUnlock() {
            flow.restoreFromReference(pickedReference);
            tryCompare(part("backupUnlockSheet"), "visible", true);
        }
        function unlock() {
            toUnlock();
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            compare(calls("inspectRestore").length, 1);
        }
        function toConfirm(summary) {
            unlock();
            verify(testContext.emitBackup("inspectFinished", {ok: true, error: "", summary: summary || fullSummary}));
            var confirm = part("backupConfirmRestore");
            tryCompare(confirm, "visible", true);
            return confirm;
        }
        function armUsbStart() {
            usbRow = savedSystems.count;
            savedSystems.add({name: "Backup USB", sourceType: "usb", freqMhz: "851.5"});
            testContext.setScanTestUsb(true, false);
            app.startSystem(usbRow);
            verify(app.awaitingUsbAccess);
            verify(app.pendingStart !== null);
        }
        function dismissBy(sheet, method) {
            if (method === "back")
                verify(Ui.Navigation.back(app), "Back consumes the sheet");
            else if (method === "host")
                decoderHost.backRequested();
            else if (method === "escape")
                keyClick(Qt.Key_Escape);
            else
                mouseClick(sheet, 2, 2);
        }
        function notice(screen) {
            return findChild(screen || settings, "settingsBackupNotice");
        }
        // Issue #828: the notice sits under the row of the action it reports
        // on, with the card's divider after it: an export's between Export
        // backup and Restore from backup, a restore's under Restore.
        function verifyNoticeUnder(action) {
            var screen = settings;
            waitForRendering(screen);
            var line = notice();
            verify(line.visible && line.text.length > 0, "a notice is shown");
            var exportRow = findChild(screen, "settingsBackupExportRow");
            var restoreRow = findChild(screen, "settingsBackupRestoreRow");
            var top = line.mapToItem(screen, 0, 0).y;
            var bottom = line.mapToItem(screen, 0, line.height).y;
            var exportBottom = exportRow.mapToItem(screen, 0, exportRow.height).y;
            var restoreTop = restoreRow.mapToItem(screen, 0, 0).y;
            var restoreBottom = restoreRow.mapToItem(screen, 0, restoreRow.height).y;
            if (action === "export") {
                verify(top >= exportBottom - 0.5 && bottom <= restoreTop + 0.5,
                       "an export's notice sits between Export and Restore: " + [exportBottom, top, bottom, restoreTop]);
                verify(!exportRow.showDivider, "the divider goes below the notice");
                verify(findChild(screen, "settingsBackupExportNoticeSlot").visible);
            } else {
                verify(top >= restoreBottom - 0.5, "a restore's notice sits under Restore: " + [restoreBottom, top]);
                verify(exportRow.showDivider, "Export keeps its divider");
                verify(!findChild(screen, "settingsBackupExportNoticeSlot").visible);
            }
        }

        // ---- the Settings card ----

        function verifyCard(screen, listening) {
            var header = findChild(screen, "settingsBackupHeader");
            verify(header !== null);
            compare(header.text, "Backup");
            var exportRow = findChild(screen, "settingsBackupExportRow");
            compare(exportRow.title, "Export backup");
            compare(exportRow.subtitle, "Encrypted file with your settings, systems, scan lists, imported files and keys");
            var restoreRow = findChild(screen, "settingsBackupRestoreRow");
            compare(restoreRow.title, "Restore from backup");
            // A restore replaces what a session uses: it waits for Stop.
            compare(restoreRow.subtitle, listening ? "Stop listening to restore" : "Replaces your setup on this phone");
            compare(restoreRow.enabled, !listening);
            verify(exportRow.height >= Ui.Theme.minimumTouchSize);
            verify(restoreRow.height >= Ui.Theme.minimumTouchSize);
            // The card sits right before About & support.
            verify(header.mapToItem(screen, 0, 0).y < findChild(screen, "settingsSupportHeader").mapToItem(screen, 0, 0).y);
        }

        function test_card_in_both_settings_instances() {
            compare(count(app.contentItem, "backupFlow"), 1, "one flow serves both Settings screens");
            verifyCard(settings, false);
            openExport();
            compare(flow.step, "exportPassphrase");
            part("backupExportCancel").activate();
            tryCompare(part("backupPassphraseSheet"), "visible", false);
            compare(backup.flowActive, false);

            testContext.setLifecyclePhase(2);
            tryCompare(app, "monitorMode", true);
            app.sessionDestination = "settings";
            var session = findChild(app, "sessionSettingsScreen");
            tryVerify(function () {
                return session.visible;
            });
            compare(backup.restoreAllowed, false);
            verifyCard(session, true);
            findChild(session, "settingsBackupExportRow").activate();
            tryCompare(part("backupPassphraseSheet"), "visible", true);
            compare(flow.step, "exportPassphrase");
            verify(backup.flowActive);
            part("backupExportCancel").activate();
            tryCompare(part("backupPassphraseSheet"), "visible", false);
            compare(lastFlowActive(), false);
            app.sessionDestination = "";
        }

        // Why the lists are not shared with the terminal program, where somebody looks for them; else nothing of it.
        function test_why_the_lists_are_its_own() {
            var line = findChild(settings, "settingsListsWhyOwn");
            compare(libraryNotices.whyOwn, "");
            compare(settings.whyOwnLists, "");
            verify(!line.visible);
            compare(findChild(settings, "settingsBackupHeader").text, "Backup");
            settings.whyOwnLists = "There was not enough room on the disk to share your lists. Free some space, then open DSD-neo again.";
            verify(line.visible);
            compare(line.text, settings.whyOwnLists);
            compare(findChild(settings, "settingsBackupHeader").text, "Backup and lists");
            settings.whyOwnLists = "";
        }

        function test_restore_row_follows_restore_allowed_data() {
            return [
                // A job on the worker shuts the row but is no reason to stop listening.
                {tag: "busy", busy: true, phase: 0, subtitle: "Replaces your setup on this phone"},
                {tag: "listening", busy: false, phase: 2, subtitle: "Stop listening to restore"},
                {tag: "starting", busy: false, phase: 1, subtitle: "Stop listening to restore"}
            ];
        }

        function test_restore_row_follows_restore_allowed(data) {
            var row = findChild(settings, "settingsBackupRestoreRow");
            verify(row.enabled);
            verify(testContext.setBackup("busy", data.busy));
            testContext.setLifecyclePhase(data.phase);
            compare(backup.restoreAllowed, false);
            compare(row.enabled, false);
            compare(row.subtitle, data.subtitle);
            compare(row.showCaret, false);
            row.activate();
            flow.beginRestore();
            compare(flow.step, "");
            compare(calls("setFlowActive").length, 0);
            compare(part("backupOpenPicker").visible, false);
            verify(testContext.setBackup("busy", false));
            testContext.setLifecyclePhase(0);
            compare(backup.restoreAllowed, true);
            verify(row.enabled);
            compare(row.subtitle, "Replaces your setup on this phone");
        }

        // #831: a restore from a document already chosen says whether it
        // started; refused, it takes no step and leaves the flow as it was.
        function test_restore_from_reference_refused_data() {
            return [
                {tag: "listening", phase: 2},
                {tag: "starting", phase: 1},
                {tag: "busy", busy: true},
                {tag: "restore waiting", pending: true},
                {tag: "another step open", picker: true}
            ];
        }
        function test_restore_from_reference_refused(data) {
            if (data.phase)
                testContext.setLifecyclePhase(data.phase);
            if (data.busy)
                verify(testContext.setBackup("busy", true));
            if (data.pending)
                verify(testContext.setBackup("restorePending", true));
            var step = "";
            if (data.picker) {
                flow.beginRestore();
                step = "restorePicker";
            }
            compare(flow.step, step);
            var flowCalls = calls("setFlowActive").length;
            compare(flow.restoreFromReference(pickedReference), false);
            compare(flow.step, step, "no step was taken");
            compare(calls("setFlowActive").length, flowCalls);
            compare(calls("inspectRestore").length, 0);
            compare(part("backupUnlockSheet").visible, false);
        }
        function test_restore_from_reference_starts_the_unlock() {
            compare(flow.restoreFromReference(pickedReference), true);
            compare(flow.step, "unlock");
            tryCompare(part("backupUnlockSheet"), "visible", true);
            compare(lastFlowActive(), true);
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            compare(calls("inspectRestore")[0].args[0], pickedReference, "the reference reaches the model as given");
        }

        function test_export_focus_returns_to_its_row() {
            var row = findChild(settings, "settingsBackupExportRow");
            row.forceActiveFocus();
            keyClick(Qt.Key_Space);
            var sheet = part("backupPassphraseSheet");
            tryCompare(sheet, "visible", true);
            tryCompare(part("backupPassphraseField").input, "activeFocus", true);
            compare(part("backupPassphraseField").input.echoMode, TextInput.Password);
            verify(part("backupPassphraseField").input.Accessible.passwordEdit);
            keyClick(Qt.Key_Escape);
            tryCompare(sheet, "visible", false);
            tryCompare(row, "activeFocus", true);
            compare(lastFlowActive(), false);
        }

        // ---- export ----

        function test_export_passphrase_rules_data() {
            return [
                {tag: "empty", first: "", second: "", field: "backupPassphraseField", error: "Use at least 8 characters."},
                {tag: "seven characters", first: "seven77", second: "seven77", field: "backupPassphraseField", error: "Use at least 8 characters."},
                // Eight UTF-16 units but four characters: counted the way the model counts.
                {tag: "surrogate pairs", first: "😀😀😀😀", second: "😀😀😀😀", field: "backupPassphraseField", error: "Use at least 8 characters."},
                // Eight units that normalize to seven characters.
                {tag: "decomposed accent", first: "abcdefé", second: "abcdefé", field: "backupPassphraseField", error: "Use at least 8 characters."},
                {tag: "mismatch", first: "correct horse battery", second: "correct horse battery!", field: "backupConfirmField", error: "The passphrases don't match."}
            ];
        }

        function test_export_passphrase_rules(data) {
            openExport();
            typePassphrases(data.first, data.second);
            part("backupEncryptButton").activate();
            compare(part(data.field).error, data.error);
            compare(calls("prepareExport").length, 0);
            verify(part("backupPassphraseSheet").visible);
            compare(flow.step, "exportPassphrase");
            // Editing clears the message, and a good pair encrypts.
            typePassphrases(pass, pass);
            compare(part(data.field).error, "");
            part("backupEncryptButton").activate();
            compare(calls("prepareExport").length, 1);
            compare(calls("prepareExport")[0].args[0], pass);
        }

        function test_show_passphrases_reveals_both_fields() {
            openExport();
            var show = part("backupShowPassphrases");
            compare(show.checked, false);
            show.toggle();
            compare(part("backupPassphraseField").input.echoMode, TextInput.Normal);
            compare(part("backupConfirmField").input.echoMode, TextInput.Normal);
            show.toggle();
            compare(part("backupPassphraseField").input.echoMode, TextInput.Password);
            compare(part("backupConfirmField").input.echoMode, TextInput.Password);
            // Reopening starts hidden again.
            show.toggle();
            part("backupExportCancel").activate();
            openExport();
            compare(part("backupShowPassphrases").checked, false);
            compare(part("backupPassphraseField").input.echoMode, TextInput.Password);
        }

        function test_show_passphrase_on_unlock() {
            toUnlock();
            var show = part("backupShowUnlockPassphrase");
            var field = part("backupUnlockField");
            compare(show.checked, false);
            show.toggle();
            compare(field.input.echoMode, TextInput.Normal);
            show.toggle();
            compare(field.input.echoMode, TextInput.Password);
            show.toggle();
            part("backupUnlockCancel").activate();
            toUnlock();
            compare(part("backupShowUnlockPassphrase").checked, false, "reopening starts hidden");
            compare(field.input.echoMode, TextInput.Password);
        }

        function tapBeside(sheet) {
            var x = 4, y = sheet.height / 2;
            verify(!sheet.hitsPanel(x, y), "the side margin lies outside the panel");
            mouseClick(sheet, x, y);
        }
        function shownDiscard(item) {
            if (!item || !item.visible)
                return null;
            if (item.accessibleName === "Discard changes?")
                return item;
            for (var child of item.children) {
                var found = shownDiscard(child);
                if (found)
                    return found;
            }
            return null;
        }
        function dismissTyped(sheet, method) {
            if (method === "cancel")
                part(sheet.objectName === "backupPassphraseSheet" ? "backupExportCancel" : "backupUnlockCancel").activate();
            else
                dismissBy(sheet, method);
        }
        // A typed passphrase is not thrown away by Cancel, Back or Escape: the
        // sheet asks first (issue #718: Cancel used to skip the question).
        function test_typed_passphrase_asks_before_cancel_data() {
            return [
                {tag: "export by Cancel", step: "export", method: "cancel", field: "backupPassphraseField"},
                {tag: "export confirm only by Cancel", step: "export", method: "cancel", field: "backupConfirmField"},
                {tag: "export by Back", step: "export", method: "back", field: "backupPassphraseField"},
                {tag: "export by Escape", step: "export", method: "escape", field: "backupConfirmField"},
                {tag: "export by host Back", step: "export", method: "host", field: "backupPassphraseField"},
                {tag: "unlock by Cancel", step: "unlock", method: "cancel", field: "backupUnlockField"},
                {tag: "unlock by Back", step: "unlock", method: "back", field: "backupUnlockField"},
                {tag: "unlock by Escape", step: "unlock", method: "escape", field: "backupUnlockField"}
            ];
        }
        // Issue #718: both passphrase sheets are forms. A tap beside the panel
        // keeps them open and asks nothing, typed or not.
        function test_tap_beside_keeps_the_passphrase_sheets_data() {
            return [
                {tag: "export, empty", step: "export", field: "", text: ""},
                {tag: "export, typed", step: "export", field: "backupPassphraseField", text: "half typed"},
                {tag: "unlock, empty", step: "unlock", field: "", text: ""},
                {tag: "unlock, typed", step: "unlock", field: "backupUnlockField", text: "half typed"}
            ];
        }
        function test_tap_beside_keeps_the_passphrase_sheets(data) {
            var exporting = data.step === "export";
            if (exporting)
                openExport();
            else
                toUnlock();
            var sheet = part(exporting ? "backupPassphraseSheet" : "backupUnlockSheet");
            waitForRendering(sheet);
            if (data.field.length)
                part(data.field).text = data.text;
            tapBeside(sheet);
            wait(50);
            verify(sheet.visible, "a tap beside the panel keeps the sheet");
            verify(!shownDiscard(sheet), "and asks nothing");
            compare(flow.step, exporting ? "exportPassphrase" : "unlock");
            if (data.field.length)
                compare(part(data.field).text, data.text);
            dismissTyped(sheet, "cancel");
            if (data.field.length)
                findChild(shownDiscard(sheet), "discardDialogDiscard").activate();
            tryCompare(sheet, "visible", false);
            compare(lastFlowActive(), false);
        }
        // A passphrase still composing on the keyboard counts as typed: Cancel
        // asks instead of dropping it unseen.
        function test_composing_passphrase_asks_before_cancel() {
            toUnlock();
            var sheet = part("backupUnlockSheet");
            waitForRendering(sheet);
            var field = part("backupUnlockField");
            field.input.forceActiveFocus();
            verify(testContext.composeText("secret"));
            compare(field.text, "");
            var cancel = part("backupUnlockCancel");
            mouseClick(cancel, cancel.width / 2, cancel.height / 2);
            verify(sheet.visible, "the composing passphrase survives Cancel");
            compare(field.text, "secret");
            var discard = shownDiscard(sheet);
            verify(discard !== null, "Cancel asks first");
            findChild(discard, "discardDialogDiscard").activate();
            tryCompare(sheet, "visible", false);
            compare(lastFlowActive(), false);
        }
        function test_typed_passphrase_asks_before_cancel(data) {
            var exporting = data.step === "export";
            if (exporting)
                openExport();
            else
                toUnlock();
            var sheet = part(exporting ? "backupPassphraseSheet" : "backupUnlockSheet");
            waitForRendering(sheet);
            var field = part(data.field);
            field.input.forceActiveFocus();
            field.text = "half typed";
            dismissTyped(sheet, data.method);
            verify(sheet.visible, "the typed passphrase survives the dismissal");
            compare(flow.step, exporting ? "exportPassphrase" : "unlock");
            var discard = shownDiscard(sheet);
            verify(discard !== null, "the sheet asks before discarding");
            findChild(discard, "discardDialogKeep").activate();
            verify(sheet.visible);
            compare(field.text, "half typed");
            tryVerify(function () { return Ui.Navigation.contains(sheet, app.activeFocusItem); }, 1000, "focus returns into the sheet");
            dismissTyped(sheet, data.method);
            discard = shownDiscard(sheet);
            verify(discard !== null);
            findChild(discard, "discardDialogDiscard").activate();
            tryCompare(sheet, "visible", false);
            compare(flow.step, "");
            compare(field.text, "");
            compare(calls("cancel").length, 0);
            compare(lastFlowActive(), false);
        }
        // Discarding returns focus to the row that opened the sheet.
        function test_discarded_passphrase_returns_focus_to_its_row() {
            var row = findChild(settings, "settingsBackupExportRow");
            row.forceActiveFocus();
            keyClick(Qt.Key_Space);
            var sheet = part("backupPassphraseSheet");
            tryCompare(sheet, "visible", true);
            tryCompare(part("backupPassphraseField").input, "activeFocus", true);
            keyClick("a");
            compare(part("backupPassphraseField").text, "a");
            keyClick(Qt.Key_Escape);
            verify(sheet.visible);
            var discard = shownDiscard(sheet);
            verify(discard !== null);
            findChild(discard, "discardDialogDiscard").activate();
            tryCompare(sheet, "visible", false);
            tryCompare(row, "activeFocus", true);
            compare(lastFlowActive(), false);
        }
        // The empty sheets and the file-problem sheet (no passphrase can open
        // that file) close on Cancel without asking. Issue #718: Cancel with a
        // typed passphrase asks, as Back and Escape do.
        function test_cancel_and_untyped_sheets_close_without_asking() {
            openExport();
            typePassphrases(pass, "");
            part("backupExportCancel").activate();
            verify(part("backupPassphraseSheet").visible, "a typed passphrase survives Cancel");
            findChild(shownDiscard(flow), "discardDialogDiscard").activate();
            tryCompare(part("backupPassphraseSheet"), "visible", false);
            verify(!shownDiscard(flow));
            openExport();
            part("backupExportCancel").activate();
            tryCompare(part("backupPassphraseSheet"), "visible", false);
            verify(!shownDiscard(flow));
            toUnlock();
            part("backupUnlockField").text = pass;
            part("backupUnlockCancel").activate();
            verify(part("backupUnlockSheet").visible, "a typed passphrase survives Cancel");
            findChild(shownDiscard(flow), "discardDialogDiscard").activate();
            tryCompare(part("backupUnlockSheet"), "visible", false);
            verify(!shownDiscard(flow));
            unlock();
            verify(testContext.emitBackup("inspectFinished", {ok: false, error: "Damaged", summary: {}}));
            verify(flow.fileProblem);
            part("backupUnlockCancel").activate();
            tryCompare(part("backupUnlockSheet"), "visible", false);
            verify(!shownDiscard(flow));
            compare(lastFlowActive(), false);
        }
        function test_cancel_before_encrypting_cancels_no_job() {
            openExport();
            typePassphrases(pass, pass);
            part("backupExportCancel").activate();
            findChild(shownDiscard(flow), "discardDialogDiscard").activate();
            tryCompare(part("backupPassphraseSheet"), "visible", false);
            compare(calls("cancel").length, 0);
            compare(calls("prepareExport").length, 0);
            compare(lastFlowActive(), false);
            compare(part("backupPassphraseField").text, "");
        }

        function test_export_saves_to_the_picked_document() {
            openExport();
            var sheet = part("backupPassphraseSheet");
            compare(sheet.accessibleName, "Encrypt backup");
            verify(part("backupExportWarning").text.indexOf("There is no recovery.") >= 0);
            // Issue #708: what stays behind names both kinds of recording.
            verify(part("backupExportScope").text.indexOf("Call history, call recordings, and replay recordings stay on this phone.") >= 0);
            typePassphrases(pass, pass);
            var button = part("backupEncryptButton");
            button.activate();
            compare(calls("prepareExport")[0].args[0], pass);
            compare(button.text, "Encrypting…");
            verify(!button.enabled);
            verify(!part("backupPassphraseField").enabled);
            verify(backup.flowActive);

            verify(testContext.emitBackup("exportPrepared", {ok: true, error: "", summary: {}, notIncluded: ["Imported file old.csv"]}));
            tryCompare(sheet, "visible", false);
            compare(part("backupPassphraseField").text, "");
            compare(part("backupConfirmField").text, "");
            var picker = part("backupSavePicker");
            verify(picker.visible);
            compare(picker.mode, "save");
            compare(picker.suggestedName, "dsd-neo-backup-2026-10-14.dsdbak");
            var asked = request("save");
            compare(asked.name, "dsd-neo-backup-2026-10-14.dsdbak");
            // Android knows no type for the extension: the host is asked for octet-stream outright.
            compare(asked.mime, "application/octet-stream");
            compare(picker.mimeType, "application/octet-stream");
            // The desktop dialog's one name filter and suffix.
            compare(picker.nameFilters.length, 1);
            verify(picker.nameFilters[0].indexOf("(*.dsdbak)") > 0);
            compare(picker.defaultSuffix, "dsdbak");
            compare(flow.step, "exportPicker");
            // No sheet is up while the picker is: flowActive alone holds auto-start.
            compare(Ui.Navigation.modals.length, 0);
            verify(backup.flowActive);
            verify(uiController.autoStartBlocked);

            pick(picker, pickedReference);
            compare(calls("saveExport").length, 1);
            compare(calls("saveExport")[0].args[0], pickedReference);
            compare(calls("discardExport").length, 0);
            var saving = part("backupSavingSheet");
            tryCompare(saving, "visible", true);
            // Saving offers no way out.
            for (var method of ["back", "host", "scrim"]) {
                dismissBy(saving, method);
                verify(saving.visible, method);
            }
            compare(buttons(saving), []);
            compare(calls("cancel").length, 0);
            compare(flow.step, "saving");

            verify(testContext.emitBackup("exportFinished", {ok: true, error: "", summary: {}, notIncluded: ["Imported file old.csv"]}));
            tryCompare(saving, "visible", false);
            compare(lastFlowActive(), false);
            verify(!backup.flowActive);
            compare(flow.step, "");
            var line = notice();
            verify(line.visible);
            compare(line.text.indexOf("Backup saved. "), 0);
            verify(line.text.indexOf("Imported file old.csv") > 0);
            // Saved where the picker said: no Download folder sentence.
            verify(line.text.indexOf("Download") < 0, line.text);
            compare(line.textFormat, Text.PlainText);
            compare(line.color, Ui.Theme.textSecondary);
            compare(line.Accessible.role, Accessible.StaticText);
            compare(notice(findChild(app, "sessionSettingsScreen")).text, line.text);
            verifyNoticeUnder("export");
        }

        function test_export_lists_at_most_a_few_missing_items() {
            var missing = [];
            for (var i = 1; i <= 9; ++i)
                missing.push("Imported file " + i + ".csv");
            pick(toSavePicker(missing), pickedReference);
            verify(testContext.emitBackup("exportFinished", {ok: true, error: "", summary: {}, notIncluded: missing}));
            var text = notice().text;
            verify(text.indexOf("Imported file 1.csv") > 0);
            verify(text.indexOf("Imported file 9.csv") < 0);
            verify(text.indexOf("4 more") > 0, text);
        }

        function test_export_picker_cancel_discards() {
            var picker = toSavePicker();
            backOut(picker);
            compare(calls("discardExport").length, 1);
            compare(calls("saveExport").length, 0);
            compare(lastFlowActive(), false);
            compare(flow.step, "");
            compare(notice().text, "");
        }

        // #829: a save the flow no longer waits for (its step moved on with
        // the picker still out) that comes back as a Download-folder row is
        // thrown away, since nothing will write it; one the user placed is no
        // row of the app's and is left alone.
        function test_export_unwanted_download_is_discarded_data() {
            return [
                {tag: "Download folder", reference: "content://media/external/downloads/43", inDownloads: true, discarded: ["content://media/external/downloads/43"]},
                {tag: "placed by the user", reference: pickedReference, inDownloads: false, discarded: []}
            ];
        }

        function test_export_unwanted_download_is_discarded(data) {
            var picker = toSavePicker();
            flow.step = "";
            pick(picker, data.reference, "dsd-neo-backup-2026-11-08.dsdbak", data.inDownloads);
            compare(calls("saveExport").length, 0, "the flow writes nothing");
            var discarded = testContext.documentCalls().filter(function (call) {
                return call.name === "discardPendingDownload";
            }).map(function (call) {
                return call.reference;
            });
            compare(discarded, data.discarded);
        }

        // #829: with no save picker the host saves to the Download folder and
        // names the file there; a name it cannot give falls back to "Backup saved.".
        function test_export_saved_to_downloads_data() {
            return [
                {tag: "named", reference: "content://media/external/downloads/41", name: "dsd-neo-backup-2026-10-14 (1).dsdbak", head: "Backup saved to Download/DSD-neo as dsd-neo-backup-2026-10-14 (1).dsdbak."},
                {tag: "no name", reference: "content://media/external/downloads/42", name: "", head: "Backup saved."}
            ];
        }

        function test_export_saved_to_downloads(data) {
            if (data.name.length)
                testContext.setSavedDocumentName(data.reference, data.name);
            var picker = toSavePicker(["Imported file old.csv"]);
            pick(picker, data.reference, "dsd-neo-backup-2026-10-14.dsdbak", true);
            verify(picker.savedToDownloads);
            compare(calls("saveExport")[0].args[0], data.reference);
            var said = flow.announcements;
            verify(testContext.emitBackup("exportFinished", {ok: true, error: "", summary: {}, notIncluded: ["Imported file old.csv"]}));
            tryCompare(part("backupSavingSheet"), "visible", false);
            compare(lastFlowActive(), false);
            var text = notice().text;
            // The sentence, then what the backup left out, as after a picked place.
            compare(text.indexOf(data.head + " "), 0, text);
            verify(text.indexOf("Imported file old.csv") > data.head.length, text);
            compare(notice().color, Ui.Theme.textSecondary);
            // Where the backup went is said only here, so it is read out, once.
            compare(flow.announcements, said + 1);
            compare(flow.announced, text);
        }

        // #829: no picker could ask where to save. The encrypted backup goes,
        // the flow ends, and the card says why, once.
        function test_export_picker_unavailable() {
            var picker = toSavePicker();
            var asked = request("save").id;
            var said = flow.announcements;
            fail(picker, "noSavePicker");
            var message = "This device has no save picker, and DSD-neo could not save to the Download folder.";
            compare(calls("discardExport").length, 1);
            compare(calls("saveExport").length, 0);
            compare(lastFlowActive(), false);
            verify(!backup.flowActive);
            verify(!uiController.autoStartBlocked);
            compare(flow.step, "");
            verify(!picker.visible);
            verify(!part("backupSavingSheet").visible);
            compare(notice().text, message);
            compare(notice().color, Ui.Theme.alert);
            compare(notice().Accessible.role, Accessible.AlertMessage);
            compare(flow.announcements, said + 1);
            compare(flow.announced, message);
            // A late answer for the same request changes nothing.
            testContext.answerDocumentPicked(asked, pickedReference, "phone.dsdbak", false);
            compare(calls("saveExport").length, 0);
            compare(flow.announcements, said + 1);
            // Back up works again.
            openExport();
            compare(flow.step, "exportPassphrase");
            verify(backup.flowActive);
            compare(notice().text, "");
        }

        function test_cancel_while_busy_data() {
            return [
                {tag: "encrypting by button", step: "encrypt", method: "button"},
                {tag: "encrypting by Back", step: "encrypt", method: "back"},
                {tag: "encrypting by Escape", step: "encrypt", method: "escape"},
                {tag: "checking by button", step: "inspect", method: "button"},
                {tag: "checking by host Back", step: "inspect", method: "host"},
                {tag: "checking by Escape", step: "inspect", method: "escape"}
            ];
        }

        function test_cancel_while_busy(data) {
            var exporting = data.step === "encrypt";
            if (exporting)
                encrypt();
            else
                unlock();
            var sheet = part(exporting ? "backupPassphraseSheet" : "backupUnlockSheet");
            if (data.method === "button")
                part(exporting ? "backupExportCancel" : "backupUnlockCancel").activate();
            else {
                if (data.method === "escape")
                    sheet.forceActiveFocus();
                dismissBy(sheet, data.method);
            }
            tryCompare(sheet, "visible", false);
            compare(calls("cancel").length, 1);
            compare(lastFlowActive(), false);
            compare(flow.step, "");
            // The model drops a cancelled job's result; a late one changes nothing here either.
            if (exporting) {
                testContext.emitBackup("exportPrepared", {ok: true, error: "", summary: {}, notIncluded: []});
                verify(!part("backupSavePicker").visible);
            } else {
                testContext.emitBackup("inspectFinished", {ok: true, error: "", summary: fullSummary});
                verify(!part("backupConfirmRestore").visible);
            }
            compare(calls("commitRestore").length, 0);
            compare(calls("saveExport").length, 0);
            compare(lastFlowActive(), false);
        }

        function test_export_prepare_errors_stay_in_the_sheet_data() {
            return [
                {tag: "PassphraseTooShort", field: "backupPassphraseField", text: "Use at least 8 characters."},
                {tag: "Io", field: "", text: "Couldn't create the backup. Free some storage and try again."},
                {tag: "TooLarge", field: "", text: "Your setup is too large for one backup."},
                {tag: "Busy", field: "", text: "Another backup task is still running. Try again in a moment."},
                {tag: "SourceChanged", field: "", text: "Your setup changed while the backup was being made. Try again."}
            ];
        }

        function test_export_prepare_errors_stay_in_the_sheet(data) {
            encrypt();
            // Focus is off the field, as after a keyboard user's Encrypt (and once the open's own focus has run).
            wait(0);
            part("backupPassphraseSheet").forceActiveFocus();
            verify(part("backupPassphraseSheet").activeFocus);
            verify(testContext.emitBackup("exportPrepared", {ok: false, error: data.tag, summary: {}, notIncluded: []}));
            var sheet = part("backupPassphraseSheet");
            verify(sheet.visible);
            compare(flow.step, "exportPassphrase");
            compare(part("backupEncryptButton").text, "Encrypt");
            verify(part("backupEncryptButton").enabled);
            verify(!part("backupSavePicker").visible);
            if (data.field.length)
                compare(part(data.field).error, data.text);
            else
                compare(part("backupExportError").text, data.text);
            compare(part("backupExportError").Accessible.role, Accessible.AlertMessage);
            compare(part("backupExportError").textFormat, Text.PlainText);
            verify(backup.flowActive);
            // Back in the field, ready to change the passphrase or try again.
            tryCompare(part("backupPassphraseField").input, "activeFocus", true);
        }

        // Issue #828: a backup that can't be made is refused at Export backup,
        // before any passphrase, naming each file with what to do next.
        function test_export_refused_before_the_passphrase_data() {
            var later = "That backup holds only what DSD-neo shows now.";
            return [
                {tag: "one list", files: ["saved_systems.json"], text: "Saved systems can't be read, so no backup was made. Save a change to Saved systems, then back up again. " + later},
                {tag: "settings", files: ["dsd-neo-app.ini"], text: "Settings can't be read, so no backup was made. Restart DSD-neo, then back up again. " + later},
                {tag: "three lists", files: ["scan_lists.json", "signal-search-ranges.json", "signal-search-history.v1.avoids.json"], text: "Scan lists, Signal search ranges and Signal search permanent avoids can't be read, so no backup was made. Save a change to each of Scan lists, Signal search ranges and Signal search permanent avoids, then back up again. " + later},
                {tag: "a list and settings", files: ["imported_files.json", "dsd-neo-app.ini"], text: "Imported files and Settings can't be read, so no backup was made. Save a change to Imported files, restart DSD-neo, then back up again. " + later},
                {tag: "two lists and settings", files: ["decryption_profiles.json", "signal-search-history.v1.avoids.json", "dsd-neo-app.ini"], text: "Decryption profiles, Signal search permanent avoids and Settings can't be read, so no backup was made. Save a change to each of Decryption profiles and Signal search permanent avoids, restart DSD-neo, then back up again. " + later}
            ];
        }

        function test_export_refused_before_the_passphrase(data) {
            // checkExport() answers them as a C++ QStringList, as the model does.
            verify(testContext.setBackup("unreadableFiles", data.files));
            findChild(settings, "settingsBackupExportRow").activate();
            wait(0);
            verify(!part("backupPassphraseSheet").visible);
            compare(flow.step, "");
            compare(calls("checkExport").length, 1);
            compare(calls("setFlowActive").length, 0);
            compare(calls("prepareExport").length, 0);
            compare(notice().text, data.text);
            compare(notice().color, Ui.Theme.alert);
            verifyNoticeUnder("export");
        }

        // A file that becomes unreadable after that check is still refused when
        // the export reads it; the flow ends there, since retyping can't help.
        function test_export_unreadable_at_export_lands_in_the_card() {
            encrypt();
            verify(testContext.emitBackup("exportPrepared", {ok: false, error: "Unreadable", summary: {}, notIncluded: [], unreadable: ["scan_lists.json"]}));
            tryCompare(part("backupPassphraseSheet"), "visible", false);
            compare(flow.step, "");
            compare(lastFlowActive(), false);
            verify(!part("backupSavePicker").visible);
            compare(part("backupPassphraseField").text, "");
            compare(notice().text, "Scan lists can't be read, so no backup was made. Save a change to Scan lists, then back up again. That backup holds only what DSD-neo shows now.");
            compare(notice().color, Ui.Theme.alert);
            verifyNoticeUnder("export");
        }

        function test_export_save_error_lands_in_the_card() {
            pick(toSavePicker(), pickedReference);
            verify(testContext.emitBackup("exportFinished", {ok: false, error: "Io", summary: {}, notIncluded: []}));
            tryCompare(part("backupSavingSheet"), "visible", false);
            compare(lastFlowActive(), false);
            compare(notice().text, "Couldn't save the backup there. Try again, or choose another place.");
            compare(notice().color, Ui.Theme.alert);
            verifyNoticeUnder("export");
        }

        // Issue #828: the refusal of an export read as Restore's while every
        // notice sat under Restore. Each notice moves to its own action's row,
        // and a later one of the other action moves it back.
        function test_notice_follows_its_action() {
            verify(testContext.setBackup("unreadableFiles", ["dsd-neo-app.ini"]));
            findChild(settings, "settingsBackupExportRow").activate();
            wait(0);
            compare(flow.noticeAction, "export");
            verifyNoticeUnder("export");
            testContext.setBackupReply("commitRestore", {ok: false, quitting: false, error: "Io"});
            verify(testContext.setBackup("unreadableFiles", []));
            var confirm = toConfirm();
            findChild(confirm, "confirmActionButton").activate();
            tryCompare(confirm, "visible", false);
            compare(notice().text, "Couldn't start the restore. Try again.");
            compare(flow.noticeAction, "restore");
            verifyNoticeUnder("restore");
            // A new export clears the restore's notice as it starts.
            findChild(settings, "settingsBackupExportRow").activate();
            wait(0);
            compare(notice().text, "");
            compare(flow.noticeAction, "");
            verify(findChild(settings, "settingsBackupExportRow").showDivider);
        }

        // ---- restore ----

        function test_restore_picks_any_file_then_unlocks() {
            findChild(settings, "settingsBackupRestoreRow").activate();
            var picker = part("backupOpenPicker");
            tryCompare(picker, "visible", true);
            compare(picker.mode, "open");
            request("open");
            compare(picker.nameFilters.length, 0);
            compare(flow.step, "restorePicker");
            compare(Ui.Navigation.modals.length, 0);
            verify(backup.flowActive);
            verify(uiController.autoStartBlocked);
            // Any name: the model checks the content, never the name. The
            // reference reaches the model as picked (#829 B1).
            var reference = "content://com.Example.Documents/document/primary%3ADownload%2Fholiday%20photos.txt";
            pick(picker, reference, "holiday photos.txt");
            var sheet = part("backupUnlockSheet");
            tryCompare(sheet, "visible", true);
            compare(sheet.accessibleName, "Unlock backup");
            compare(flow.step, "unlock");
            compare(calls("inspectRestore").length, 0);
            compare(part("backupUnlockField").input.echoMode, TextInput.Password);
            part("backupUnlockField").text = pass;
            var button = part("backupUnlockButton");
            button.activate();
            var inspect = calls("inspectRestore");
            compare(inspect.length, 1);
            compare(inspect[0].args[0], reference);
            compare(inspect[0].args[1], pass);
            compare(button.text, "Checking backup…");
            verify(!button.enabled);
            verify(!part("backupUnlockField").enabled);
            verify(backup.flowActive);
        }

        function test_restore_picker_cancel_ends_the_flow() {
            findChild(settings, "settingsBackupRestoreRow").activate();
            tryCompare(part("backupOpenPicker"), "visible", true);
            backOut(part("backupOpenPicker"));
            compare(flow.step, "");
            compare(lastFlowActive(), false);
            var names = testContext.backupCalls().map(function (call) {
                return call.name;
            });
            compare(names, ["setFlowActive", "setFlowActive"]);
        }

        function test_unlock_asks_for_a_passphrase() {
            toUnlock();
            // The sheet opens ready to type into.
            tryCompare(part("backupUnlockField").input, "activeFocus", true);
            verify(part("backupUnlockField").input.Accessible.passwordEdit);
            part("backupUnlockButton").activate();
            compare(part("backupUnlockField").error, "Enter the passphrase.");
            compare(calls("inspectRestore").length, 0);
            part("backupUnlockField").text = "x";
            compare(part("backupUnlockField").error, "");
        }

        function test_inspect_errors_stay_in_the_sheet_data() {
            return [
                {tag: "WrongPassphrase", field: true, text: "Wrong passphrase, or the file is damaged."},
                {tag: "NotBackup", file: true, text: "This isn't a DSD-neo backup."},
                {tag: "NewerVersion", file: true, text: "This backup was made by a newer DSD-neo. Update first."},
                {tag: "TooLarge", file: true, text: "This file is too large to be a DSD-neo backup."},
                {tag: "Damaged", file: true, text: "The backup is damaged."},
                {tag: "NoSpace", text: "Not enough storage to restore. Free some space and try again."},
                {tag: "SessionActive", text: "Stop listening before restoring."},
                {tag: "RestorePending", text: "A restore is already waiting. Cancel it in Settings → Backup, or close and reopen DSD-neo to finish it."},
                {tag: "Busy", text: "Another backup task is still running. Try again in a moment."},
                {tag: "Io", file: true, text: "Couldn't read that file. Choose it again, or copy it to this phone first."},
                // This phone, not the file: the same file can be tried again.
                {tag: "StagingFailed", text: "Couldn't prepare the restore on this phone. Free some storage and try again."}
            ];
        }

        function test_inspect_errors_stay_in_the_sheet(data) {
            unlock();
            wait(0);
            part("backupUnlockSheet").forceActiveFocus();
            verify(part("backupUnlockSheet").activeFocus);
            verify(testContext.emitBackup("inspectFinished", {ok: false, error: data.tag, summary: {}}));
            var sheet = part("backupUnlockSheet");
            verify(sheet.visible);
            compare(flow.step, "unlock");
            verify(!part("backupConfirmRestore").visible);
            var button = part("backupUnlockButton");
            compare(button.text, "Unlock");
            var choose = part("backupChooseFileButton");
            var field = part("backupUnlockField");
            var error = part("backupUnlockError");
            compare(field.error, data.field ? data.text : "");
            compare(error.text, data.field ? "" : data.text);
            compare(error.Accessible.role, Accessible.AlertMessage);
            compare(error.textFormat, Text.PlainText);
            if (data.field)
                compare(field.text, "");
            var toggle = part("backupShowUnlockPassphrase");
            if (data.file) {
                // No passphrase opens this file: Unlock goes, another file is the way on.
                verify(!button.visible && !button.enabled);
                verify(choose.visible && choose.enabled);
                compare(choose.text, "Choose another file");
                compare(buttons(sheet), ["Choose another file", "Cancel"]);
                tryCompare(choose, "activeFocus", true);
                // Nor is the passphrase offered: the field and its toggle step aside, and the keyboard's Enter (or
                // its IME action) submits nothing.
                verify(!field.visible && !toggle.visible);
                verify(!field.enabled && !toggle.enabled);
                field.accepted();
                flow.submitUnlock();
                compare(calls("inspectRestore").length, 1);
                compare(flow.step, "unlock");
                compare(error.text, data.text);
                compare(field.error, "");
                verify(choose.visible && !button.visible);
                // What a screen reader and the keyboard meet: the error, then the way on, then Cancel.
                compare(buttons(sheet), ["Choose another file", "Cancel"]);
                var cancel = part("backupUnlockCancel");
                tryVerify(function () {
                    return error.y < choose.y && choose.y < cancel.y;
                }, 2000, "the error, then Choose another file, then Cancel");
            } else {
                // A retry can work: Unlock stays, back in the field.
                verify(button.visible && button.enabled);
                verify(!choose.visible);
                verify(field.visible && toggle.visible && field.enabled && toggle.enabled);
                tryCompare(field.input, "activeFocus", true);
            }
            verify(backup.flowActive);
            // Nothing was staged, so leaving discards nothing. A passphrase still
            // in the field is asked about first (issue #718).
            part("backupUnlockCancel").activate();
            if (field.visible && field.text.length)
                findChild(shownDiscard(sheet), "discardDialogDiscard").activate();
            else
                verify(!shownDiscard(sheet));
            tryCompare(sheet, "visible", false);
            compare(calls("discardRestore").length, 0);
            compare(lastFlowActive(), false);
        }

        function test_choose_another_file() {
            unlock();
            // Where the passphrase row and Unlock sit before the file turns out to be the problem.
            var fieldY = part("backupUnlockField").y;
            var unlockY = part("backupUnlockButton").y;
            verify(testContext.emitBackup("inspectFinished", {ok: false, error: "NotBackup", summary: {}}));
            var sheet = part("backupUnlockSheet");
            part("backupChooseFileButton").activate();
            tryCompare(sheet, "visible", false);
            var picker = part("backupOpenPicker");
            tryCompare(picker, "visible", true);
            compare(flow.step, "restorePicker");
            // Still one flow: nothing let auto-start go between the two files.
            verify(backup.flowActive);
            compare(lastFlowActive(), true);
            verify(uiController.autoStartBlocked);
            compare(calls("discardRestore").length, 0);
            var other = "content://com.Example.Documents/document/primary%3ADownload%2Fother%20copy.dsdbak";
            pick(picker, other, "other copy.dsdbak");
            tryCompare(sheet, "visible", true);
            // The sheet comes back as it first opened: nothing moves into place after it shows.
            verify(part("backupUnlockField").visible && part("backupShowUnlockPassphrase").visible);
            compare(part("backupUnlockField").y, fieldY);
            compare(part("backupUnlockButton").y, unlockY);
            compare(flow.step, "unlock");
            compare(part("backupUnlockError").text, "");
            verify(part("backupUnlockButton").visible && part("backupUnlockButton").enabled);
            verify(!part("backupChooseFileButton").visible);
            verify(part("backupUnlockField").visible && part("backupShowUnlockPassphrase").visible);
            verify(part("backupUnlockField").enabled && part("backupShowUnlockPassphrase").enabled);
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            var inspect = calls("inspectRestore");
            compare(inspect.length, 2);
            compare(inspect[1].args[0], other);
        }

        function test_choose_another_file_then_cancel() {
            unlock();
            verify(testContext.emitBackup("inspectFinished", {ok: false, error: "Damaged", summary: {}}));
            part("backupChooseFileButton").activate();
            var picker = part("backupOpenPicker");
            tryCompare(picker, "visible", true);
            backOut(picker);
            compare(flow.step, "");
            compare(lastFlowActive(), false);
            verify(!part("backupUnlockSheet").visible);
        }

        // #829 B2: "Choose another file" asks again and takes only the new
        // answer. The failed file's answer, delivered again, is never the pick.
        function test_choose_another_file_never_returns_the_failed_file() {
            findChild(settings, "settingsBackupRestoreRow").activate();
            var picker = part("backupOpenPicker");
            tryCompare(picker, "visible", true);
            var first = request("open").id;
            var failed = "content://com.Example.Documents/document/primary%3ADownload%2Fbroken%20copy.dsdbak";
            testContext.answerDocumentPicked(first, failed, "broken copy.dsdbak", false);
            var sheet = part("backupUnlockSheet");
            tryCompare(sheet, "visible", true);
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            verify(testContext.emitBackup("inspectFinished", {ok: false, error: "Io", summary: {}}));
            part("backupChooseFileButton").activate();
            tryCompare(picker, "visible", true);
            compare(flow.reference, "");
            var second = request("open").id;
            verify(second > first, "a request of its own");
            testContext.answerDocumentPicked(first, failed, "broken copy.dsdbak", false);
            compare(flow.step, "restorePicker");
            verify(!sheet.visible);
            verify(picker.visible);
            var other = "content://com.Example.Documents/document/primary%3ADownload%2Fgood%20copy.dsdbak";
            testContext.answerDocumentPicked(second, other, "good copy.dsdbak", false);
            tryCompare(sheet, "visible", true);
            compare(flow.reference, other);
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            var inspect = calls("inspectRestore");
            compare(inspect.length, 2);
            compare(inspect[0].args[0], failed);
            compare(inspect[1].args[0], other);
        }

        // B2 on the desktop dialog, which keeps its selection between opens:
        // an accept with no new choice ends the restore rather than handing
        // back the file that just failed.
        function test_choose_another_file_on_the_desktop() {
            appLoader.source = "";
            testContext.setDocumentPickerSupported(false);
            loadMain();
            findChild(settings, "settingsBackupRestoreRow").activate();
            var dialog = findChild(part("backupOpenPicker"), "documentPickerDialog");
            verify(dialog !== null);
            tryCompare(dialog, "visible", true);
            var path = testContext.writeFixtureCsv("broken.dsdbak", "DSDNEOBK");
            verify(path.length > 0);
            dialog.selectedFile = testContext.fileUrl(path);
            var failed = dialog.selectedFile.toString();
            // As tst_document_picker: accept() would take the platform dialog's
            // own selection, which a test cannot set.
            dialog.accepted();
            dialog.close();
            var sheet = part("backupUnlockSheet");
            tryCompare(sheet, "visible", true);
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            compare(calls("inspectRestore")[0].args[0], failed);
            verify(testContext.emitBackup("inspectFinished", {ok: false, error: "Damaged", summary: {}}));
            part("backupChooseFileButton").activate();
            tryCompare(dialog, "visible", true);
            dialog.accept();
            compare(calls("inspectRestore").length, 1);
            verify(!sheet.visible);
            compare(flow.step, "");
            compare(lastFlowActive(), false);
            compare(notice().text, "No file came back from the picker. Try again.");
            compare(testContext.documentCalls(), [], "the host is not asked");
        }

        // ---- restore through DSD-neo's file browser (#830) ----

        // A browsed file's reference keeps the escapes its name has none of.
        readonly property string browsedReference: "file:///storage/emulated/0/Download/a%20b%231%25.csv"
        readonly property string browsedName: "a b#1%.csv"
        // Settings' Choose files in DSD-neo on, on a host with the browser;
        // the host's reading is fixed, so Main loads again with it.
        function browseFirst() {
            appLoader.source = "";
            testContext.setFileBrowserSupported(true);
            testContext.setPrefs("chooseFilesInApp", true);
            loadMain();
        }
        function browser() {
            var screen = findChild(app, "fileBrowserScreen");
            verify(screen !== null);
            return screen;
        }
        function browseRequest() {
            var request = Ui.FileBrowser.request;
            verify(request !== null, "the browser is asked");
            compare(request.kind, "backup");
            compare(request.title, "Choose a backup");
            return request;
        }
        function lastFileCall(name) {
            var call = testContext.lastFileCall(name);
            compare(call.name, name);
            return call;
        }
        // Picks @p reference in the browser as a user does: the locations,
        // Device storage, the file's row, and the host's check of it.
        function pickInBrowser(reference, name) {
            var screen = browser();
            testContext.answerFileRoots(lastFileCall("requestFileRoots").id, {status: "ok", generation: 3, roots: [
                {key: "storage", kind: "storage", title: "", path: "/storage/emulated/0", state: "ready", detail: "mounted"}
            ]});
            waitForRendering(screen);
            findChild(screen, "fileBrowserRoot:storage").activate();
            var folder = "/storage/emulated/0";
            testContext.answerFolderListing(lastFileCall("requestFolderListing").id, {status: "ok", snapshot: 1, offset: 0, more: false, hiddenByFilter: 0, entries: [
                {name: name, path: folder + "/" + name, reference: reference, dir: false, size: 10, modifiedMs: 0}
            ]});
            waitForRendering(screen);
            var list = findChild(screen, "fileBrowserList");
            list.forceLayout();
            findChild(list, "fileBrowserEntry:" + folder + "/" + name).activate();
            testContext.answerFileHandoff(lastFileCall("requestFileHandoff").id, {ok: true, reference: reference, name: name, reason: ""});
        }

        function test_restore_browses_with_flow_held() {
            browseFirst();
            findChild(settings, "settingsBackupRestoreRow").activate();
            browseRequest();
            var screen = browser();
            verify(screen.visible);
            compare(Ui.Navigation.topModal, screen, "the browser is the top modal");
            compare(testContext.documentCalls(), [], "Android's picker is not asked");
            compare(flow.step, "restorePicker");
            verify(part("backupOpenPicker").visible, "the pick is still out");
            verify(backup.flowActive, "the restore holds its flow while it browses");
            verify(uiController.autoStartBlocked);
            compare(screen.view, "roots");
            decoderHost.backRequested();
            compare(Ui.FileBrowser.request, null, "Back at the locations ends the pick");
            verify(!screen.visible);
            compare(flow.step, "", "the restore ends as a picker backed out of");
            compare(lastFlowActive(), false);
            verify(!backup.flowActive);
            compare(notice().text, "");
            compare(calls("inspectRestore").length, 0);
        }

        function test_restore_browse_accept_focuses_unlock() {
            browseFirst();
            findChild(settings, "settingsBackupRestoreRow").activate();
            browseRequest();
            pickInBrowser(browsedReference, browsedName);
            compare(Ui.FileBrowser.request, null);
            var sheet = part("backupUnlockSheet");
            verify(sheet.visible, "the pick opens the unlock sheet");
            compare(Ui.Navigation.topModal, sheet);
            compare(flow.step, "unlock");
            compare(flow.reference, browsedReference);
            // The browser hands the focus back after the pick, on the next turn too: the sheet keeps it.
            wait(0);
            wait(0);
            var field = part("backupUnlockField");
            verify(field.input.activeFocus, "the unlock field holds the focus");
            verify(!browser().visible);
            field.text = pass;
            part("backupUnlockButton").activate();
            var inspect = calls("inspectRestore");
            compare(inspect.length, 1);
            compare(inspect[0].args[0], browsedReference, "the reference reaches the model as it came");
        }

        function test_choose_another_file_browses_again() {
            browseFirst();
            findChild(settings, "settingsBackupRestoreRow").activate();
            var first = browseRequest();
            Ui.FileBrowser.finish(first.token, browsedReference, browsedName);
            var sheet = part("backupUnlockSheet");
            tryCompare(sheet, "visible", true);
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            verify(testContext.emitBackup("inspectFinished", {ok: false, error: "NotBackup", summary: {}}));
            part("backupChooseFileButton").activate();
            tryCompare(sheet, "visible", false);
            var second = browseRequest();
            verify(second.token !== first.token, "a request of its own");
            compare(Ui.Navigation.topModal, browser());
            compare(flow.step, "restorePicker");
            verify(backup.flowActive, "still one flow");
            verify(uiController.autoStartBlocked);
            compare(testContext.documentCalls(), [], "Android's picker is not asked");
            // The first pick's answer again is not this request's.
            Ui.FileBrowser.finish(first.token, browsedReference, browsedName);
            verify(!sheet.visible);
            compare(flow.step, "restorePicker");
            var other = "file:///storage/emulated/0/Download/other%20copy.dsdbak";
            Ui.FileBrowser.finish(second.token, other, "other copy.dsdbak");
            tryCompare(sheet, "visible", true);
            compare(flow.reference, other);
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            var inspect = calls("inspectRestore");
            compare(inspect.length, 2);
            compare(inspect[0].args[0], browsedReference);
            compare(inspect[1].args[0], other);
        }

        // #829: no picker could ask for the file, at the first pick or at
        // "Choose another file". The restore ends with the reason on the card,
        // read out once each time, and Restore works again.
        function test_restore_picker_unavailable_data() {
            return [
                {tag: "first pick", another: false, reason: "noPicker", text: "No compatible file picker on this device. Install a file manager app, then try again."},
                {tag: "first pick, no result", another: false, reason: "noResult", text: "No file came back from the picker. Try again."},
                {tag: "Choose another file", another: true, reason: "unreadable", text: "That app gave DSD-neo a file it can't open. Pick the file from another app."}
            ];
        }

        function test_restore_picker_unavailable(data) {
            if (data.another) {
                unlock();
                verify(testContext.emitBackup("inspectFinished", {ok: false, error: "NotBackup", summary: {}}));
                part("backupChooseFileButton").activate();
            } else {
                findChild(settings, "settingsBackupRestoreRow").activate();
            }
            var picker = part("backupOpenPicker");
            tryCompare(picker, "visible", true);
            var said = flow.announcements;
            fail(picker, data.reason);
            compare(flow.step, "");
            compare(lastFlowActive(), false);
            verify(!backup.flowActive);
            verify(!uiController.autoStartBlocked);
            verify(!picker.visible);
            verify(!part("backupUnlockSheet").visible);
            compare(flow.reference, "");
            compare(calls("discardRestore").length, 0);
            compare(notice().text, data.text);
            compare(notice().color, Ui.Theme.alert);
            compare(notice().Accessible.role, Accessible.AlertMessage);
            compare(flow.announcements, said + 1);
            compare(flow.announced, data.text);
            // Restore again: the card clears, and the same problem is read out again.
            var restoreRow = findChild(settings, "settingsBackupRestoreRow");
            verify(restoreRow.enabled);
            restoreRow.activate();
            tryCompare(picker, "visible", true);
            compare(flow.step, "restorePicker");
            verify(backup.flowActive);
            compare(notice().text, "");
            fail(picker, data.reason);
            compare(notice().text, data.text);
            compare(flow.announcements, said + 2);
            compare(lastFlowActive(), false);
        }

        function test_confirm_message_data() {
            var day = Qt.formatDateTime(new Date(1760000000 * 1000), "MMM d, yyyy");
            var head = "Replace this phone's saved systems (3), scan lists (2), imported files (5), decryption profiles (1), search ranges and settings with the backup from " + day + " (DSD-neo 1.4.0)? Call history and replay recordings on this phone are kept. Call recordings are kept up to the backup's Storage limit; oldest recordings are removed first. Signal search detections are kept up to the backup's limits; a limit it does not have goes back to the newest 1,000, or to no age limit.";
            var close = "DSD-neo will close; open it again to finish.";
            return [
                {tag: "every note", summary: fullSummary, has: [head, "2 replay systems will need their recording chosen again.", "1 system carries extra decoder options.", close], lacks: ["Your settings carry"]},
                {tag: "no notes", summary: Object.assign({}, fullSummary, {recordingsToChoose: 0, systemsWithExtraArgs: 0}), has: [head, close], lacks: ["replay system", "extra decoder"]},
                {tag: "singular and plural", summary: Object.assign({}, fullSummary, {recordingsToChoose: 1, systemsWithExtraArgs: 4}), has: ["1 replay system will need its recording chosen again.", "4 systems carry extra decoder options.", close], lacks: []},
                {tag: "settings arguments", summary: Object.assign({}, fullSummary, {appExtraArgs: true}), has: ["Your settings carry extra decoder options.", close], lacks: []},
                {tag: "no date or version", summary: Object.assign({}, fullSummary, {createdAt: 0, app: ""}), has: ["search ranges and settings with the backup? Call history", close], lacks: ["DSD-neo 1.4.0"]},
                {tag: "version as Settings shows it", summary: Object.assign({}, fullSummary, {app: "v2.10.0"}), has: ["(DSD-neo 2.10.0)?", close], lacks: ["DSD-neo v2.10.0"]},
                {tag: "left out", summary: Object.assign({}, fullSummary, {notIncluded: ["Targets.csv: couldn't be read on this phone", "Metro: groups.csv (named by full path)"]}), has: ["Not included:\nTargets.csv: couldn't be read on this phone\nMetro: groups.csv (named by full path)", close], lacks: []},
                {tag: "nothing left out", summary: fullSummary, has: [close], lacks: ["Not included"]}
            ];
        }

        function test_confirm_message(data) {
            var confirm = toConfirm(data.summary);
            compare(part("backupUnlockSheet").visible, false);
            compare(part("backupUnlockField").text, "");
            compare(confirm.title, "Replace your setup?");
            compare(confirm.confirmText, "Replace and close");
            verify(confirm.destructive);
            compare(findChild(confirm, "confirmActionButton").border.color, Ui.Theme.magenta);
            for (var text of data.has)
                verify(confirm.message.indexOf(text) >= 0, "missing: " + text + " in " + confirm.message);
            for (var absent of data.lacks)
                verify(confirm.message.indexOf(absent) < 0, "unexpected: " + absent);
            // The close sentence ends the message.
            compare(confirm.message.lastIndexOf("DSD-neo will close; open it again to finish."), confirm.message.length - "DSD-neo will close; open it again to finish.".length);
            compare(calls("commitRestore").length, 0);
            verify(backup.flowActive);
        }

        // Issue #902 B11: the backup's day is its local date, also for a
        // backup made at 00:00 UTC, which is the day before west of UTC.
        function test_confirm_message_says_the_local_date() {
            if (!testContext.localTimeZoneIs("America/Los_Angeles"))
                skip("this run is not in America/Los_Angeles (CTest starts it with TZ set; Windows reads no IANA name in TZ)");
            var confirm = toConfirm(Object.assign({}, fullSummary, {createdAt: Date.UTC(2026, 0, 1) / 1000}));
            verify(confirm.message.indexOf("with the backup from Dec 31, 2025 (DSD-neo 1.4.0)?") >= 0, confirm.message);
        }

        function test_backup_text_stays_plain() {
            var confirm = toConfirm(Object.assign({}, fullSummary, {app: "<b>9.9</b> %1"}));
            verify(confirm.message.indexOf("(DSD-neo <b>9.9</b> %1)") >= 0, confirm.message);
            var message = findChild(confirm, "confirmMessage");
            compare(message.text, confirm.message);
            compare(message.textFormat, Text.PlainText);
        }

        function test_confirm_commits_and_closes() {
            testContext.setBackupReply("commitRestore", {ok: true, quitting: true, error: ""});
            var confirm = toConfirm();
            findChild(confirm, "confirmActionButton").activate();
            compare(calls("commitRestore").length, 1);
            compare(calls("discardRestore").length, 0);
            tryCompare(confirm, "visible", false);
            var closing = part("backupClosingSheet");
            tryCompare(closing, "visible", true);
            compare(closing.accessibleName, "Closing DSD-neo…");
            // DSD-neo is going away: nothing leaves the sheet, and auto-start stays held.
            for (var method of ["back", "host", "scrim"]) {
                dismissBy(closing, method);
                verify(closing.visible, method);
            }
            compare(buttons(closing), []);
            verify(backup.flowActive);
            verify(uiController.autoStartBlocked);
            // The stage is committed, quitting or not.
            verify(backup.restorePending);
        }

        function test_commit_without_quitting_waits_for_a_reopen() {
            var confirm = toConfirm();
            findChild(confirm, "confirmActionButton").activate();
            tryCompare(confirm, "visible", false);
            verify(!part("backupClosingSheet").visible);
            verify(backup.restorePending);
            compare(lastFlowActive(), false);
            compare(flow.step, "");
            var line = findChild(settings, "settingsBackupPendingNotice");
            tryCompare(line, "visible", true);
            compare(line.text, "Restore is ready. Close DSD-neo and open it again to finish.");
            compare(line.color, Ui.Theme.alert);
            var restoreRow = findChild(settings, "settingsBackupRestoreRow");
            verify(!restoreRow.enabled, "a waiting restore keeps the row shut");
            compare(restoreRow.subtitle, "A restore is waiting to finish");
            var cancel = findChild(settings, "settingsBackupCancelRestore");
            verify(cancel.visible);
            compare(cancel.text, "Cancel restore");
            verify(cancel.height >= Ui.Theme.minimumTouchSize);
            cancel.activate();
            compare(calls("discardRestore").length, 1);
            verify(!backup.restorePending);
            tryCompare(line, "visible", false);
            verify(!cancel.visible);
            compare(notice().text, "Restore cancelled.");
            compare(notice().color, Ui.Theme.textSecondary);
            verifyNoticeUnder("restore");
            verify(restoreRow.enabled);
        }

        function test_cancel_restore_outcomes_data() {
            return [
                {tag: "kept", reply: {ok: false, discarded: false, error: "Io"}, pending: true, text: "Couldn't cancel the restore. It still finishes when DSD-neo opens again.", problem: true},
                {tag: "left files", reply: {ok: false, discarded: true, error: "Io"}, pending: false, text: "Restore cancelled. Its leftover files are removed the next time DSD-neo opens.", problem: false}
            ];
        }

        function test_cancel_restore_outcomes(data) {
            verify(testContext.setBackup("restorePending", true));
            testContext.setBackupReply("discardRestore", data.reply);
            findChild(settings, "settingsBackupCancelRestore").activate();
            compare(calls("discardRestore").length, 1);
            compare(backup.restorePending, data.pending);
            compare(notice().text, data.text);
            compare(notice().color, data.problem ? Ui.Theme.alert : Ui.Theme.textSecondary);
        }

        function test_waiting_restore_from_an_earlier_start() {
            // An earlier start deferred it: the card on Home and the waiting line in Settings both offer the way out.
            verify(testContext.setBackup("startupOutcome", {kind: "deferred", message: "The decoder was busy, so the restore waits for the next start"}));
            verify(testContext.setBackup("restorePending", true));
            var line = findChild(settings, "settingsBackupPendingNotice");
            tryCompare(line, "visible", true);
            compare(line.text, "Restore is ready. Close DSD-neo and open it again to finish.");
            var cancel = findChild(settings, "settingsBackupCancelRestore");
            verify(cancel.visible);
            cancel.activate();
            compare(calls("discardRestore").length, 1);
            verify(!backup.restorePending);
            compare(backup.startupOutcome.kind, "", "discarding retires the deferred card too");
            compare(notice().text, "Restore cancelled.");
        }

        function test_restore_part_way_through_cannot_be_cancelled() {
            // Its apply has started: only the next start can finish it, so nothing offers to cancel it.
            verify(testContext.setBackup("startupOutcome", {kind: "stuck", message: "Restore couldn't finish. Free up storage and reopen DSD-neo"}));
            verify(testContext.setBackup("restorePending", true));
            verify(testContext.setBackup("restoreCancellable", false));
            var line = findChild(settings, "settingsBackupPendingNotice");
            tryCompare(line, "visible", true);
            compare(line.text, "This restore is part-way through and can't be cancelled. Close and reopen DSD-neo to finish it.");
            compare(line.color, Ui.Theme.alert);
            verify(!findChild(settings, "settingsBackupCancelRestore").visible);
            verify(buttons(settings).indexOf("Cancel restore") < 0);
            verify(!findChild(settings, "settingsBackupRestoreRow").enabled);
            // Once it can be cancelled again (a later start rolled it back), the way out returns.
            verify(testContext.setBackup("restoreCancellable", true));
            compare(line.text, "Restore is ready. Close DSD-neo and open it again to finish.");
            verify(findChild(settings, "settingsBackupCancelRestore").visible);
        }

        function test_cancel_refused_once_the_apply_started() {
            // Offered while it could be cancelled, refused because the apply started since.
            verify(testContext.setBackup("restorePending", true));
            testContext.setBackupReply("discardRestore", {ok: false, discarded: false, error: "RestoreInProgress"});
            findChild(settings, "settingsBackupCancelRestore").activate();
            compare(calls("discardRestore").length, 1);
            verify(backup.restorePending);
            compare(notice().text, "This restore is part-way through and can't be cancelled. Close and reopen DSD-neo to finish it.");
            compare(notice().color, Ui.Theme.alert);
            verify(findChild(settings, "settingsBackupPendingNotice").visible);
        }

        function test_cancel_at_confirm_discards_data() {
            return [{tag: "Cancel", method: "button"}, {tag: "Back", method: "back"}, {tag: "host Back", method: "host"}, {tag: "scrim", method: "scrim"}];
        }

        function test_cancel_at_confirm_discards(data) {
            var confirm = toConfirm();
            if (data.method === "button")
                findChild(confirm, "confirmCancelButton").activate();
            else
                dismissBy(confirm, data.method);
            tryCompare(confirm, "visible", false);
            compare(calls("discardRestore").length, 1);
            compare(calls("commitRestore").length, 0);
            compare(lastFlowActive(), false);
            compare(flow.step, "");
            compare(notice().text, "");
        }

        function test_decline_with_files_left_reports_nothing() {
            // An unconfirmed stage never applies: what a partial discard leaves, the next start removes.
            testContext.setBackupReply("discardRestore", {ok: false, discarded: true, error: "Io"});
            var confirm = toConfirm();
            findChild(confirm, "confirmCancelButton").activate();
            tryCompare(confirm, "visible", false);
            compare(calls("discardRestore").length, 1);
            compare(lastFlowActive(), false);
            compare(notice().text, "");
        }

        function test_refused_commit() {
            testContext.setBackupReply("commitRestore", {ok: false, quitting: false, error: "Io"});
            var confirm = toConfirm();
            findChild(confirm, "confirmActionButton").activate();
            tryCompare(confirm, "visible", false);
            compare(calls("commitRestore").length, 1);
            // The unpacked backup is dropped so nothing half-done waits for the next start.
            compare(calls("discardRestore").length, 1);
            verify(!part("backupClosingSheet").visible);
            compare(lastFlowActive(), false);
            compare(notice().text, "Couldn't start the restore. Try again.");
            compare(notice().color, Ui.Theme.alert);
            verifyNoticeUnder("restore");
        }

        function test_commit_refused_for_a_moment_data() {
            return [
                {tag: "SessionActive", text: "DSD-neo is still stopping a session. Try again in a moment."},
                {tag: "Busy", text: "Another backup task is still running. Try again in a moment."}
            ];
        }

        // A session still stopping (or a job about to end) passes: the unpacked
        // backup stays, and confirming again retries without a new pick.
        function test_commit_refused_for_a_moment(data) {
            testContext.setBackupReply("commitRestore", {ok: false, quitting: false, error: data.tag});
            var confirm = toConfirm();
            findChild(confirm, "confirmActionButton").activate();
            compare(calls("commitRestore").length, 1);
            verify(confirm.visible);
            compare(flow.step, "confirm");
            var error = findChild(confirm, "confirmError");
            verify(error.visible);
            compare(error.text, data.text);
            compare(error.color, Ui.Theme.alert);
            compare(error.Accessible.role, Accessible.AlertMessage);
            compare(error.textFormat, Text.PlainText);
            compare(calls("discardRestore").length, 0);
            verify(backup.flowActive);
            compare(notice().text, "");
            compare(buttons(confirm), ["Replace and close", "Cancel"]);
            // Confirming again retries.
            testContext.setBackupReply("commitRestore", {ok: true, quitting: true, error: ""});
            findChild(confirm, "confirmActionButton").activate();
            compare(calls("commitRestore").length, 2);
            tryCompare(confirm, "visible", false);
            tryCompare(part("backupClosingSheet"), "visible", true);
            compare(calls("discardRestore").length, 0);
        }

        function test_commit_refused_for_a_moment_then_cancel() {
            testContext.setBackupReply("commitRestore", {ok: false, quitting: false, error: "SessionActive"});
            var confirm = toConfirm();
            findChild(confirm, "confirmActionButton").activate();
            verify(confirm.visible);
            // Only the user's Cancel drops the unpacked backup.
            findChild(confirm, "confirmCancelButton").activate();
            tryCompare(confirm, "visible", false);
            compare(calls("discardRestore").length, 1);
            compare(lastFlowActive(), false);
            compare(findChild(confirm, "confirmError").text, "");
            // The next confirmation starts without the old error.
            toUnlock();
            part("backupUnlockField").text = pass;
            part("backupUnlockButton").activate();
            verify(testContext.emitBackup("inspectFinished", {ok: true, error: "", summary: fullSummary}));
            tryCompare(confirm, "visible", true);
            compare(findChild(confirm, "confirmError").text, "");
            verify(!findChild(confirm, "confirmError").visible);
        }

        // ---- layering ----

        function test_backup_sheets_cover_the_scan_layers() {
            // The scan-list editor (z 20) and the session's scan warnings (z 21) are Main's highest layers.
            var editor = findChild(app, "scanListScreen");
            verify(flow.z > editor.z);
            app.scanListOpen = true;
            testContext.setLifecyclePhase(2);
            tryCompare(app, "monitorMode", true);
            app.scanWarnings = "Target 2 skipped: no channel map";
            app.sessionDestination = "settings";
            findChild(findChild(app, "sessionSettingsScreen"), "settingsBackupExportRow").activate();
            var sheet = part("backupPassphraseSheet");
            tryCompare(sheet, "visible", true);
            waitForRendering(app.contentItem);
            // A point inside the warning panel, over the scrim: the flow is on top there.
            var point = sheet.mapToItem(app.contentItem, 10, sheet.height - 10);
            compare(app.contentItem.childAt(point.x, point.y), flow);
            mouseClick(app.contentItem, point.x, point.y);
            // Issue #718: the passphrase sheet is a form, so the tap keeps it.
            wait(50);
            verify(sheet.visible, "the tap beside the form keeps it");
            compare(app.scanWarnings, "Target 2 skipped: no channel map", "the tap landed on the scrim, not the warning");
            part("backupExportCancel").activate();
            tryCompare(sheet, "visible", false);
            compare(app.scanWarnings, "Target 2 skipped: no channel map");
            compare(lastFlowActive(), false);
            app.scanWarnings = "";
            app.scanListOpen = false;
            app.sessionDestination = "";
        }

        // ---- the restore flow and USB starts ----

        function test_usb_grant_during_restore_data() {
            return [{tag: "picker", step: "picker"}, {tag: "unlock sheet", step: "unlock"}, {tag: "confirmation", step: "confirm"}];
        }

        function test_usb_grant_during_restore(data) {
            armUsbStart();
            app.pendingRestart = {uid: savedSystems.get(usbRow).uid};
            if (data.step === "picker") {
                findChild(settings, "settingsBackupRestoreRow").activate();
                tryCompare(part("backupOpenPicker"), "visible", true);
            } else if (data.step === "unlock") {
                toUnlock();
            } else {
                toConfirm();
            }
            // Entering the restore dropped the start waiting on USB access and the pending restart.
            compare(app.pendingStart, null);
            compare(app.pendingStartRow, -1);
            compare(app.awaitingUsbAccess, false);
            compare(app.pendingRestart, null);
            verify(uiController.autoStartBlocked);
            // A wait armed meanwhile is refused by the grant rather than resumed.
            app.pendingStart = savedSystems.get(usbRow);
            app.pendingStartRow = usbRow;
            app.awaitingUsbAccess = true;
            testContext.setScanTestUsb(true, true);
            compare(decoderHost.sessionState, 0);
            compare(app.pendingStart, null);
            compare(app.awaitingUsbAccess, false);
            verify(backup.flowActive);
        }

        function test_usb_grant_during_export_picker() {
            armUsbStart();
            toSavePicker();
            testContext.setScanTestUsb(true, true);
            compare(decoderHost.sessionState, 0);
            compare(app.pendingStart, null);
            compare(app.awaitingUsbAccess, false);
            // After the flow, a grant starts as before.
            backOut(part("backupSavePicker"));
            compare(lastFlowActive(), false);
            testContext.setScanTestUsb(true, false);
            app.startSystem(usbRow);
            verify(app.awaitingUsbAccess);
            testContext.setScanTestUsb(true, true);
            compare(decoderHost.sessionState, 1);
        }

        function test_attach_during_picker_starts_nothing() {
            usbRow = savedSystems.count;
            savedSystems.add({name: "Attached USB", sourceType: "usb", freqMhz: "851.5"});
            prefs.autoStartOnAttach = true;
            prefs.lastStartedKind = "saved";
            prefs.lastStartedUid = savedSystems.get(usbRow).uid;
            testContext.setScanTestUsb(true, true);
            tryCompare(uiController, "autoStartBlocked", false);
            findChild(settings, "settingsBackupRestoreRow").activate();
            tryCompare(part("backupOpenPicker"), "visible", true);
            verify(uiController.autoStartBlocked);
            testContext.emitLocalDeviceAttached();
            compare(decoderHost.sessionState, 0);
            backOut(part("backupOpenPicker"));
            tryCompare(uiController, "autoStartBlocked", false);
            // Positive control: with the flow over, an attachment starts.
            testContext.emitLocalDeviceAttached();
            compare(decoderHost.sessionState, 1);
        }

        // ---- the Home result card ----

        function test_result_card_data() {
            var counts = {systems: 3, scanLists: 2, libraryFiles: 5, profiles: 1, ranges: 2, avoids: 4, systemsWithExtraArgs: 0, appExtraArgs: false, createdAt: 1760000000, app: "1.4.0"};
            return [
                {tag: "applied", outcome: Object.assign({kind: "applied", message: "", recordingsToChoose: 2}, counts), title: "Backup restored", lines: ["This phone now has the backup's saved systems (3), scan lists (2), imported files (5), decryption profiles (1), search ranges and settings.", "2 replay systems need their recording chosen again."], problem: false, actions: ["Dismiss"]},
                {tag: "applied, one recording", outcome: Object.assign({kind: "applied", message: "", recordingsToChoose: 1}, counts), title: "Backup restored", lines: ["1 replay system needs its recording chosen again."], problem: false, actions: ["Dismiss"]},
                {tag: "applied, no recordings", outcome: Object.assign({kind: "applied", message: "", recordingsToChoose: 0}, counts), title: "Backup restored", lines: [], lacks: "replay system", problem: false, actions: ["Dismiss"]},
                {tag: "applied, left out", outcome: Object.assign({kind: "applied", message: "", recordingsToChoose: 0, notIncluded: ["Targets.csv: couldn't be read on this phone"]}, counts), title: "Backup restored", lines: ["Not included:\nTargets.csv: couldn't be read on this phone"], problem: false, actions: ["Dismiss"]},
                {tag: "failed", outcome: Object.assign({kind: "failed", message: "A file of the current configuration couldn't be read. Nothing was changed", recordingsToChoose: 0}, counts), title: "Restore not applied. Nothing was changed.", lines: ["A file of the current configuration couldn't be read."], problem: true, actions: ["Dismiss"]},
                {tag: "deferred", outcome: Object.assign({kind: "deferred", message: "The decoder was busy, so the restore waits for the next start", recordingsToChoose: 0}, counts), pending: true, title: "The decoder was busy, so the restore waits for the next start.", lines: ["Reopen DSD-neo to try again."], problem: true, actions: ["Discard restore", "Dismiss"]},
                {tag: "deferred for storage", outcome: Object.assign({kind: "deferred", message: "Not enough free storage to restore. Free up storage and reopen DSD-neo", recordingsToChoose: 0}, counts), pending: true, title: "Not enough free storage to restore. Free up storage and reopen DSD-neo.", lines: [], lacks: "Reopen DSD-neo to try again.", problem: true, actions: ["Discard restore", "Dismiss"]},
                {tag: "deferred part-way through", outcome: Object.assign({kind: "deferred", message: "The decoder was busy, so the restore waits for the next start", recordingsToChoose: 0}, counts), pending: true, partWay: true, title: "The decoder was busy, so the restore waits for the next start.", lines: ["This restore is part-way through and can't be cancelled. Close and reopen DSD-neo to finish it."], lacks: "Reopen DSD-neo to try again.", problem: true, actions: ["Dismiss"]},
                {tag: "stuck", outcome: Object.assign({kind: "stuck", message: "Restore couldn't finish. Free up storage and reopen DSD-neo", recordingsToChoose: 0}, counts), title: "Restore couldn't finish. Free up storage and reopen DSD-neo.", lines: [], problem: true, actions: ["Dismiss"]}
            ];
        }

        function test_result_card(data) {
            app.currentTab = 0;
            var home = findChild(app, "homeScreen");
            tryVerify(function () {
                return home.visible;
            });
            var card = findChild(home, "backupResultCard");
            verify(card !== null);
            verify(!card.visible);
            if (data.pending)
                verify(testContext.setBackup("restorePending", true));
            if (data.partWay)
                verify(testContext.setBackup("restoreCancellable", false));
            verify(testContext.setBackup("startupOutcome", data.outcome));
            tryCompare(card, "visible", true);
            compare(card.Accessible.role, Accessible.AlertMessage);
            tryCompare(card, "announced", card.Accessible.name);
            var title = findChild(card, "backupResultTitle");
            compare(title.text, data.title);
            compare(title.textFormat, Text.PlainText);
            var detail = findChild(card, "backupResultDetail");
            compare(detail.textFormat, Text.PlainText);
            for (var line of data.lines)
                verify(detail.text.indexOf(line) >= 0, "missing: " + line + " in " + detail.text);
            if (data.lacks)
                verify(detail.text.indexOf(data.lacks) < 0);
            verify(card.Accessible.name.indexOf(data.title) === 0);
            compare(card.border.color, data.problem ? Ui.Theme.alertBorder : Ui.Theme.panelBorder);
            compare(buttons(card), data.actions);
            // At the top of Home's body: nothing in it sits above the card; the screen title is fixed above the body
            // with the Listen tabs (issue #646).
            tryVerify(function () {
                return card.parent.children.filter(function (item) {
                    return item !== card && item.visible && item.height > 0 && item.y < card.y;
                }).length === 0;
            }, 2000, "nothing sits above the card in the body");
            verify(findChild(home, "listenHeaderTitle").visible, "the title is fixed above the body");
            var dismiss = findChild(card, "backupResultDismiss");
            verify(dismiss.height >= Ui.Theme.minimumTouchSize);
            dismiss.activate();
            compare(calls("acknowledgeStartupOutcome").length, 1);
            compare(calls("discardDeferredRestore").length, 0);
            tryCompare(card, "visible", false);
        }

        function test_deferred_discard_data() {
            return [
                {tag: "discarded", reply: {ok: true, discarded: true, error: ""}, stays: false},
                {tag: "refused", reply: {ok: false, discarded: false, error: "Io"}, stays: true, text: "Couldn't discard the restore. DSD-neo tries it again the next time it opens."},
                {tag: "part-way through", reply: {ok: false, discarded: false, error: "RestoreInProgress"}, stays: true, text: "This restore is part-way through and can't be cancelled. Close and reopen DSD-neo to finish it."}
            ];
        }

        function test_deferred_discard(data) {
            app.currentTab = 0;
            var card = findChild(findChild(app, "homeScreen"), "backupResultCard");
            verify(testContext.setBackup("startupOutcome", {kind: "deferred", message: "Not enough free storage to restore. Free up storage and reopen DSD-neo"}));
            verify(testContext.setBackup("restorePending", true));
            tryCompare(card, "visible", true);
            testContext.setBackupReply("discardDeferredRestore", data.reply);
            findChild(card, "backupResultDiscard").activate();
            compare(calls("discardDeferredRestore").length, 1);
            compare(calls("acknowledgeStartupOutcome").length, 0);
            if (!data.stays) {
                tryCompare(card, "visible", false);
                return;
            }
            verify(card.visible);
            var error = findChild(card, "backupResultError");
            compare(error.text, data.text);
            compare(error.color, Ui.Theme.alert);
            compare(error.textFormat, Text.PlainText);
        }

        function test_result_card_announces_once() {
            app.currentTab = 0;
            var card = findChild(findChild(app, "homeScreen"), "backupResultCard");
            verify(testContext.setBackup("startupOutcome", {kind: "stuck", message: "Restore couldn't finish. Free up storage and reopen DSD-neo"}));
            tryCompare(card, "visible", true);
            tryCompare(card, "announcements", 1);
            compare(card.announced, "Restore couldn't finish. Free up storage and reopen DSD-neo.");
            app.currentTab = 2;
            tryCompare(card, "visible", false);
            app.currentTab = 0;
            tryCompare(card, "visible", true);
            wait(50);
            compare(card.announcements, 1, "showing the tab again repeats nothing");
        }
    }
}
