// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

Item {
    id: root
    width: 420
    height: 900

    Ui.MonitorScreen {
        id: monitor
        anchors.fill: parent
    }

    TestCase {
        name: "MonitorOtherSlot"
        when: windowShown

        function item(name) {
            var found = findChild(monitor, name);
            verify(found !== null, name + " is missing");
            return found;
        }
        function openMenu() {
            var more = item("otherSlotMore");
            verify(more.visible && more.enabled);
            waitForRendering(monitor);
            mouseClick(more);
            var menu = item("otherSlotMenu");
            tryCompare(menu, "visible", true);
            compare(menu.menuSlot, monitor.otherSlot);
            compare(menu.menuTgId, monitor.otherTgId);
            waitForRendering(monitor);
            return menu;
        }
        function init() {
            testContext.resetCommands();
            testContext.setHostRunning(true);
            testContext.setMetric("leadSlot", 1);
            testContext.setMetric("slot1CallState", 2);
            testContext.setMetric("slot2CallState", 2);
            testContext.setMetric("slot1CallName", "Dispatch");
            testContext.setMetric("slot2CallName", "Fireground");
            testContext.setMetric("slot1TgId", 456);
            testContext.setMetric("slot2TgId", 1234567);
            testContext.setMetric("slot1HoldId", 456);
            testContext.setMetric("slot2HoldId", 1234567);
            testContext.setMetric("slot1SkipTarget", 456);
            testContext.setMetric("slot2SkipTarget", 1234567);
            testContext.setMetric("slot1LockoutTarget", 456);
            testContext.setMetric("slot2LockoutTarget", 1234567);
            testContext.setMetric("heldTg", 0);
            testContext.setMetric("persistTgLockouts", true);
        }
        function cleanup() {
            item("otherSlotMenu").visible = false;
            monitor.visible = true;
            for (var slot = 1; slot <= 2; ++slot) {
                testContext.setMetric("slot" + slot + "CallState", 0);
                testContext.setMetric("slot" + slot + "CallName", "");
                testContext.setMetric("slot" + slot + "TgId", 0);
                testContext.setMetric("slot" + slot + "HoldId", 0);
                testContext.setMetric("slot" + slot + "SkipTarget", 0);
                testContext.setMetric("slot" + slot + "LockoutTarget", 0);
                testContext.setMetric("slot" + slot + "SkipRefusal", 0);
                testContext.setMetric("slot" + slot + "LockoutRefusal", 0);
            }
            testContext.setMetric("slot2CallKind", 0);
            testContext.setMetric("leadSlot", 0);
            testContext.setMetric("twoSlotCarrier", false);
            testContext.setMetric("heldTg", 0);
            testContext.setMetric("persistTgLockouts", true);
            testContext.setHostRunning(false);
            testContext.resetCommands();
        }
        function test_skip_targets_other_slot_data() {
            return [{tag: "slot2", lead: 1}, {tag: "slot1", lead: 2}];
        }
        function test_skip_targets_other_slot(data) {
            testContext.setMetric("leadSlot", data.lead);
            var skip = item("otherSlotSkip");
            verify(skip.visible && skip.enabled);
            verify(skip.height >= 48);
            verify(item("otherSlotMore").height >= 48);
            compare(skip.accessibleName, "Skip this call on slot " + (3 - data.lead));
            waitForRendering(monitor);
            mouseClick(skip);
            compare(testContext.skipSlotCalls(), 1);
            compare(testContext.lastSkipSlot(), 2 - data.lead);
            compare(testContext.lockoutSlotCalls(), 0);
        }
        function test_hold_and_release() {
            var menu = openMenu();
            var hold = item("otherSlotHold");
            compare(hold.text, "Hold TG 1234567");
            var description = item("actionMenuDescription0");
            verify(description.visible);
            compare(description.text, "Only group calls to this ID and private calls with this radio are heard");
            verify(hold.enabled);
            mouseClick(hold);
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 1234567);
            verify(!menu.visible);
            testContext.setMetric("heldTg", 1234567);
            openMenu();
            hold = item("otherSlotHold");
            compare(hold.text, "Release hold");
            // Read with its own description, not the Hold's.
            compare(item("actionMenuDescription0").text, "Calls to other talkgroups and radios are heard again");
            mouseClick(hold);
            compare(testContext.holdCalls(), 2);
            compare(testContext.lastHoldTg(), 0);
            verify(!menu.visible);
        }
        // A private call on the other slot holds its radio and has no talkgroup to lock out.
        function test_private_call_menu() {
            testContext.setMetric("slot2CallKind", 3);
            // The decoder's Lock out refuses a private call (DSD_APP_CALL_ACTION_PRIVATE); Hold and Skip still act.
            testContext.setMetric("slot2LockoutTarget", 0);
            testContext.setMetric("slot2LockoutRefusal", 4);
            var menu = openMenu();
            var hold = item("otherSlotHold");
            compare(hold.text, "Hold radio 1234567");
            compare(item("actionMenuDescription0").text, "Only group calls to this ID and private calls with this radio are heard");
            verify(hold.enabled);
            var avoid = item("otherSlotAvoid");
            verify(!avoid.enabled);
            compare(item("actionMenuDescription1").text, "A private call has no talkgroup to lock out");
            menu.activate(1);
            compare(testContext.lockoutSlotCalls(), 0);
            menu.activate(0);
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 1234567);
        }
        function test_hold_requires_numeric_talkgroup() {
            testContext.setMetric("slot2TgId", 0);
            testContext.setMetric("slot2HoldId", 0);
            testContext.setMetric("heldTg", 456);
            var menu = openMenu();
            verify(!item("otherSlotHold").enabled);
            menu.activate(0);
            compare(testContext.holdCalls(), 0);
            verify(menu.visible);
        }
        // The menu holds the decoder's holdable ID, never the shown target: a call shown as 1234567 that the decoder
        // cannot hold (an M17 address, say) offers no Hold, and nothing is sent.
        function test_unholdable_target_offers_no_hold() {
            testContext.setMetric("slot2HoldId", 0);
            var menu = openMenu();
            verify(!item("otherSlotHold").enabled);
            menu.activate(0);
            compare(testContext.holdCalls(), 0);
        }
        // The menu names and sends the decoder's holdable ID, never the shown target (a P25 patch call shown as its
        // supergroup is held by the member it was admitted for).
        function test_hold_sends_the_hold_id() {
            testContext.setMetric("slot2HoldId", 4321);
            var menu = openMenu();
            compare(item("otherSlotHold").text, "Hold TG 4321");
            menu.activate(0);
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 4321);
        }
        // A change of the admitted ID alone (the shown supergroup kept, another member admitted) closes the menu: its
        // Hold would send an ID it no longer names.
        function test_menu_closes_when_only_the_hold_id_changes() {
            testContext.setMetric("slot2HoldId", 100);
            var menu = openMenu();
            testContext.setMetric("slot2HoldId", 101);
            verify(!menu.visible);
            menu.activate(0);
            compare(testContext.holdCalls(), 0);
        }
        // Any hold set while the menu is open closes it, whatever its ID, and so does a change of the call's kind.
        function test_menu_closes_on_any_hold_or_kind_change() {
            var menu = openMenu();
            testContext.setMetric("heldTg", 777);
            verify(!menu.visible);
            testContext.setMetric("heldTg", 0);
            menu = openMenu();
            testContext.setMetric("slot2CallKind", 3);
            verify(!menu.visible);
            // Any change of kind, private or not (a voice call replaced by data on the same ID).
            testContext.setMetric("slot2CallKind", 0);
            menu = openMenu();
            testContext.setMetric("slot2CallKind", 5);
            verify(!menu.visible);
            menu.activate(0);
            compare(testContext.holdCalls(), 0);
        }
        // A hold changed while the menu is open (from the API, the session menu) closes it, so a stale Release hold
        // never clears the new hold, and a stale Hold never replaces it.
        function test_menu_closes_when_the_hold_changes() {
            testContext.setMetric("heldTg", 1234567);
            var menu = openMenu();
            compare(item("otherSlotHold").text, "Release hold");
            testContext.setMetric("heldTg", 777);
            verify(!menu.visible);
            menu.activate(0);
            compare(testContext.holdCalls(), 0);
            testContext.setMetric("heldTg", 0);
            menu = openMenu();
            compare(item("otherSlotHold").text, "Hold TG 1234567");
            testContext.setMetric("heldTg", 1234567);
            verify(!menu.visible);
        }
        function test_avoid_targets_captured_slot_data() {
            return [
                {tag: "slot2-session", lead: 1, persist: false},
                {tag: "slot2-saved", lead: 1, persist: true},
                {tag: "slot1-session", lead: 2, persist: false},
                {tag: "slot1-saved", lead: 2, persist: true}
            ];
        }
        function test_avoid_targets_captured_slot(data) {
            testContext.setMetric("leadSlot", data.lead);
            testContext.setMetric("persistTgLockouts", data.persist);
            var menu = openMenu();
            var avoid = item("otherSlotAvoid");
            compare(avoid.text, data.persist ? "Lock out" : "Avoid TG");
            var description = item("actionMenuDescription1");
            verify(description.visible);
            compare(description.text, data.persist ? "Lock out talkgroup and save" : "Avoid talkgroup for this session");
            mouseClick(avoid);
            compare(testContext.lockoutSlotCalls(), 1);
            compare(testContext.lastLockoutSlot(), 2 - data.lead);
            compare(testContext.skipSlotCalls(), 0);
            verify(!menu.visible);
        }
        // Issue #1086: the menu's Lock out names the call it opened on, not the one on the slot by then, which the
        // decoder then refuses.
        function test_avoid_names_the_call_the_menu_opened_on() {
            testContext.setMetric("slot2LockoutAction", "slot2 opened on");
            openMenu();
            testContext.setMetric("slot2LockoutAction", "slot2 now");
            mouseClick(item("otherSlotAvoid"));
            compare(testContext.lockoutSlotCalls(), 1);
            compare(testContext.lastNamedAction("lockout"), "slot2 opened on");
            testContext.setMetric("slot2LockoutAction", "slot2 lockout");
        }
        function test_avoid_label_is_captured_on_open_data() {
            return [{tag: "session", persist: false}, {tag: "saved", persist: true}];
        }
        function test_avoid_label_is_captured_on_open(data) {
            testContext.setMetric("persistTgLockouts", data.persist);
            var menu = openMenu();
            var expectedLabel = data.persist ? "Lock out" : "Avoid TG";
            var expectedDescription = data.persist ? "Lock out talkgroup and save" : "Avoid talkgroup for this session";
            compare(item("otherSlotAvoid").text, expectedLabel);
            testContext.setMetric("persistTgLockouts", !data.persist);
            tryCompare(menu, "visible", false);
            compare(item("otherSlotAvoid").text, expectedLabel);
            compare(item("actionMenuDescription1").text, expectedDescription);
            menu.activate(0);
            menu.activate(1);
            compare(testContext.holdCalls(), 0);
            compare(testContext.lockoutSlotCalls(), 0);
            compare(testContext.skipSlotCalls(), 0);
            openMenu();
            compare(item("otherSlotAvoid").text, data.persist ? "Avoid TG" : "Lock out");
            compare(item("actionMenuDescription1").text, data.persist ? "Avoid talkgroup for this session" : "Lock out talkgroup and save");
            mouseClick(item("otherSlotAvoid"));
            compare(testContext.lockoutSlotCalls(), 1);
            compare(testContext.lastLockoutSlot(), 1);
            verify(!menu.visible);
        }
        function test_menu_closes_when_call_changes_data() {
            return [{tag: "hero-ended"}, {tag: "talkgroup-changed"}, {tag: "other-ended"}];
        }
        function test_menu_closes_when_call_changes(data) {
            var menu = openMenu();
            if (data.tag === "hero-ended") {
                testContext.setMetric("slot1CallState", 1);
                testContext.setMetric("leadSlot", 2);
                compare(monitor.otherSlot, 1);
            } else if (data.tag === "talkgroup-changed") {
                testContext.setMetric("slot2TgId", 7654321);
                testContext.setMetric("slot2HoldId", 7654321);
                compare(monitor.otherSlot, 2);
            } else {
                testContext.setMetric("slot2CallState", 1);
            }
            tryCompare(menu, "visible", false);
            compare(menu.menuSlot, 2);
            compare(menu.menuTgId, 1234567);
            // A pending activation cannot act on a newly headlined or replaced call.
            menu.activate(0);
            menu.activate(1);
            compare(testContext.holdCalls(), 0);
            compare(testContext.lockoutSlotCalls(), 0);
            compare(testContext.skipSlotCalls(), 0);
        }
        // What sits directly under the strip (#718): the list, headed by the
        // "Signal & site" disclosure.
        function belowStripY() {
            var below = item("monitorDetailsCard");
            verify(below.visible);
            return below.mapToItem(monitor, 0, 0).y;
        }
        function verifyIdleStrip(slot) {
            var panel = item("otherSlotPanel");
            verify(panel.visible);
            compare(item("otherSlotLabel").text, "SLOT " + slot + " · idle");
            // The line's node is the strip's one node, idle too (issue #901 r4 F3, r5 H2): it reads the idle
            // state the label draws, and the identity is not drawn.
            verify(item("otherSlotNode").visible, "the strip's node is kept while idle");
            verify(!item("otherSlotIdentity").visible, "idle, the identity is not drawn");
            compare(item("otherSlotNode").Accessible.name, "SLOT " + slot + " · idle");
            var skip = item("otherSlotSkip");
            var more = item("otherSlotMore");
            verify(!skip.visible && !more.visible);
            verify(skip.Accessible.ignored && more.Accessible.ignored);
            // Hidden, the controls keep their places: the strip does not reflow between idle and active.
            verify(skip.width > 0 && more.width > 0);
        }
        // On a two-slot carrier the strip holds its place: the other slot's call starting and ending moves nothing
        // below it, and the active strip's controls are the ones the cases above act on.
        function test_strip_holds_place_on_two_slot_carrier_data() {
            return [{tag: "slot2", lead: 1}, {tag: "slot1", lead: 2}];
        }
        function test_strip_holds_place_on_two_slot_carrier(data) {
            testContext.setMetric("twoSlotCarrier", true);
            testContext.setMetric("leadSlot", data.lead);
            var other = 3 - data.lead;
            waitForRendering(monitor);
            var activeY = belowStripY();
            var skip = item("otherSlotSkip");
            verify(skip.visible && skip.enabled && !skip.Accessible.ignored);
            compare(item("otherSlotLabel").text, "SLOT " + other);
            testContext.setMetric("slot" + other + "CallState", 0);
            waitForRendering(monitor);
            verifyIdleStrip(other);
            compare(belowStripY(), activeY);
            testContext.setMetric("slot" + other + "CallState", 2);
            waitForRendering(monitor);
            compare(belowStripY(), activeY);
            verify(skip.visible && !skip.Accessible.ignored);
            compare(item("otherSlotLabel").text, "SLOT " + other);
            mouseClick(skip);
            compare(testContext.skipSlotCalls(), 1);
            compare(testContext.lastSkipSlot(), other - 1);
        }
        // Large text widens Skip rather than cutting its label short; normal text keeps the 70 px button.
        // Issue #901 r5 H1: an ended call's flags are kept through its hold (slotCallView()), but the idle strip
        // draws only "SLOT 2 · idle" and must say only that: its node read "SLOT 2 · idle, PRIVATE, EMERGENCY, ENC"
        // for a private encrypted emergency call that had ended. An active call's tags are still read, drawn or not.
        function test_idle_strip_says_no_ended_call_tags() {
            testContext.setMetric("twoSlotCarrier", true);
            testContext.setMetric("slot2CallKind", 3); // CALL_KIND_PRIVATE
            testContext.setMetric("slot2CallEmergency", true);
            testContext.setMetric("slot2CallEnc", true);
            // r8 L4: wide enough that the plan draws all three tags beside the call, so the idle strip's hiding them is
            // the idle rule's doing, not the room's (at 420 dp PRIVATE and ENC were left out for want of room).
            root.width = 700;
            try {
                waitForRendering(monitor);
                verify(monitor.otherPrivate && monitor.otherEmergency && monitor.otherEnc, "the call's flags");
                for (var shown of ["otherSlotLabel", "otherPrivateTag", "otherEmergencyTag", "otherEncTag"])
                    verify(item(shown).visible, "the call's strip draws " + shown + " at 700 dp");
                var active = item("otherSlotNode").Accessible.name;
                for (var word of ["SLOT 2", "PRIVATE", "EMERGENCY", "ENC"])
                    verify(active.indexOf(word) >= 0, "an active call reads " + word + ": " + active);
                // Ended, held: the flags stay, the strip is idle.
                testContext.setMetric("slot2CallState", 1);
                waitForRendering(monitor);
                verify(monitor.stripIdle, "the ended call leaves the strip idle");
                verify(monitor.otherEmergency && monitor.otherEnc, "the hold keeps the flags");
                compare(item("otherSlotLabel").text, "SLOT 2 · idle");
                // r7 K5: nor does it draw them, so the text-reach walk's exemption for idle tags is only for its
                // every-branch pass, which forces them visible.
                for (var tag of ["otherPrivateTag", "otherEmergencyTag", "otherEncTag"])
                    verify(!item(tag).visible, "the idle strip draws " + tag);
                verify(item("otherSlotLabel").visible && !item("otherSlotLabel").truncated, "the idle label, whole");
                compare(item("otherSlotNode").Accessible.name, "SLOT 2 · idle", "the idle strip says only what it draws");
            } finally {
                root.width = 420;
                testContext.setMetric("slot2CallEmergency", false);
                testContext.setMetric("slot2CallEnc", false);
            }
        }

        function test_skip_label_fits_large_text() {
            var skip = item("otherSlotSkip");
            compare(skip.width, 70);
            Ui.Theme.fontScale = 1.6;
            try {
                waitForRendering(monitor);
                verify(skip.width > 70);
            } finally {
                Ui.Theme.fontScale = 1;
            }
            compare(skip.width, 70);
        }
        // With no call on either slot the reserved strip stands for slot 2.
        function test_idle_strip_with_no_call_is_slot_2() {
            testContext.setMetric("twoSlotCarrier", true);
            testContext.setMetric("slot1CallState", 0);
            testContext.setMetric("slot2CallState", 0);
            testContext.setMetric("leadSlot", 0);
            waitForRendering(monitor);
            verifyIdleStrip(2);
            mouseClick(item("otherSlotPanel"));
            compare(testContext.skipSlotCalls(), 0);
            verify(!item("otherSlotMenu").visible);
        }
        // An FDMA carrier keeps no strip; a second call is still shown while the carrier is not known as two-slot.
        function test_fdma_carrier_shows_no_idle_strip() {
            testContext.setMetric("twoSlotCarrier", false);
            testContext.setMetric("slot2CallState", 0);
            waitForRendering(monitor);
            verify(!item("otherSlotPanel").visible);
            testContext.setMetric("leadSlot", 0);
            testContext.setMetric("slot1CallState", 0);
            verify(!item("otherSlotPanel").visible);
            testContext.setMetric("leadSlot", 1);
            testContext.setMetric("slot1CallState", 2);
            testContext.setMetric("slot2CallState", 2);
            verify(item("otherSlotPanel").visible);
            verify(item("otherSlotSkip").visible);
        }
        function test_hiding_monitor_closes_menu() {
            var menu = openMenu();
            verify(menu.visible);
            monitor.visible = false;
            // A hidden parent hides the menu whether or not it closed: only showing
            // the Monitor again tells a closed menu from a hidden one.
            monitor.visible = true;
            waitForRendering(monitor);
            compare(menu.visible, false, "hiding the Monitor closes the menu");
        }
    }
}
