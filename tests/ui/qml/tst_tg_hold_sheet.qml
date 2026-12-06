// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// A talkgroup or radio ID typed to hold (TgHoldSheet), and Monitor's Hold TG,
// which holds the call on screen when the decoder can hold it, releases a hold,
// and otherwise opens the form.
Item {
    id: root
    width: 420
    height: 900

    Ui.MonitorScreen {
        id: monitor
        anchors.fill: parent
    }

    TestCase {
        name: "TgHoldSheet"
        when: windowShown

        function item(name) {
            var value = findChild(monitor, name);
            verify(value !== null, name + " is missing");
            return value;
        }
        function sheet() {
            return item("tgHoldSheet");
        }
        function field() {
            return item("tgHoldField");
        }
        function setHero(slot, state, tgId, holdId) {
            testContext.setMetric("slot" + slot + "CallState", state);
            testContext.setMetric("slot" + slot + "CallName", state === 0 ? "" : "Dispatch");
            testContext.setMetric("slot" + slot + "TgId", tgId);
            testContext.setMetric("slot" + slot + "HoldId", holdId);
            testContext.setMetric("leadSlot", state === 0 ? 0 : slot);
        }
        function init() {
            failOnWarning(/TgHoldSheet.qml|MonitorScreen.qml.*Unable to assign/);
            testContext.resetCommands();
            testContext.setHostRunning(true);
            testContext.setMetric("heldTg", 0);
            testContext.setMetric("carrierLock", true);
            testContext.setMetric("scanRotationActive", false);
            setHero(1, 0, 0, 0);
        }
        function cleanup() {
            item("tgHoldDiscard").visible = false;
            item("tgHoldSheet").visible = false;
            setHero(1, 0, 0, 0);
            // A change of the engine's hold ends a press's wait (OutlineButton), so no case starts inside the
            // previous one's.
            testContext.setMetric("heldTg", 1);
            testContext.setMetric("heldTg", 0);
            verify(!item("holdTalkgroupButton").shownChecked);
            testContext.setMetric("carrierLock", false);
            testContext.setHostRunning(false);
        }

        // With no call the decoder can hold and no hold set, Hold TG opens the
        // form: a plain button that sends nothing and reports no checked state.
        function test_hold_tg_opens_the_form_when_nothing_can_be_held() {
            var hold = item("holdTalkgroupButton");
            verify(hold.enabled, "Hold TG stays usable with no call on screen");
            verify(!hold.checkable, "the form's opener is no toggle");
            compare(hold.accessibleName, "Hold a talkgroup by number");
            hold.activate();
            verify(sheet().visible);
            verify(!hold.shownChecked, "opening the form reports no hold");
            compare(hold.Accessible.checked, false);
            compare(testContext.holdCalls(), 0);
            item("tgHoldCancel").activate();
            verify(!sheet().visible);
            compare(testContext.holdCalls(), 0, "cancelling sends nothing");
        }

        // An M17 call's target is a callsign address the decoder cannot hold
        // (slot HoldId 0): Hold TG opens the form instead of sending the
        // address cut to 32 bits.
        function test_m17_hero_offers_the_form_not_its_address() {
            setHero(1, 2, 0x9ABCDEF01234, 0);
            var hold = item("holdTalkgroupButton");
            verify(!hold.checkable);
            hold.activate();
            verify(sheet().visible);
            compare(testContext.holdCalls(), 0);
        }

        // A call that ended moments ago still headlines the hero, and its ID
        // is held in one tap, as before.
        function test_ended_hero_is_held_in_one_tap() {
            setHero(1, 3, 501, 501);
            var hold = item("holdTalkgroupButton");
            verify(hold.checkable);
            hold.activate();
            verify(!sheet().visible, "holding the hero opens no form");
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 501);
        }

        // Two presses before the decoder's state arrives: the second reads as
        // a release (issue #782), never as the form's opener.
        function test_quick_second_press_releases() {
            setHero(1, 2, 777, 777);
            var hold = item("holdTalkgroupButton");
            hold.activate();
            setHero(1, 0, 0, 0);
            verify(hold.checkable, "a press still waiting keeps the toggle");
            hold.activate();
            verify(!sheet().visible);
            compare(testContext.holdCalls(), 2);
            compare(testContext.lastHoldTg(), 0);
        }

        // A hold set releases from Hold TG with nothing on screen.
        function test_hold_tg_releases_a_typed_hold() {
            testContext.setMetric("heldTg", 1234);
            var hold = item("holdTalkgroupButton");
            verify(hold.checkable);
            verify(hold.checked);
            hold.activate();
            verify(!sheet().visible);
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 0);
        }

        // The hero's idle line names the held ID while the site is quiet.
        function test_idle_line_names_the_held_id() {
            var waiting = item("heroWaiting");
            compare(waiting.text, "waiting for a call…");
            testContext.setMetric("heldTg", 16777215);
            compare(waiting.text, "waiting for ID 16777215…");
            testContext.setMetric("carrierLock", false);
            compare(waiting.text, "waiting for signal…", "no signal comes first");
        }

        // At large text on a narrow phone the line loses its words, never the
        // held number; a screen reader hears the whole line.
        function test_idle_line_keeps_the_number_at_large_text_data() {
            return [{tag: "360", width: 360}, {tag: "300", width: 300}];
        }
        function test_idle_line_keeps_the_number_at_large_text(data) {
            root.width = data.width;
            Ui.Theme.fontScale = 2;
            try {
                testContext.setMetric("heldTg", 16777215);
                var waiting = item("heroWaiting");
                verify(waiting.text.indexOf("16777215") >= 0, "the number shows: " + waiting.text);
                verify(!waiting.truncated && waiting.implicitWidth <= waiting.width, "the line fits: " + waiting.text);
                compare(monitor.heroWaitingLine(Number.POSITIVE_INFINITY), "waiting for ID 16777215…");
            } finally {
                Ui.Theme.resetFontScale();
                root.width = 420;
            }
        }

        function test_parse_data() {
            return [
                {tag: "empty", text: "", valid: false},
                {tag: "zero", text: "0", valid: false},
                {tag: "one", text: "1", valid: true, id: 1},
                {tag: "leading-zeros", text: "00042", valid: true, id: 42},
                {tag: "largest", text: "16777215", valid: true, id: 16777215},
                {tag: "past-24-bits", text: "16777216", valid: false},
                {tag: "nine-digits", text: "123456789", valid: false},
                {tag: "sign", text: "-5", valid: false},
                {tag: "plus", text: "+5", valid: false},
                {tag: "separator", text: "1,234", valid: false},
                {tag: "space", text: "12 34", valid: false},
                {tag: "arabic-indic", text: "١٢٣", valid: false},
                {tag: "fullwidth", text: "１２", valid: false}
            ];
        }
        // Only ASCII digits name an ID, 1 to 16777215: Hold is offered for no
        // other text, and the error line says the range once something is typed.
        function test_parse(data) {
            monitor.openTgHold();
            field().text = data.text;
            compare(sheet().idValid, data.valid);
            compare(item("tgHoldConfirm").inputValid, data.valid);
            compare(field().error.length > 0, data.text.length > 0 && !data.valid);
            if (data.valid) {
                item("tgHoldConfirm").activate();
                compare(testContext.holdCalls(), 1);
                compare(testContext.lastHoldTg(), data.id);
                verify(!sheet().visible, "a hold the decoder took closes the form");
            } else {
                item("tgHoldConfirm").activate();
                compare(testContext.holdCalls(), 0, "nothing is sent for text that names no ID");
                verify(sheet().visible);
            }
        }

        // Return on the focused field holds as the button does, and the soft
        // keyboard's action key says Done, never Next.
        function test_enter_holds() {
            monitor.openTgHold();
            compare(field().input.EnterKey.type, Qt.EnterKeyDone);
            field().input.forceActiveFocus();
            for (var key of [Qt.Key_4, Qt.Key_3, Qt.Key_2, Qt.Key_1])
                keyClick(key);
            compare(field().text, "4321");
            keyClick(Qt.Key_Return);
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 4321);
            verify(!sheet().visible);
        }

        // A ninth digit typed is kept and refused with the range error, never
        // dropped: its eight-digit prefix is another valid ID.
        function test_ninth_digit_is_refused_not_dropped() {
            monitor.openTgHold();
            field().input.forceActiveFocus();
            for (var key of [Qt.Key_1, Qt.Key_2, Qt.Key_3, Qt.Key_4, Qt.Key_5, Qt.Key_6, Qt.Key_7, Qt.Key_8, Qt.Key_9])
                keyClick(key);
            compare(field().text, "123456789");
            verify(!sheet().idValid);
            verify(field().error.length > 0);
            keyClick(Qt.Key_Return);
            compare(testContext.holdCalls(), 0);
            verify(sheet().visible);
        }

        // A release press waiting for the engine's state shows unchecked; with
        // no call to hold, the next press opens the form, never a checked
        // "hold" that sends 0.
        function test_pending_release_then_form() {
            testContext.setMetric("heldTg", 1234);
            var hold = item("holdTalkgroupButton");
            compare(hold.accessibleName, "Release hold on 1234");
            compare(hold.Accessible.checked, true);
            hold.activate();
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 0);
            compare(hold.Accessible.checked, false);
            hold.activate();
            compare(testContext.holdCalls(), 1, "nothing more is sent");
            verify(sheet().visible, "the form opens");
            compare(hold.Accessible.checked, false);
        }

        // While a hold is set, Hold TG names the ID it releases, not the call
        // on screen.
        function test_release_names_the_held_id() {
            testContext.setMetric("heldTg", 1234);
            setHero(1, 2, 5678, 5678);
            testContext.setMetric("slot1CallKind", 2);
            var hold = item("holdTalkgroupButton");
            compare(hold.accessibleName, "Release hold on 1234");
            hold.activate();
            compare(testContext.lastHoldTg(), 0);
            // A hold press names the ID it asked for while it waits.
            hold.activate();
            compare(testContext.lastHoldTg(), 5678);
            compare(hold.accessibleName, "Release hold on 5678");
            testContext.setMetric("slot1CallKind", 0);
        }

        // A call arriving between press and release changes what the tap
        // means: the tap is dropped, neither held nor opening the form.
        function test_tap_dropped_when_its_action_changes() {
            var hold = item("holdTalkgroupButton");
            mousePress(hold);
            setHero(1, 2, 901, 901);
            mouseRelease(hold);
            compare(testContext.holdCalls(), 0);
            verify(!sheet().visible);
            mouseClick(hold);
            compare(testContext.holdCalls(), 1, "an unchanged tap acts");
            compare(testContext.lastHoldTg(), 901);
        }

        // Hold TG sends the decoder's holdable ID, never the shown target: a
        // P25 patch call shown as supergroup 200 was admitted for member 100.
        function test_hero_hold_sends_the_hold_id() {
            setHero(1, 2, 200, 100);
            item("holdTalkgroupButton").activate();
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 100);
        }

        // A hold changed under the finger (the API, the other slot's menu)
        // drops a release tap: it never clears a hold it did not name.
        function test_release_tap_dropped_when_the_hold_changes() {
            testContext.setMetric("heldTg", 123);
            var hold = item("holdTalkgroupButton");
            mousePress(hold);
            testContext.setMetric("heldTg", 456);
            mouseRelease(hold);
            compare(testContext.holdCalls(), 0);
            monitor.openTgHold();
            var release = item("tgHoldRelease");
            mousePress(release);
            testContext.setMetric("heldTg", 789);
            mouseRelease(release);
            compare(testContext.holdCalls(), 0);
            verify(sheet().visible);
        }

        // A hold press not queued (no session) shows the engine's state again
        // at once, so the next press is no release of nothing.
        function test_refused_press_shows_no_hold() {
            commands.setHoldAccepted(false);
            setHero(1, 2, 300, 300);
            var hold = item("holdTalkgroupButton");
            hold.activate();
            compare(testContext.holdCalls(), 1);
            verify(!hold.shownChecked);
            compare(hold.Accessible.checked, false);
        }

        // A press waiting when its session stops shows the stop, not the press.
        function test_session_end_drops_a_waiting_press() {
            setHero(1, 2, 300, 300);
            var hold = item("holdTalkgroupButton");
            hold.activate();
            verify(hold.shownChecked);
            testContext.setHostRunning(false);
            verify(!hold.shownChecked);
            testContext.setHostRunning(true);
            setHero(1, 0, 0, 0);
            hold.activate();
            verify(sheet().visible, "an idle new session's first press opens the form");
            compare(testContext.holdCalls(), 1);
        }

        // Return on an ID refused keeps the field focused, so it can be fixed
        // and held.
        function test_refused_entry_can_be_corrected() {
            monitor.openTgHold();
            field().input.forceActiveFocus();
            for (var key of [Qt.Key_1, Qt.Key_6, Qt.Key_7, Qt.Key_7, Qt.Key_7, Qt.Key_2, Qt.Key_1, Qt.Key_6])
                keyClick(key);
            keyClick(Qt.Key_Return);
            compare(testContext.holdCalls(), 0);
            verify(field().input.activeFocus, "the field keeps the focus");
            keyClick(Qt.Key_Backspace);
            keyClick(Qt.Key_5);
            compare(field().text, "16777215");
            keyClick(Qt.Key_Return);
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 16777215);
        }

        // A Hold tap commits the keyboard's composing word first. A committed
        // character that is no ASCII digit (a full-width six) stays in the
        // text and the ID is refused: the shorter text, another valid ID, is
        // never held. The field keeps the focus for the correction.
        function test_composed_entry_is_judged_whole() {
            monitor.openTgHold();
            field().text = "1677721";
            field().input.cursorPosition = 7;
            field().input.forceActiveFocus();
            verify(testContext.composeText("\uff16"));
            item("tgHoldConfirm").activate();
            compare(testContext.holdCalls(), 0);
            verify(!sheet().idValid, "the text holds what was committed: " + field().text);
            verify(sheet().visible);
            verify(field().input.activeFocus, "the field keeps the focus");
        }

        // A composed digit that makes the ID too large is refused the same
        // way, the field kept for the correction.
        function test_composed_digit_past_the_range_is_refused() {
            monitor.openTgHold();
            field().text = "1677721";
            field().input.cursorPosition = 7;
            field().input.forceActiveFocus();
            verify(testContext.composeText("6"));
            item("tgHoldConfirm").activate();
            compare(testContext.holdCalls(), 0);
            compare(field().text, "16777216");
            verify(field().input.activeFocus);
        }

        // A tap leaves the keyboard focus where it was; the form gives it back
        // to Hold TG, where it came from.
        function test_focus_returns_to_hold_tg() {
            var mute = item("muteButton");
            mute.forceActiveFocus();
            mouseClick(item("holdTalkgroupButton"));
            verify(sheet().visible);
            item("tgHoldCancel").activate();
            verify(!sheet().visible);
            tryVerify(function () { return item("holdTalkgroupButton").activeFocus; }, 1000, "Hold TG has the focus back");
        }

        // Any change of the session's state closes the form and its question.
        function test_session_state_change_closes_the_form() {
            monitor.openTgHold();
            field().text = "12";
            item("tgHoldCancel").activate();
            verify(item("tgHoldDiscard").visible);
            decoderHost.sessionStateChanged();
            verify(!sheet().visible);
            verify(!item("tgHoldDiscard").visible);
            compare(testContext.holdCalls(), 0);
        }

        // What a hardware keyboard types stays in the field, so a sign or a
        // separator is shown and refused, never dropped into another ID.
        function test_keyboard_non_digits_are_refused() {
            monitor.openTgHold();
            field().input.forceActiveFocus();
            keyClick(Qt.Key_Minus);
            keyClick(Qt.Key_1);
            keyClick(Qt.Key_Comma);
            keyClick(Qt.Key_2);
            compare(field().text, "-1,2");
            verify(!sheet().idValid);
            verify(field().error.length > 0);
            keyClick(Qt.Key_Return);
            compare(testContext.holdCalls(), 0);
        }

        // A hold queued nowhere (no session to send to) keeps the form and the
        // typed ID, and says why.
        function test_refused_hold_keeps_the_form() {
            commands.setHoldAccepted(false);
            monitor.openTgHold();
            field().text = "55";
            item("tgHoldConfirm").activate();
            verify(sheet().visible);
            compare(field().text, "55");
            var message = item("tgHoldMessage");
            verify(message.visible);
            verify(message.text.length > 0);
        }

        // The menu's opening fills the held ID, and Release sends 0.
        function test_menu_opening_fills_the_held_id_and_releases() {
            testContext.setMetric("heldTg", 98765);
            monitor.openTgHold();
            compare(field().text, "98765");
            var release = item("tgHoldRelease");
            verify(release.visible);
            compare(release.text, "Release hold on 98765");
            release.activate();
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 0);
            verify(!sheet().visible);
        }

        function test_release_hidden_without_a_hold() {
            monitor.openTgHold();
            verify(!item("tgHoldRelease").visible);
        }

        // A typed ID is asked about before Cancel drops it; an untouched form
        // closes at once.
        function test_cancel_asks_only_after_typing() {
            monitor.openTgHold();
            item("tgHoldCancel").activate();
            verify(!sheet().visible);
            monitor.openTgHold();
            field().text = "12";
            item("tgHoldCancel").activate();
            verify(sheet().visible, "a typed ID is not dropped without asking");
            verify(item("tgHoldDiscard").visible, "Cancel asks first");
            compare(testContext.holdCalls(), 0);
        }

        // Back (Escape) and an outside tap never drop a typed ID: Back asks,
        // an outside tap does nothing, and nothing is sent either way.
        function test_back_and_outside_tap_keep_a_typed_id() {
            monitor.openTgHold();
            field().input.forceActiveFocus();
            keyClick(Qt.Key_4);
            keyClick(Qt.Key_2);
            mouseClick(root, 5, 5);
            verify(sheet().visible, "an outside tap keeps the form");
            compare(field().text, "42");
            field().input.forceActiveFocus();
            keyClick(Qt.Key_Escape);
            verify(sheet().visible, "Back asks before dropping the ID");
            verify(item("tgHoldDiscard").visible);
            compare(field().text, "42");
            compare(testContext.holdCalls(), 0);
        }

        // The live hold is named on Release while the form is open, whatever
        // the field holds.
        function test_release_names_the_live_hold() {
            testContext.setMetric("heldTg", 111);
            monitor.openTgHold();
            testContext.setMetric("heldTg", 222);
            compare(item("tgHoldRelease").text, "Release hold on 222");
            compare(field().text, "111", "the field keeps what it was filled with");
        }

        // Any new reading of the held ID ends a press's wait: after a release
        // press, a hold on another ID read back is offered for release.
        function test_new_held_id_ends_the_wait() {
            testContext.setMetric("heldTg", 123);
            var hold = item("holdTalkgroupButton");
            hold.activate();
            compare(testContext.lastHoldTg(), 0);
            testContext.setMetric("heldTg", 456);
            verify(hold.shownChecked);
            compare(hold.accessibleName, "Release hold on 456");
        }

        // The form never outlives its session: a stop closes it and sends nothing.
        function test_session_stop_closes_the_form() {
            monitor.openTgHold();
            field().text = "12";
            item("tgHoldCancel").activate();
            verify(item("tgHoldDiscard").visible);
            testContext.setHostRunning(false);
            verify(!sheet().visible);
            verify(!item("tgHoldDiscard").visible, "nothing the form asked outlives it");
            compare(testContext.holdCalls(), 0);
        }

        // Said only while a scan rotates.
        function test_scan_note() {
            monitor.openTgHold();
            var note = item("tgHoldScanNote");
            verify(!note.visible);
            testContext.setMetric("scanRotationActive", true);
            verify(note.visible);
        }
    }
}
