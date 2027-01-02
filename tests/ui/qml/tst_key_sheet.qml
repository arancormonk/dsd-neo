// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Window
import QtTest
import "../../../src/ui/qt/qml" as Ui

Item {
    width: 420
    height: 900
    Loader {
        id: loader
        anchors.fill: parent
        source: uiDir + "/KeySheet.qml"
    }
    Loader {
        id: monitorLoader
        anchors.fill: parent
        active: false
        source: uiDir + "/MonitorScreen.qml"
    }
    SignalSpy {
        id: profileSavedSpy
        target: loader.item
        signalName: "systemProfileSaved"
    }
    TestCase {
        name: "KeySheet"
        when: windowShown
        readonly property var sheet: loader.item
        function init() {
            verify(sheet !== null, "KeySheet must load");
            testContext.setHostRunning(true);
            testContext.resetCommands();
            sheet.open();
        }
        function cleanup() {
            monitorLoader.active = false;
            if (sheet) {
                sheet.visible = false;
                if (sheet.systemUid !== undefined) {
                    sheet.systemUid = "";
                    sheet.systemName = "";
                }
                sheet.protocol = "mixed";
                sheet.targetName = "";
            }
            profileSavedSpy.clear();
            testContext.setMetric("scanTargetId", "");
            testContext.setMetric("optionsKnown", false);
            testContext.setMetric("configuredForce", 0);
            testContext.setMetric("directKeys", false);
            testContext.setMetric("automaticKeys", false);
            testContext.setMetric("keyProfileRef", "");
            testContext.setHostRunning(false);
        }
        // TextInput alone may hold the secret. Check Text descendants even when hidden.
        function checkText(item, secret) {
            if (item instanceof Text)
                verify(item.text.indexOf(secret) < 0, "A Text element exposed key material");
            for (var i = 0; i < item.children.length; ++i)
                checkText(item.children[i], secret);
        }
        function test_mask_no_text_and_apply() {
            var editor = findChild(sheet, "sessionEncryptionEditor");
            editor.keyType = "basic";
            editor.keyValue = String(17 * 3);
            editor.forceMode = 2;
            var field = findChild(editor, "encryptionKeyField");
            compare(field.input.echoMode, TextInput.Password);
            checkText(sheet, editor.keyValue);
            findChild(editor, "encryptionKeyEye").clicked();
            compare(field.input.echoMode, TextInput.Normal);
            checkText(sheet, editor.keyValue);
            sheet.apply();
            compare(commands.keyApplyCalls(), 1);
            verify(commands.keyPayloadValid());
            compare(commands.lastForceMode(), 2);
            verify(sheet.visible, "submission stays Pending until the decoder result");
            uiController.finishDecryption(commands.lastDecryptionRequest(), 1);
            verify(!sheet.visible);
            verify(editor.keyValue.length === 0);
            sheet.open();
            compare(field.input.echoMode, TextInput.Password);
        }
        // Issue #995: talkgroup key selection is offered only for a profile it can be saved in: an automatic DMR profile
        // whose mappings are edited here, re-read when the profile is saved.
        function test_talkgroup_key_selection_needs_an_editable_dmr_profile() {
            var direct = decryptionProfiles.saveProfile({label: "Direct DMR", protocol: "dmr", mode: "direct", directType: "basic", directValue: "51"});
            var mixed = decryptionProfiles.saveProfile({label: "Mixed auto", protocol: "mixed", mode: "automatic", keySource: "managed"});
            var dmr = decryptionProfiles.saveProfile({label: "DMR auto", protocol: "dmr", mode: "automatic", keySource: "managed"});
            verify(direct.ok && mixed.ok && dmr.ok);
            sheet.selectedProfileUid = direct.uid;
            verify(!sheet.selectedMapsTalkgroups);
            sheet.selectedProfileUid = mixed.uid;
            verify(!sheet.selectedMapsTalkgroups);
            sheet.selectedProfileUid = dmr.uid;
            verify(sheet.selectedMapsTalkgroups);
            var edited = decryptionProfiles.get(dmr.uid);
            edited.mode = "direct";
            edited.directType = "basic";
            edited.directValue = "51";
            verify(decryptionProfiles.saveProfile(edited).ok);
            verify(!sheet.selectedMapsTalkgroups, "a save of the selected profile is read again");
            sheet.selectedProfileUid = "";
            for (var uid of [direct.uid, mixed.uid, dmr.uid])
                decryptionProfiles.removeProfile(uid);
        }
        function test_monitor_opens_sheet_and_blocks_underlying_controls() {
            sheet.visible = false;
            monitorLoader.active = true;
            tryCompare(monitorLoader, "status", Loader.Ready);
            var monitor = monitorLoader.item;
            var button = findChild(monitor, "openKeySheetButton");
            verify(button !== null);
            verify(button.enabled);
            // The row is in the details: hidden, it opens nothing (issue #902 B9).
            button.activate();
            var modal = findChild(monitor, "keySheet");
            verify(!modal.visible, "a hidden row opens nothing");
            testContext.setPrefs("monitorDetailsExpanded", true);
            try {
                tryVerify(function () { return button.visible; }, 2000, "the details are open");
                button.activate();
                verify(modal.visible);
                verify(!findChild(monitor, "recentCallsList").enabled);
                monitor.visible = false;
                verify(!modal.visible);
            } finally {
                testContext.setPrefs("monitorDetailsExpanded", false);
            }
        }
        function test_monitor_effective_decryption_status_data() {
            return [
                {tag: "unknown", known: false, direct: false, automatic: false, text: "Not yet known"},
                {tag: "empty", known: true, direct: false, automatic: false, text: "No keys"},
                {tag: "direct", known: true, direct: true, automatic: false, text: "Direct override"},
                {tag: "automatic", known: true, direct: false, automatic: true, text: "Automatic keys"},
                {tag: "unresolved-profile", known: true, direct: false, automatic: false, ref: "unknown-profile", text: "Active profile"},
                {tag: "session-profile", known: true, direct: true, automatic: false, profile: "Session keys", text: "Session keys"},
                {tag: "target-profile", known: true, direct: false, automatic: true, profile: "Target keys", text: "Target keys"}
            ];
        }
        function test_monitor_effective_decryption_status(data) {
            sheet.visible = false;
            var uid = "";
            var ref = data.ref || "";
            if (data.profile) {
                var result = decryptionProfiles.saveProfile({label: data.profile, protocol: "dmr", mode: "direct", directType: "basic", directValue: "51"});
                verify(result.ok, JSON.stringify(result));
                uid = result.uid;
                ref = decryptionProfiles.get(uid).runtimeRef;
            }
            testContext.setMetric("optionsKnown", data.known);
            testContext.setMetric("directKeys", data.direct);
            testContext.setMetric("automaticKeys", data.automatic);
            testContext.setMetric("keyProfileRef", ref);
            monitorLoader.active = true;
            tryCompare(monitorLoader, "status", Loader.Ready);
            var row = findChild(monitorLoader.item, "openKeySheetButton");
            var label = findChild(row, "decryptionStatusText");
            verify(label !== null);
            compare(label.text, "Decryption · " + data.text + " ›");
            // The row is in the Monitor's details, named only while they show (issue #902 B9).
            compare(row.Accessible.name, "", "inside collapsed details, the row is nameless");
            monitorLoader.item.detailsExpanded = true;
            compare(row.Accessible.name, "Decryption · " + data.text);
            row.forceActiveFocus();
            keyClick(Qt.Key_Return);
            var modal = findChild(monitorLoader.item, "keySheet");
            verify(modal.visible);
            if (uid.length) compare(modal.materialProfile.uid, uid);
            testContext.setHostRunning(false);
            verify(!modal.visible);
            verify(!row.enabled);
            compare(label.text, "Decryption · Not yet known ›");
            if (uid.length) verify(decryptionProfiles.removeProfile(uid).ok);
        }

        function test_cancel_and_force_only() {
            var editor = findChild(sheet, "sessionEncryptionEditor");
            editor.keyType = "basic";
            editor.keyValue = String(17 * 3);
            sheet.visible = false;
            verify(editor.keyValue.length === 0);
            compare(commands.keyApplyCalls(), 0);
            sheet.open();
            editor.forceMode = 1;
            sheet.apply();
            compare(commands.keyApplyCalls(), 0);
            compare(commands.lastForceMode(), 1);
            verify(sheet.visible);
            uiController.finishDecryption(commands.lastDecryptionRequest(), 1);
            verify(!sheet.visible);
        }
        function tapBeside(item) {
            var x = 4, y = item.height / 2;
            verify(!item.hitsPanel(x, y), "the side margin lies outside the panel");
            mouseClick(item, x, y);
        }
        function shownDiscard(item) {
            if (!item || !item.visible)
                return null;
            if (typeof item.askWith === "function")
                return item;
            for (var child of item.children) {
                var found = shownDiscard(child);
                if (found)
                    return found;
            }
            return null;
        }
        // Beside test_cancel_and_force_only: Close, Back or Escape with an
        // unapplied change asks first; discarding applies nothing and resets the
        // draft. A tap beside the panel is not a way out (issue #718).
        function test_close_with_a_change_asks_data() {
            return [
                {tag: "key by Close", change: "key", method: "close"},
                {tag: "key by Escape", change: "key", method: "escape"},
                {tag: "key by Back", change: "key", method: "back"},
                {tag: "identifier policy by Escape", change: "force", method: "escape"},
                {tag: "profile and key by Back", change: "profile+key", method: "back"}
            ];
        }
        function test_close_with_a_change_asks(data) {
            var editor = findChild(sheet, "sessionEncryptionEditor");
            waitForRendering(sheet);
            var dismiss = function () {
                if (data.method === "close")
                    findChild(sheet, "keySheetClose").activate();
                else if (data.method === "back")
                    verify(Ui.Navigation.back(sheet.Window.window));
                else {
                    sheet.forceActiveFocus();
                    keyClick(Qt.Key_Escape);
                }
            };
            dismiss();
            verify(!sheet.visible, "an untouched sheet closes without asking");
            verify(!shownDiscard(loader.item));
            sheet.open();
            waitForRendering(sheet);
            if (data.change === "key") {
                editor.keyType = "basic";
                editor.keyValue = String(17 * 3);
            } else if (data.change === "force") {
                editor.forceChanged = true;
            } else {
                sheet.selectedProfileUid = "another-profile";
                editor.keyType = "basic";
                editor.keyValue = String(17 * 3);
            }
            dismiss();
            verify(sheet.visible, "an unapplied change survives the dismissal");
            var discard = shownDiscard(sheet);
            verify(discard !== null);
            // A typed draft is unsaved work, whatever profile is chosen.
            compare(findChild(discard, "discardDialogQuestion").text, "Discard unsaved changes?");
            findChild(discard, "discardDialogKeep").activate();
            verify(sheet.visible);
            if (data.change !== "force")
                compare(editor.keyValue, String(17 * 3));
            dismiss();
            findChild(shownDiscard(sheet), "discardDialogDiscard").activate();
            verify(!sheet.visible);
            verify(editor.keyValue.length === 0);
            compare(commands.keyApplyCalls(), 0);
            compare(commands.lastForceMode(), -1);
        }
        // A profile chosen (or saved by "Manage matching key") is saved already:
        // closing gives up only applying it, and the question says so. "No
        // profile" leaves nothing to apply, and a profile in flight asks nothing.
        function test_unapplied_profile_asks_about_applying_data() {
            return [
                {tag: "picked, Close", how: "pick", method: "close", scope: 0},
                {tag: "picked, Back", how: "pick", method: "back", scope: 0},
                {tag: "saved by the matching editor", how: "saved", method: "close", scope: 0},
                {tag: "apply refused", how: "failed", method: "close", scope: 0},
                {tag: "target scope", how: "scope", method: "close", scope: 1}
            ];
        }
        function test_unapplied_profile_asks_about_applying(data) {
            var uid = decryptionProfiles.saveProfile({label: "Fire keys", protocol: "dmr", mode: "direct", directType: "basic", directValue: "51"}).uid;
            verify(uid.length > 0);
            try {
                waitForRendering(sheet);
                if (data.how === "saved") {
                    // The matching editor reports what it saved through saved().
                    var matching = named(sheet, "Decryption profile");
                    verify(matching !== null);
                    matching.saved(uid);
                    compare(sheet.selectedProfileUid, uid);
                } else if (data.how === "failed") {
                    sheet.selectedProfileUid = uid;
                    var apply = visualText(sheet, "Apply profile to session defaults");
                    verify(apply !== null);
                    apply.activate();
                    uiController.finishDecryption(commands.lastDecryptionRequest(), -2);
                    verify(sheet.visible && sheet.notice.length > 0, "a refused apply leaves the sheet up");
                } else if (data.how === "scope") {
                    sheet.selectedProfileUid = uid;
                    sheet.profileScope = 1;
                } else {
                    sheet.selectedProfileUid = uid;
                }
                if (data.method === "close")
                    findChild(sheet, "keySheetClose").activate();
                else
                    verify(Ui.Navigation.back(sheet.Window.window));
                verify(sheet.visible, "an unapplied profile is asked about");
                var discard = shownDiscard(sheet);
                verify(discard !== null);
                compare(findChild(discard, "discardDialogQuestion").text, data.scope === 1 ? "Close without applying the profile to this target?" : "Close without applying the profile to session defaults?");
                compare(findChild(discard, "discardDialogDiscard").text, "Close without applying");
                compare(discard.accessibleName, findChild(discard, "discardDialogQuestion").text);
                findChild(discard, "discardDialogKeep").activate();
                verify(sheet.visible);
                compare(sheet.selectedProfileUid, uid);
                findChild(sheet, "keySheetClose").activate();
                findChild(shownDiscard(sheet), "discardDialogDiscard").activate();
                verify(!sheet.visible);
                compare(commands.keyApplyCalls(), 0);
                // The next question is the plain one again.
                sheet.open();
                editor().keyType = "basic";
                editor().keyValue = String(17 * 3);
                findChild(sheet, "keySheetClose").activate();
                compare(findChild(shownDiscard(sheet), "discardDialogQuestion").text, "Discard unsaved changes?");
                findChild(shownDiscard(sheet), "discardDialogDiscard").activate();
                // "No profile" leaves nothing to apply.
                sheet.open();
                sheet.selectedProfileUid = uid;
                sheet.selectedProfileUid = "";
                findChild(sheet, "keySheetClose").activate();
                verify(!sheet.visible);
            } finally {
                verify(decryptionProfiles.removeProfile(uid).ok);
            }
        }
        // Whether a session can have the profile, and why not, is for the bridge to say: what the sheet shows can be an
        // old one, and that it is a vendor's is the reason only when nothing else comes first.
        function test_a_vendor_profile_is_refused_by_the_bridge() {
            var saved = decryptionProfiles.saveProfile({label: "Radio", protocol: "dmr", mode: "vendor", vendorType: "anytone", vendorValue: "0A0B"});
            verify(saved.ok, saved.error);
            var uid = saved.uid;
            sheet.selectedProfileUid = uid;
            var before = commands.lastDecryptionRequest();
            visualText(sheet, "Apply profile to session defaults").activate();
            compare(commands.lastProfileScope(), 0);
            compare(commands.lastDecryptionRequest(), before);
            compare(sheet.notice, "Vendor keystream profiles require Stop and a new standalone session.");
            var first = "A profile file is missing or cannot be read. Edit the profile and reselect its key source.";
            commands.setProfileRefusal(first);
            visualText(sheet, "Apply profile to session defaults").activate();
            commands.setProfileRefusal("");
            compare(sheet.notice, first);
            sheet.selectedProfileUid = "";
            verify(decryptionProfiles.removeProfile(uid).ok);
        }
        // Issue #718: a form sheet. A tap beside the panel keeps it, with or
        // without a change, and asks nothing.
        function test_outside_tap_keeps_the_sheet() {
            waitForRendering(sheet);
            tapBeside(sheet);
            wait(50);
            verify(sheet.visible, "an untouched sheet stays open");
            editor().keyType = "basic";
            editor().keyValue = String(17 * 3);
            tapBeside(sheet);
            wait(50);
            verify(sheet.visible, "a typed draft stays open");
            verify(!shownDiscard(sheet), "and nothing is asked");
            compare(editor().keyValue, String(17 * 3));
            findChild(sheet, "keySheetClose").activate();
            findChild(shownDiscard(sheet), "discardDialogDiscard").activate();
            verify(!sheet.visible);
        }
        function named(item, name) {
            if (!item)
                return null;
            if (item.accessibleName === name)
                return item;
            for (var child of item.children) {
                var found = named(child, name);
                if (found)
                    return found;
            }
            return null;
        }
        function visualText(item, text) {
            if (!item)
                return null;
            if (item.text === text && typeof item.activate === "function")
                return item;
            for (var child of item.children) {
                var found = visualText(child, text);
                if (found)
                    return found;
            }
            return null;
        }
        function editor() {
            return findChild(sheet, "sessionEncryptionEditor");
        }
        function hexDigits(count) {
            var digits = "";
            for (var i = 0; i < count; ++i)
                digits += "0123456789ABCDEF"[(i * 5 + 1) % 16];
            return digits;
        }
        function addSystem(name, profileUid) {
            verify(savedSystems.add({name: name, sourceType: "usb", freqMhz: "851.5", decodeFlag: "-f1", decryptionProfileUid: profileUid || ""}));
            return savedSystems.get(savedSystems.count - 1).uid;
        }
        function removeSystem(uid) {
            var row = savedSystems.rowForUid(uid);
            if (row >= 0)
                savedSystems.remove(row);
        }
        function directProfile(label) {
            var result = decryptionProfiles.saveProfile({label: label, protocol: "p25", mode: "direct", directType: "hex", directValue: hexDigits(64)});
            verify(result.ok, JSON.stringify(result));
            return result.uid;
        }
        // The override's own note says it lasts for this session only.
        function test_direct_override_note_says_session_only() {
            var note = findChild(sheet, "directOverrideNote");
            verify(note !== null);
            verify(note.text.indexOf("for this session only") >= 0, note.text);
            verify(note.text.indexOf("cleared when you stop") >= 0, note.text);
            verify(note.text.indexOf("Direct changes affect session defaults") < 0, "rewritten, not repeated");
        }
        // "Use for <system> on future starts" writes the profile to the saved
        // system found by UID at the tap, even after rows moved under it.
        function test_use_for_system_updates_by_uid() {
            var profileUid = directProfile("Ops AES");
            var before = addSystem("Before");
            var system = addSystem("County P25");
            try {
                sheet.visible = false;
                sheet.protocol = "p25";
                sheet.systemUid = system;
                sheet.systemName = "County P25";
                sheet.open();
                var use = findChild(sheet, "useProfileForSystem");
                verify(!use.visible, "nothing to use until a profile is chosen");
                sheet.selectedProfileUid = profileUid;
                verify(use.visible);
                verify(use.enabled);
                compare(use.text, "Use for County P25 on future starts");
                // The row the session started from is not the row now.
                removeSystem(before);
                use.activate();
                compare(savedSystems.getByUid(system).decryptionProfileUid, profileUid);
                compare(profileSavedSpy.count, 1);
                compare(profileSavedSpy.signalArguments[0][0], system);
                verify(!use.enabled, "the system already uses it");
                compare(use.text, "Used for County P25 on future starts");
                verify(sheet.notice.indexOf("“County P25” will start with “Ops AES”.") === 0, sheet.notice);
                compare(commands.keyApplyCalls(), 0, "the running session is not changed");
                compare(decryptionProfiles.get(profileUid).useCount, 1);
            } finally {
                removeSystem(before);
                removeSystem(system);
                verify(decryptionProfiles.removeProfile(profileUid).ok);
            }
        }
        // A system that already names another profile is asked about first.
        function test_use_for_system_asks_before_replacing() {
            var old = directProfile("Old keys");
            var chosen = directProfile("New keys");
            var system = addSystem("Metro", old);
            try {
                sheet.visible = false;
                sheet.protocol = "p25";
                sheet.systemUid = system;
                sheet.open();
                sheet.selectedProfileUid = chosen;
                var use = findChild(sheet, "useProfileForSystem");
                use.activate();
                var ask = findChild(sheet, "replaceSystemProfile");
                verify(ask.visible);
                compare(ask.title, "Replace the profile for “Metro”?");
                verify(ask.message.indexOf("“New keys” instead of “Old keys”") >= 0, ask.message);
                compare(savedSystems.getByUid(system).decryptionProfileUid, old, "nothing changes before the answer");
                findChild(ask, "confirmCancelButton").activate();
                verify(!ask.visible);
                compare(savedSystems.getByUid(system).decryptionProfileUid, old);
                compare(profileSavedSpy.count, 0);
                use.activate();
                findChild(ask, "confirmActionButton").activate();
                compare(savedSystems.getByUid(system).decryptionProfileUid, chosen);
                compare(profileSavedSpy.count, 1);
                // The question goes with the sheet.
                sheet.selectedProfileUid = old;
                use.activate();
                verify(ask.visible);
                sheet.visible = false;
                sheet.open();
                verify(!ask.visible, "an open question does not come back");
            } finally {
                removeSystem(system);
                verify(decryptionProfiles.removeProfile(old).ok);
                verify(decryptionProfiles.removeProfile(chosen).ok);
            }
        }
        // A system removed since the session started is not recreated or guessed.
        function test_use_for_removed_system_refuses() {
            var profileUid = directProfile("Orphan keys");
            var system = addSystem("Gone");
            var count = savedSystems.count;
            try {
                sheet.visible = false;
                sheet.systemUid = system;
                sheet.systemName = "Gone";
                sheet.open();
                sheet.selectedProfileUid = profileUid;
                removeSystem(system);
                var use = findChild(sheet, "useProfileForSystem");
                use.activate();
                compare(sheet.notice, "“Gone” is no longer a saved system. Nothing was changed.");
                compare(savedSystems.count, count - 1);
                compare(profileSavedSpy.count, 0);
                compare(decryptionProfiles.get(profileUid).useCount, 0);
            } finally {
                removeSystem(system);
                verify(decryptionProfiles.removeProfile(profileUid).ok);
            }
        }
        // Issue #802 B12: the notice and the Use for button quote a typed or
        // imported system name, drawn and measured as written, never as markup.
        function verifyDrawnAsWritten(text, tag) {
            verify(text !== null, tag + " is missing");
            var mirror = Qt.createQmlObject("import QtQuick; Text { visible: false; textFormat: Text.PlainText }", sheet);
            mirror.font = text.font;
            mirror.text = text.text;
            var plainWidth = mirror.implicitWidth;
            mirror.destroy();
            verify(Math.abs(text.implicitWidth - plainWidth) <= 0.5, tag + " draws as written: " + text.implicitWidth + " vs " + plainWidth);
            compare(text.textFormat, Text.PlainText, tag + " is plain text");
        }
        function textShowing(item, value) {
            if (item.textFormat !== undefined && item.text === value)
                return item;
            for (var i = 0; i < item.children.length; ++i) {
                var found = textShowing(item.children[i], value);
                if (found)
                    return found;
            }
            return null;
        }
        function test_system_name_draws_as_written() {
            var profileUid = directProfile("Orphan keys");
            var system = addSystem("<b>Gone</b>");
            try {
                sheet.visible = false;
                sheet.systemUid = system;
                sheet.systemName = "<b>Gone</b>";
                sheet.open();
                sheet.selectedProfileUid = profileUid;
                var use = findChild(sheet, "useProfileForSystem");
                compare(use.text, "Use for <b>Gone</b> on future starts");
                verifyDrawnAsWritten(textShowing(use, use.text), "the Use for button");
                removeSystem(system);
                use.activate();
                var notice = findChild(sheet, "keySheetNotice");
                compare(notice.text, "“<b>Gone</b>” is no longer a saved system. Nothing was changed.");
                verifyDrawnAsWritten(notice, "the notice");
            } finally {
                removeSystem(system);
                verify(decryptionProfiles.removeProfile(profileUid).ok);
            }
        }
        // A profile whose key file is gone is not sent: the notice is the
        // profile's own reason, nothing waits for the decoder, and Apply stays
        // usable once the profile is mended. A request the queue refused
        // keeps its own advice.
        function test_unusable_profile_apply_says_why() {
            var keys = testContext.writeFixtureCsv("key-sheet-profile-keys.csv", "1,0123456789\n");
            verify(keys.length > 0);
            var saved = decryptionProfiles.saveProfile({label: "Keys gone", protocol: "p25", mode: "automatic", keySource: "csv", legacyCsvPath: keys, legacyCsvHex: true});
            verify(saved.ok, JSON.stringify(saved));
            var flow = findChild(sheet, "decryptionApplyFlow");
            var notice = findChild(sheet, "keySheetNotice");
            try {
                sheet.selectedProfileUid = saved.uid;
                var apply = visualText(sheet, "Apply profile to session defaults");
                verify(apply !== null);
                var before = commands.lastDecryptionRequest();
                verify(testContext.blockPath(keys, true));
                try {
                    apply.activate();
                } finally {
                    verify(testContext.blockPath(keys, false));
                }
                compare(notice.text, "A profile file is missing or cannot be read. Edit the profile and reselect its key source.");
                compare(flow.pending, false);
                compare(commands.lastDecryptionRequest(), before, "nothing was sent to the decoder");
                verify(apply.enabled, "Apply is not held for a request that was never made");
                verify(sheet.visible);
                commands.setKeyAccepted(false);
                apply.activate();
                compare(notice.text, "The request was not queued. Wait for any pending change, then try again.");
                compare(flow.pending, false);
            } finally {
                sheet.visible = false;
                verify(decryptionProfiles.removeProfile(saved.uid).ok);
            }
        }
        // #831: an apply still waiting for the decoder is reported, through
        // the Monitor screen too, after its sheet closed.
        function test_apply_reported_while_pending() {
            sheet.visible = false;
            monitorLoader.active = true;
            tryCompare(monitorLoader, "status", Loader.Ready);
            var monitor = monitorLoader.item;
            var monitorSheet = findChild(monitor, "keySheet");
            var apply = findChild(monitorSheet, "decryptionApplyFlow");
            verify(apply !== null);
            verify(!monitorSheet.visible);
            verify(!monitorSheet.applyActive && !monitor.keyApplyActive);
            apply.requestId = "pending-test";
            verify(monitorSheet.applyActive);
            verify(monitor.keyApplyActive);
            apply.requestId = "";
            verify(!monitor.keyApplyActive);
        }
        // A scan list, Explore or a wizard test passes no system UID.
        function test_use_for_system_hidden_without_a_system() {
            var profileUid = directProfile("Any keys");
            try {
                sheet.selectedProfileUid = profileUid;
                verify(!findChild(sheet, "useProfileForSystem").visible);
                sheet.visible = false;
                monitorLoader.active = true;
                tryCompare(monitorLoader, "status", Loader.Ready);
                var monitor = monitorLoader.item;
                var monitorSheet = findChild(monitor, "keySheet");
                compare(monitorSheet.systemUid, "");
                monitor.sessionSystemUid = "standalone-uid";
                compare(monitorSheet.systemUid, "standalone-uid", "Monitor hands the sheet the running system");
            } finally {
                verify(decryptionProfiles.removeProfile(profileUid).ok);
            }
        }
        // The session override saved as a profile: the editor opens in Direct
        // mode with the typed key, and the saved profile is then the selected one.
        function test_save_override_as_profile() {
            sheet.visible = false;
            sheet.protocol = "p25";
            sheet.open();
            var key = hexDigits(64);
            var draft = editor();
            draft.keyType = "hex";
            var save = findChild(sheet, "saveDirectAsProfile");
            verify(save.visible);
            draft.keyValue = key.substring(1);
            verify(!save.inputValid, "an invalid key cannot be saved");
            draft.keyValue = key;
            verify(save.inputValid);
            save.activate();
            var profileEditor = findChild(sheet, "keySheetProfileEditor");
            verify(profileEditor.visible);
            compare(profileEditor.draft.protocol, "p25");
            compare(profileEditor.draft.mode, "direct");
            compare(profileEditor.draft.directType, "hex");
            compare(findChild(profileEditor, "profileDirectMaterial").text, key);
            checkText(sheet, key);
            findChild(profileEditor, "profileName").text = "Saved override";
            findChild(profileEditor, "profileSave").activate();
            verify(!profileEditor.visible);
            var uid = sheet.selectedProfileUid;
            verify(uid.length > 0, "the saved profile is selected");
            try {
                var saved = decryptionProfiles.get(uid);
                compare(saved.label, "Saved override");
                compare(saved.mode, "direct");
                compare(saved.directType, "hex");
                verify(saved.keyConfigured);
                compare(draft.keyValue, "", "the draft moved into the profile");
                compare(commands.keyApplyCalls(), 0, "saving applies nothing");
            } finally {
                verify(decryptionProfiles.removeProfile(uid).ok);
            }
        }
        // The live check is the start path's own: grouped hex reads as the
        // decoder takes it, with the protocol's AES widths.
        function test_live_key_check_matches_the_saved_check() {
            var draft = editor();
            sheet.protocol = "nxdn";
            draft.keyType = "hex";
            draft.keyValue = hexDigits(64).replace(/(.{4})(?!$)/g, "$1-");
            verify(draft.valid, "a grouped NXDN AES-256 key: " + draft.errorText);
            draft.keyValue = hexDigits(32);
            compare(draft.errorText, "NXDN AES needs 64 hex digits.");
            sheet.protocol = "p25";
            draft.keyValue = "12 34-56:78 90";
            compare(draft.errorText, "P25 AES needs 32 or 64 hex digits.");
            draft.keyValue = "";
            draft.keyType = "";
        }
        // Save the session draft as a profile through the real editor and
        // return what was stored.
        function saveDraftAsProfile(protocol, type, value, configure) {
            sheet.visible = false;
            sheet.protocol = protocol;
            sheet.open();
            var draft = editor();
            draft.keyType = type;
            draft.keyValue = value;
            if (configure)
                configure(draft);
            var save = findChild(sheet, "saveDirectAsProfile");
            verify(save.inputValid, "the draft is valid: " + draft.errorText);
            save.activate();
            var profileEditor = findChild(sheet, "keySheetProfileEditor");
            verify(profileEditor.visible);
            findChild(profileEditor, "profileName").text = "Saved " + type;
            findChild(profileEditor, "profileSave").activate();
            verify(!profileEditor.visible, "saved: " + findChild(profileEditor, "profileError").text);
            var saved = decryptionProfiles.get(sheet.selectedProfileUid);
            verify(decryptionProfiles.removeProfile(sheet.selectedProfileUid).ok);
            return saved;
        }
        // The draft's identifier policy is part of what works now: the
        // profile keeps it, as Apply would submit it.
        function test_save_as_profile_keeps_the_identifier_policy_data() {
            return [
                {tag: "RC4 fallback", mode: 2, changed: true, configured: 0, force: 33},
                {tag: "force privacy", mode: 1, changed: true, configured: 0, force: 1},
                {tag: "changed back to normal", mode: 0, changed: true, configured: 1, force: 0},
                {tag: "unchanged privacy", changed: false, configured: 1, force: 1},
                {tag: "unchanged fallback", changed: false, configured: 0x24, force: 0x24}
            ];
        }
        function test_save_as_profile_keeps_the_identifier_policy(data) {
            testContext.setMetric("configuredForce", data.configured);
            var saved = saveDraftAsProfile("dmr", "rc4", "0123456789", function (draft) {
                if (data.changed) {
                    draft.forceChanged = true;
                    draft.forceMode = data.mode;
                }
            });
            compare(saved.protocol, "dmr");
            compare(saved.directType, "rc4");
            compare(saved.force, data.force);
            // The policy moved into the profile with the key: nothing is left to apply or discard.
            verify(!editor().forceChanged, "the policy edit is consumed");
            verify(!sheet.draftEdited(), "Cancel has nothing to discard");
            verify(sheet.visible, "the sheet stays open after the save");
            findChild(sheet, "applySessionKeyButton").activate();
            compare(commands.keyApplyCalls(), 0, "Apply changed defaults submits nothing");
        }
        // A protocol that offers no identifier policy saves the plain default.
        function test_save_as_profile_drops_a_policy_the_protocol_lacks() {
            testContext.setMetric("configuredForce", 1);
            var saved = saveDraftAsProfile("p25", "hex", hexDigits(64));
            compare(saved.protocol, "p25");
            compare(saved.force, 0);
        }
        // An M17 key typed in a mixed session saves as an M17 profile, the
        // protocol that takes it.
        function test_mixed_session_m17_key_saves_as_m17() {
            var saved = saveDraftAsProfile("mixed", "m17Scrambler", "ABCDEF");
            compare(saved.protocol, "m17");
            compare(saved.mode, "direct");
            compare(saved.directType, "m17Scrambler");
            verify(saved.keyConfigured);
            saved = saveDraftAsProfile("mixed", "scrambler", "1234");
            compare(saved.protocol, "mixed", "a type mixed takes keeps mixed");
        }
        // Issue #782: the scope choice is a stable pair; the target's name is a
        // line of its own, so a scan rotating its targets never rebuilds the
        // choice (which would reset it to session defaults under the user).
        function openOnTarget(name) {
            sheet.visible = false;
            testContext.setMetric("scanTargetId", "target-2");
            sheet.targetName = name;
            sheet.open();
            var scope = findChild(sheet, "keySheetScope");
            verify(scope !== null, "the scope choice is missing");
            var line = findChild(sheet, "keySheetTargetName");
            verify(line !== null, "the target name line is missing");
            return {scope: scope, line: line};
        }
        function test_scope_opens_on_the_target() {
            var parts = openOnTarget("North site");
            verify(parts.scope.visible);
            compare(parts.scope.currentIndex, 1);
            compare(parts.scope.displayText, "Active scan target");
            compare(parts.scope.model, ["Session defaults", "Active scan target"]);
            verify(parts.line.visible, "the name shows under the target scope");
            compare(parts.line.text, "Applies to North site");
            // Session defaults name no target.
            parts.scope.currentIndex = 0;
            parts.scope.activated(0);
            compare(sheet.profileScope, 0);
            verify(!parts.line.visible, "no target name under session defaults");
            parts.scope.currentIndex = 1;
            parts.scope.activated(1);
            verify(parts.line.visible);
            // The scan stopping under the open sheet takes the choice, and the
            // name with it, even while the target scope is still selected.
            testContext.setMetric("scanTargetId", "");
            verify(!parts.scope.visible);
            compare(sheet.profileScope, 1);
            verify(!parts.line.visible, "no target name under a hidden scope choice");
            // A target-scope Apply is refused now too, so the note stays, and
            // it offers no target to apply to.
            var left = findChild(sheet, "keySheetTargetLeft");
            verify(left.visible, "the stopped scan is noted");
            compare(left.text, "The scan has left North site. Reopen the editor before applying.");
            // Without a target there is no choice and no name.
            sheet.visible = false;
            testContext.setMetric("scanTargetId", "");
            sheet.open();
            verify(!parts.scope.visible);
            verify(!parts.line.visible);
        }
        function test_scope_holds_while_the_target_name_changes() {
            var uid = decryptionProfiles.saveProfile({label: "Scan keys", protocol: "dmr", mode: "direct", directType: "basic", directValue: "51"}).uid;
            verify(uid.length > 0);
            try {
                var parts = openOnTarget("North site");
                sheet.selectedProfileUid = uid;
                for (var name of ["East site", "South site", "West site"]) {
                    sheet.targetName = name;
                    compare(parts.scope.currentIndex, 1, "the scope stays on the target as its name becomes " + name);
                    compare(parts.scope.displayText, "Active scan target");
                    compare(parts.line.text, "Applies to North site", "the line keeps the target the sheet opened on as the name becomes " + name);
                }
                compare(sheet.profileScope, 1);
                var apply = visualText(sheet, "Apply profile to this target");
                verify(apply !== null, "the apply button names the target scope");
                apply.activate();
                compare(commands.lastProfileScope(), 1, "apply sends the target scope");
                uiController.finishDecryption(commands.lastDecryptionRequest(), -2);
            } finally {
                sheet.visible = false;
                verify(decryptionProfiles.removeProfile(uid).ok);
            }
        }
        function test_scope_reopens_on_the_target_with_its_new_name() {
            var parts = openOnTarget("North site");
            sheet.visible = false;
            sheet.targetName = "East site";
            sheet.open();
            verify(sheet.visible);
            compare(parts.scope.currentIndex, 1);
            verify(parts.line.visible);
            compare(parts.line.text, "Applies to East site");
        }
        // The line names the target a target-scope Apply addresses: the one the
        // sheet opened on, whose context it sends, not the one the scan moved to.
        function test_target_scope_applies_to_the_target_it_opened_on() {
            var uid = decryptionProfiles.saveProfile({label: "Scan keys", protocol: "dmr", mode: "direct", directType: "basic", directValue: "51"}).uid;
            verify(uid.length > 0);
            try {
                var parts = openOnTarget("North site");
                sheet.selectedProfileUid = uid;
                var left = findChild(sheet, "keySheetTargetLeft");
                testContext.setMetric("scanTargetId", "target-3");
                sheet.targetName = "East site";
                verify(parts.line.text.indexOf("North site") >= 0 && parts.line.text.indexOf("East site") < 0, "the line names the target Apply addresses: " + parts.line.text);
                compare(parts.line.text, "Applies to North site");
                verify(left !== null, "the note that the scan has left is missing");
                verify(left.visible, "the sheet says the scan has left the target");
                compare(left.text, "The scan has left North site. Reopen the editor before applying.");
                // Latched: the scan coming back does not take the note away.
                testContext.setMetric("scanTargetId", "target-2");
                verify(left.visible, "the note stays as the scan rotates");
                var apply = visualText(sheet, "Apply profile to this target");
                verify(apply !== null);
                // Issue #902 B9: the note is the button's description only while the button is in the tree.
                compare(apply.Accessible.description, left.text, "Apply says why to reopen");
                var modals = Ui.Navigation.modals;
                var cover = Qt.createQmlObject("import QtQuick; Item {}", sheet.parent);
                Ui.Navigation.modals = modals.concat([cover]);
                try {
                    compare(apply.Accessible.description, "", "covered, Apply describes nothing");
                } finally {
                    Ui.Navigation.modals = modals;
                    cover.destroy();
                }
                compare(apply.Accessible.description, left.text);
                apply.activate();
                compare(commands.lastProfileScope(), 1);
                compare(commands.lastProfileTarget(), "target-2", "apply sends the target the line names");
                uiController.finishDecryption(commands.lastDecryptionRequest(), -2);
                // Reopened, the sheet starts over on the scan's current target.
                sheet.visible = false;
                testContext.setMetric("scanTargetId", "target-3");
                sheet.open();
                compare(parts.line.text, "Applies to East site");
                verify(!left.visible, "a reopened sheet has nothing to warn about");
            } finally {
                sheet.visible = false;
                verify(decryptionProfiles.removeProfile(uid).ok);
            }
        }
        // Opened before the scan had a target, the sheet captured none: a
        // target appearing later is not the one Apply addresses, and the
        // placeholder name its label source gives meanwhile is never shown.
        function test_target_appearing_after_opening_is_not_named() {
            var uid = decryptionProfiles.saveProfile({label: "Scan keys", protocol: "dmr", mode: "direct", directType: "basic", directValue: "51"}).uid;
            verify(uid.length > 0);
            try {
                sheet.visible = false;
                testContext.setMetric("scanTargetId", "");
                sheet.targetName = "Target 0";
                sheet.open();
                verify(sheet.visible);
                compare(sheet.profileScope, 0);
                sheet.selectedProfileUid = uid;
                var scope = findChild(sheet, "keySheetScope");
                var line = findChild(sheet, "keySheetTargetName");
                var left = findChild(sheet, "keySheetTargetLeft");
                verify(!scope.visible && !line.visible && !left.visible);
                // The scan publishes its first target under the open sheet.
                testContext.setMetric("scanTargetId", "target-2");
                sheet.targetName = "North site";
                verify(scope.visible);
                verify(!left.visible, "nothing to note under session defaults");
                scope.currentIndex = 1;
                scope.activated(1);
                compare(sheet.profileScope, 1);
                verify(!line.visible, "no name was captured, so none is shown");
                verify(line.text.indexOf("Target 0") < 0, line.text);
                verify(left.visible, "the target changed since the sheet opened");
                compare(left.text, "The scan target changed. Reopen the editor before applying.");
                // Apply sends the context it opened with, which has no target, and the
                // decoder's refusal says the same as the note.
                var apply = visualText(sheet, "Apply profile to this target");
                verify(apply !== null);
                apply.activate();
                compare(commands.lastProfileScope(), 1);
                compare(commands.lastProfileTarget(), "");
                uiController.finishDecryption(commands.lastDecryptionRequest(), -2);
                compare(sheet.notice, "The session or target changed. Reopen the editor before applying.");
                // Reopened on the target, the sheet names it and notes nothing.
                sheet.visible = false;
                sheet.open();
                compare(line.text, "Applies to North site");
                verify(line.visible && !left.visible);
            } finally {
                sheet.visible = false;
                verify(decryptionProfiles.removeProfile(uid).ok);
            }
        }
        function test_scope_keeps_focus_while_the_target_name_changes() {
            var parts = openOnTarget("North site");
            waitForRendering(sheet);
            parts.scope.forceActiveFocus(Qt.TabFocusReason);
            verify(parts.scope.activeFocus);
            sheet.targetName = "East site";
            verify(parts.scope.activeFocus, "a name change keeps focus on the scope choice");
            compare(parts.scope.currentIndex, 1);
        }
        function test_unchanged_apply_preserves_force_and_keyloader() {
            sheet.apply();
            compare(commands.keyApplyCalls(), 0);
            compare(commands.lastForceMode(), -1);
            verify(!sheet.visible);
        }
        function test_stale_result_remains_visible() {
            var editor = findChild(sheet, "sessionEncryptionEditor");
            editor.forceMode = 1;
            sheet.apply();
            uiController.finishDecryption(commands.lastDecryptionRequest(), -2);
            verify(sheet.visible && sheet.notice.length > 0);
        }
        function test_invalid_stopped_and_rejected() {
            var editor = findChild(sheet, "sessionEncryptionEditor");
            editor.keyType = "hex";
            editor.keyValue = "invalid";
            sheet.apply();
            compare(commands.keyApplyCalls(), 0);
            editor.keyType = "basic";
            editor.keyValue = String(17 * 3);
            commands.setKeyAccepted(false);
            sheet.apply();
            verify(sheet.visible);
            verify(sheet.notice.length > 0);
            checkText(sheet, editor.keyValue);
            compare(commands.lastForceMode(), -1);
            testContext.setHostRunning(false);
            verify(!sheet.visible);
            verify(editor.keyValue.length === 0);
            sheet.apply();
            compare(commands.keyApplyCalls(), 1);
        }
    }
}
