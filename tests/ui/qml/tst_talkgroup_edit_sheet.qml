// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest

Item {
    width: 420
    height: 900
    QtObject {
        id: recorder
        property int edits: 0
        property int removes: 0
        property var last: []
        // Issue #903: the remembered list's forgets (TalkgroupListModel::forgetTalkgroupOf()).
        property var forgets: []
        // Whether the list refuses the forget (History could not save its log): forgetTalkgroupOf() returns false.
        property bool refuseForget: false
        function forgetTalkgroupOf(owner, id) {
            forgets = forgets.concat([[owner, id]]);
            return !refuseForget;
        }
        function setTalkgroupPolicy(a, b, c, g, changes, index, pattern) {
            edits++;
            last = [a, b, c, g, changes, index, pattern];
            return true;
        }
        function addTalkgroup(a, b, c, g, n, l, p, e, r) {
            return setTalkgroupPolicy(a, b, c, g, {
                name: n,
                listening: l,
                priority: p,
                preempt: e,
                record: r
            });
        }
        function removeTalkgroup(a, b, c, g, index, pattern) {
            removes++;
            last = [a, b, c, g, index, pattern];
            return true;
        }
    }
    Loader {
        id: loader
        anchors.fill: parent
        source: uiDir + "/TalkgroupEditSheet.qml"
    }
    SignalSpy {
        id: saveSpy
        target: loader.item
        signalName: "saveListRequested"
    }
    TestCase {
        name: "TalkgroupEditSheet"
        when: windowShown
        function init() {
            testContext.resetCommands();
            verify(loader.item !== null, "edit sheet must load");
            loader.item.bridge = recorder;
            loader.item.heardList = recorder;
            recorder.forgets = [];
            recorder.refuseForget = false;
            loader.item.openRow(42, 49, "Dispatch", true, true, 25, false, "18446744073709551614", 9);
            recorder.edits = 0;
            recorder.removes = 0;
            waitForRendering(loader.item);
        }
        function cleanup() {
            loader.item.visible = false;
            testContext.resetCommands();
        }
        // Issue #995: the last observation reads one complete sentence per case: no "algorithm: 0", a key ID alone
        // reads alone, and a call whose encryption is not known yet says nothing.
        function test_observed_crypto_line_data() {
            return [{tag: "unknown", crypto: 0, algorithm: "", keyId: "", text: ""},
                {tag: "clear", crypto: 1, algorithm: "", keyId: "", text: "Last observed: unencrypted"},
                {tag: "both", crypto: 3, algorithm: "84", keyId: "7", text: "Last observed algorithm: 84 · key ID 7"},
                {tag: "algorithm alone", crypto: 3, algorithm: "21", keyId: "", text: "Last observed algorithm: 21"},
                {tag: "key ID alone", crypto: 3, algorithm: "", keyId: "0", text: "Last observed key ID: 0"},
                {tag: "nothing named", crypto: 2, algorithm: "", keyId: "", text: "Last observed: encrypted"}];
        }
        function test_observed_crypto_line(data) {
            var sheet = loader.item;
            sheet.observedCrypto = {crypto: data.crypto, algorithm: data.algorithm, keyId: data.keyId, keyed: true, protocol: "p25"};
            compare(sheet.observedText, data.text);
            compare(sheet.canMatchKey, data.keyId.length > 0);
        }
        // A talkgroup last heard on another protocol never opens DMR talkgroup key assignment, and only a keyed
        // protocol's key ID offers a matching key.
        function test_observed_protocol_guards_the_actions() {
            var sheet = loader.item;
            sheet.observedCrypto = {crypto: 3, algorithm: "1", keyId: "2A", keyed: true, protocol: "nxdn", dmr: false};
            verify(sheet.observedOtherProtocol);
            verify(!sheet.canAssignDmrKey);
            verify(sheet.canMatchKey);
            sheet.observedCrypto = {crypto: 3, algorithm: "", keyId: "", keyed: false, protocol: "unknown", dmr: false};
            verify(!sheet.canMatchKey);
        }
        // Issue #718: the last word of a name still composing on the keyboard
        // is part of the name Apply saves, whether tapped or activated.
        function test_apply_keeps_the_composing_word_data() {
            return [{tag: "tap", tap: true}, {tag: "keyboard or accessibility", tap: false}];
        }
        function test_apply_keeps_the_composing_word(data) {
            var sheet = loader.item;
            var name = findChild(sheet, "talkgroupName");
            name.input.forceActiveFocus();
            name.input.cursorPosition = name.text.length;
            verify(testContext.composeText(" North"));
            compare(name.text, "Dispatch", "the word is still the keyboard's");
            var apply = findChild(sheet, "saveTalkgroup");
            if (data.tap)
                mouseClick(apply, apply.width / 2, apply.height / 2);
            else
                apply.activate();
            compare(recorder.edits, 1);
            compare(recorder.last[4].name, "Dispatch North");
            verify(!sheet.visible);
        }
        // A form sheet: a tap beside it keeps it, and the visible Close asks
        // before an edit goes (including one that is only composing text).
        function test_cancel_is_visible_and_asks() {
            var sheet = loader.item;
            var cancel = findChild(sheet, "talkgroupEditClose");
            verify(cancel !== null && cancel.visible, "the editor offers a visible Close");
            verify(cancel.height >= 48);
            mouseClick(sheet, 4, sheet.height / 2);
            wait(50);
            verify(sheet.visible, "a tap beside the editor keeps it");
            var name = findChild(sheet, "talkgroupName");
            name.input.forceActiveFocus();
            name.input.cursorPosition = name.text.length;
            verify(testContext.composeText("X"));
            cancel.activate();
            verify(sheet.visible, "the composing edit is asked about");
            compare(name.text, "DispatchX");
            var question = null;
            for (var child of sheet.children) {
                if (child.accessibleName === "Discard changes?" && child.visible)
                    question = child;
            }
            verify(question !== null, "Cancel asks before the edit goes");
            findChild(question, "discardDialogDiscard").activate();
            verify(!sheet.visible);
            compare(recorder.edits, 0);
            // Untouched, Cancel just closes.
            sheet.openRow(42, 49, "Dispatch", true, true, 25, false, "18446744073709551614", 9);
            cancel.activate();
            verify(!sheet.visible);
        }
        function test_seven_digit_heading_data() {
            return [
                {tag: "exact", end: 1234567, text: "Talkgroup 1234567"},
                {tag: "range", end: 1234570, text: "Talkgroup 1234567–1234570"}
            ];
        }
        function test_seven_digit_heading(data) {
            // JSON numbers match the double-valued IDs supplied by the models.
            var ids = JSON.parse("[1234567," + data.end + "]");
            loader.item.openRow(ids[0], ids[1], "", true, true, 0, false, "7", 1);
            compare(findChild(loader.item, "talkgroupEditHeading").text, data.text);
        }
        function test_presets_steppers_and_preempt() {
            var sheet = loader.item;
            mouseClick(findChild(sheet, "priorityPreset50"));
            compare(sheet.priorityValue, 50);
            mouseClick(findChild(sheet, "priorityPlus"));
            compare(sheet.priorityValue, 55);
            mouseClick(findChild(sheet, "priorityMinus"));
            compare(sheet.priorityValue, 50);
            mouseClick(findChild(sheet, "priorityPreset0"));
            verify(!findChild(sheet, "preemptToggle").enabled);
            verify(findChild(sheet, "preemptToggle").opacity < 1.0, "a toggle that cannot change looks disabled");
            mouseClick(findChild(sheet, "priorityMinus"));
            compare(sheet.priorityValue, 0);
            mouseClick(findChild(sheet, "priorityPreset100"));
            mouseClick(findChild(sheet, "priorityPlus"));
            compare(sheet.priorityValue, 100);
            mouseClick(findChild(sheet, "preemptToggle"));
            mouseClick(findChild(sheet, "saveTalkgroup"));
            compare(recorder.edits, 1);
            compare(recorder.last[2], "18446744073709551614");
            compare(recorder.last[3], 9);
            compare(recorder.last[4].priority, 100);
            compare(recorder.last[4].preempt, true);
            compare(Object.keys(recorder.last[4]).sort(), ["preempt", "priority"]);
        }
        function test_preempt_hint_follows_listening() {
            var sheet = loader.item;
            var hint = findChild(sheet, "preemptHint");
            verify(hint.text.indexOf("lower-priority") >= 0);
            mouseClick(findChild(sheet, "listeningToggle"));
            verify(hint.text.indexOf("Not tuned") === 0);
        }
        function test_only_changed_fields_and_no_op() {
            mouseClick(findChild(loader.item, "saveTalkgroup"));
            compare(recorder.edits, 0);
            findChild(loader.item, "talkgroupName").text = "Renamed";
            mouseClick(findChild(loader.item, "saveTalkgroup"));
            compare(recorder.edits, 1);
            compare(Object.keys(recorder.last[4]), ["name"]);
            verify(!loader.item.visible);
            // Consecutive actions on the submitted form cannot reuse its generation.
            loader.item.saveRow();
            compare(recorder.edits, 1);
            var remove = findChild(loader.item, "removeTalkgroup");
            remove.clicked();
            remove.clicked();
            compare(recorder.removes, 0);
        }
        function test_remove_requires_two_taps_and_reopen_resets() {
            var button = findChild(loader.item, "removeTalkgroup");
            var heard = loader.item.announcements;
            mouseClick(button);
            compare(recorder.removes, 0);
            // Issue #903: the armed question is read out, as Forget's is.
            compare(button.text, "Tap again to remove");
            compare(loader.item.announced, "Tap again to remove", "TalkBack hears the armed question");
            compare(loader.item.announcements, heard + 1);
            mouseClick(button);
            compare(recorder.removes, 1);
            loader.item.openRow(42, 42, "", true, true, 0, false, "7", 1);
            mouseClick(button);
            compare(recorder.removes, 1);
        }
        function test_card_priority_badge() {
            var component = Qt.createComponent(uiDir + "/TalkgroupCard.qml");
            compare(component.status, Component.Ready);
            var card = component.createObject(loader, {
                width: 300,
                height: 130,
                idText: "42",
                name: "Fire",
                tags: "",
                listening: true,
                listed: true,
                priority: 50,
                preempt: true,
                temporaryAvoidCount: 0,
                lastHeard: 0,
                remembered: false
            });
            verify(card !== null);
            compare(findChild(card, "talkgroupBadge").text, "42 · Priority 50 · Preempt");
            card.preempt = false;
            compare(findChild(card, "talkgroupBadge").text, "42 · Priority 50");
            card.destroy();
        }

        // Issue #708, D11: Record follows Listening. Off and disabled while not tuned, on again when tuned, and
        // editable before the save; sent only where it differs from what the decoder will hold.
        function test_record_follows_listening() {
            var sheet = loader.item;
            sheet.openRow(42, 42, "Dispatch", true, true, 0, false, "7", 3, false);
            var listen = findChild(sheet, "listeningToggle");
            var record = findChild(sheet, "recordToggle");
            var hint = findChild(sheet, "recordHint");
            verify(!record.checked, "the row's own Record");
            verify(record.enabled);
            compare(hint.text, "Saves this talkgroup's calls when call recording is on.");
            verify(record.mapToItem(sheet, 0, 0).y > listen.mapToItem(sheet, 0, 0).y, "under Listening");
            compare(record.opacity, 1.0);
            mouseClick(listen);
            verify(!record.checked && !record.enabled, "not tuned records nothing");
            verify(record.opacity < 1.0, "and looks it");
            compare(hint.text, "Off while not tuned. Tuning it again turns Record back on.");
            mouseClick(listen);
            verify(record.checked && record.enabled, "tuned again records again");
            mouseClick(findChild(sheet, "saveTalkgroup"));
            compare(recorder.edits, 1);
            compare(recorder.last[4], {record: true});
        }
        // D4: with Record calls and Only unknown talkgroups on, a listed
        // talkgroup's calls are not saved, whatever its own Record says.
        function test_record_hint_under_unknown_only() {
            var sheet = loader.item;
            testContext.setPrefs("recordCalls", true);
            testContext.setPrefs("recordUnknownOnly", true);
            sheet.openRow(42, 42, "Dispatch", true, true, 0, false, "7", 3, true);
            var hint = findChild(sheet, "recordHint");
            compare(hint.text, "This talkgroup's calls aren't saved while Only unknown talkgroups is on in Settings.");
            mouseClick(findChild(sheet, "listeningToggle"));
            compare(hint.text, "Off while not tuned. Tuning it again turns Record back on.", "not tuned says so first");
            testContext.setPrefs("recordUnknownOnly", false);
            mouseClick(findChild(sheet, "listeningToggle"));
            compare(hint.text, "Saves this talkgroup's calls when call recording is on.");
            testContext.setPrefs("recordCalls", false);
        }
        // Issue #773: the `*` catch-all row stands for every other talkgroup, which the unknown-only rule records, so
        // its hint says it records; a narrower pattern row is known like any other row.
        function test_record_hint_catch_all_row() {
            var sheet = loader.item;
            testContext.setPrefs("recordCalls", true);
            testContext.setPrefs("recordUnknownOnly", true);
            var hint = findChild(sheet, "recordHint");
            sheet.openRow(0, 0, "Everything else", true, true, 0, false, "7", 3, true, 4, "*");
            compare(hint.text, "Saves this talkgroup's calls when call recording is on.");
            sheet.openRow(0, 0, "Twelves", true, true, 0, false, "7", 3, true, 2, "12*");
            compare(hint.text, "This talkgroup's calls aren't saved while Only unknown talkgroups is on in Settings.");
            testContext.setPrefs("recordUnknownOnly", false);
            testContext.setPrefs("recordCalls", false);
        }
        function test_record_edits_data() {
            return [
                {tag: "record-off", listening: true, record: true, clicks: ["recordToggle"], changes: {record: false}},
                {tag: "record-on", listening: true, record: false, clicks: ["recordToggle"], changes: {record: true}},
                {tag: "tune-without-record", listening: false, record: false, clicks: ["listeningToggle", "recordToggle"], changes: {listening: true, record: false}},
                {tag: "tune-and-record", listening: false, record: false, clicks: ["listeningToggle"], changes: {listening: true}},
                {tag: "untune", listening: true, record: false, clicks: ["listeningToggle"], changes: {listening: false}}
            ];
        }
        function test_record_edits(data) {
            var sheet = loader.item;
            sheet.openRow(42, 42, "Dispatch", data.listening, true, 0, false, "7", 3, data.record);
            for (var name of data.clicks)
                mouseClick(findChild(sheet, name));
            mouseClick(findChild(sheet, "saveTalkgroup"));
            compare(recorder.edits, 1);
            compare(recorder.last[4], data.changes);
        }
        function test_record_change_is_an_edit() {
            var sheet = loader.item;
            sheet.openRow(42, 42, "Dispatch", true, true, 0, false, "7", 3, true);
            mouseClick(findChild(sheet, "recordToggle"));
            findChild(sheet, "talkgroupEditClose").activate();
            verify(sheet.visible, "Close asks before a Record change goes");
            var question = null;
            for (var child of sheet.children) {
                if (child.accessibleName === "Discard changes?" && child.visible)
                    question = child;
            }
            verify(question !== null);
            findChild(question, "discardDialogDiscard").activate();
            compare(recorder.edits, 0);
        }
        function test_heard_add_takes_record() {
            var sheet = loader.item;
            sheet.openRow(55, 55, "", false, false, 0, false, "7", 2);
            verify(!findChild(sheet, "recordToggle").checked);
            mouseClick(findChild(sheet, "listeningToggle"));
            verify(findChild(sheet, "recordToggle").checked, "a heard talkgroup tuned records");
            mouseClick(findChild(sheet, "recordToggle"));
            mouseClick(findChild(sheet, "saveTalkgroup"));
            compare(recorder.last[4].listening, true);
            compare(recorder.last[4].record, false);
        }
        // A pattern row is edited and removed like a range row, by its token; it has no decryption key of its own.
        function test_pattern_row_edits_by_token() {
            var sheet = loader.item;
            sheet.openRow(0, 0, "Twelves", true, true, 0, false, "7", 3, true, 2, "12*");
            compare(findChild(sheet, "talkgroupEditHeading").text, "Talkgroup 12*");
            verify(!sheet.canAssignDmrKey);
            findChild(sheet, "talkgroupName").text = "Twelve hundreds";
            mouseClick(findChild(sheet, "saveTalkgroup"));
            compare(recorder.edits, 1);
            compare(recorder.last[4].name, "Twelve hundreds");
            compare(recorder.last[5], 2);
            compare(recorder.last[6], "12*");
            sheet.openRow(0, 0, "Twelves", true, true, 0, false, "7", 4, true, 2, "12*");
            var remove = findChild(sheet, "removeTalkgroup");
            verify(remove.visible);
            mouseClick(remove);
            mouseClick(remove);
            compare(recorder.removes, 1);
            compare(recorder.last.slice(2), ["7", 4, 2, "12*"]);
            // A listed exact row carries its index, and no pattern.
            sheet.openRow(42, 42, "Dispatch", true, true, 0, false, "7", 5, true, 0);
            findChild(sheet, "talkgroupName").text = "Renamed";
            mouseClick(findChild(sheet, "saveTalkgroup"));
            compare(recorder.last[5], 0);
            compare(recorder.last[6], "");
        }

        function test_heard_add_and_backend_toast() {
            loader.item.openRow(55, 55, "", false, false, 0, false, "7", 2);
            compare(findChild(loader.item, "saveTalkgroup").text, "Add to list");
            verify(!findChild(loader.item, "removeTalkgroup").visible);
            loader.item.backendMessage = "Talkgroup edit refused: stale policy context";
            compare(findChild(loader.item, "talkgroupEditToast").text, loader.item.backendMessage);
            mouseClick(findChild(loader.item, "saveTalkgroup"));
            compare(recorder.edits, 1);
            verify(!loader.item.visible); // Reopen through the model for a fresh version.
        }

        // Issue #903: Save talkgroup list carries the policy version the sheet opened with, so the export and its
        // completion name the table the user was looking at, not whatever is current when the flow completes.
        function test_save_list_carries_the_opened_context() {
            var sheet = loader.item;
            sheet.canSaveList = true;
            saveSpy.clear();
            var button = findChild(sheet, "saveTalkgroupList");
            verify(button !== null && button.visible);
            button.clicked();
            compare(saveSpy.count, 1);
            compare(saveSpy.signalArguments[0][0], "18446744073709551614");
            compare(saveSpy.signalArguments[0][1], 9);
            sheet.canSaveList = false;
            verify(!button.visible);
        }

        // Issue #903: Forget this talkgroup is on a remembered card only, asks with a second tap as Remove does, and
        // forgets the number for the owner the sheet opened with.
        function test_forget_only_on_remembered_cards() {
            var sheet = loader.item;
            var forget = findChild(sheet, "forgetTalkgroup");
            verify(forget !== null);
            verify(!forget.visible, "a listed row opened without the remembered flag has nothing to forget");
            sheet.openRow(55, 55, "", true, false, 0, false, "7", 2, true, -1, "", false, "owner-a");
            verify(!forget.visible, "a card heard only this session has nothing to forget");
            sheet.openRow(55, 55, "", true, false, 0, false, "7", 2, true, -1, "", true, "owner-a");
            verify(forget.visible);
            compare(forget.text, "Forget this talkgroup");
            verify(forget.height >= 48);
            waitForRendering(sheet);
            var heard = sheet.announcements;
            mouseClick(forget);
            compare(forget.text, "Tap again to forget");
            compare(sheet.announced, "Tap again to forget", "TalkBack hears the armed question");
            compare(sheet.announcements, heard + 1);
            compare(recorder.forgets.length, 0);
            // A reopen starts unarmed.
            sheet.openRow(55, 55, "", true, false, 0, false, "7", 2, true, -1, "", true, "owner-a");
            compare(forget.text, "Forget this talkgroup");
            waitForRendering(sheet);
            mouseClick(forget);
            waitForRendering(sheet);
            mouseClick(forget);
            compare(recorder.forgets, [["owner-a", 55]]);
            verify(!sheet.visible);
            compare(recorder.edits, 0);
            compare(recorder.removes, 0);
            verify(!findChild(sheet, "forgetTalkgroupError").visible, "a forget that went through says nothing");
        }

        // Issue #903 (PR2 review r2, P2): a Forget the list refuses (History could not save its log) keeps the sheet
        // open and says so in one line, read out; tapping again retries, and a reopen starts without it.
        function test_refused_forget_is_said_in_the_sheet() {
            var sheet = loader.item;
            var forget = findChild(sheet, "forgetTalkgroup");
            var error = findChild(sheet, "forgetTalkgroupError");
            verify(error !== null);
            sheet.openRow(55, 55, "", true, false, 0, false, "7", 2, true, -1, "", true, "owner-a");
            verify(!error.visible, "nothing refused yet");
            recorder.refuseForget = true;
            waitForRendering(sheet);
            mouseClick(forget);
            waitForRendering(sheet);
            var heard = sheet.announcements;
            mouseClick(forget);
            compare(recorder.forgets, [["owner-a", 55]]);
            verify(sheet.visible, "a refused forget keeps the sheet open");
            verify(error.visible);
            compare(error.text, "Call history could not be saved, so this talkgroup is still remembered.");
            compare(error.Accessible.role, Accessible.AlertMessage);
            compare(sheet.announced, error.text, "TalkBack hears the refusal");
            compare(sheet.announcements, heard + 1);
            compare(forget.text, "Forget this talkgroup", "the button asks again from the start");
            // Tapped again once History saves: the forget goes through and the sheet closes.
            recorder.refuseForget = false;
            waitForRendering(sheet);
            mouseClick(forget);
            waitForRendering(sheet);
            mouseClick(forget);
            compare(recorder.forgets.length, 2);
            verify(!sheet.visible);
            sheet.openRow(55, 55, "", true, false, 0, false, "7", 2, true, -1, "", true, "owner-a");
            verify(!error.visible, "a reopen starts without the refusal");
        }
    }
}
