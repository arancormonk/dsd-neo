// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import DsdNeo
import "../../../src/ui/qt/qml" as Ui

// The focus ring follows the input modality (PressGate.focusVisible), as CSS
// :focus-visible does: a focus handed back in code after a tap draws no ring,
// one reached by a key does. The screen-reader half runs in
// qml_a11y/tst_a11y_focus_ring.qml, where accessibility is on.
Item {
    id: testRoot
    width: 420
    height: 900

    Ui.IconButton {
        id: opener
        x: 20
        y: 20
        icon: "more"
        accessibleName: "Session options"
        enabled: !menu.visible
        onClicked: menu.open()
    }
    Ui.IconButton {
        id: nextButton
        x: 100
        y: 20
        icon: "close"
        enabled: !menu.visible
    }
    Ui.PlexToggle {
        id: toggle
        x: 20
        y: 100
        width: 300
        text: "Compact view"
        enabled: !menu.visible
    }
    Ui.ActionMenu {
        id: menu
        title: "Session"
        actions: [{text: "Compact view"}, {text: "Settings"}]
        // The opener takes the keyboard back once the row has fired, as Main's
        // session-menu return does (a deferred forceActiveFocus()).
        onTriggered: Qt.callLater(function () { opener.forceActiveFocus(); })
    }

    TestCase {
        name: "FocusRing"
        when: windowShown

        function frameOf(control) {
            var frame = findChild(control, "focusFrame");
            verify(frame !== null, "the control draws a FocusFrame");
            return frame;
        }
        function init() {
            testRoot.Window.window.requestActivate();
            tryVerify(function () { return testRoot.Window.window.active; });
            verify(!screenReader.active, "this run has no screen reader");
        }
        function cleanup() {
            menu.visible = false;
            toggle.checked = false;
        }
        // Tap the opener, tap a row: the menu hands the keyboard back to the
        // opener, which draws no ring (it looked pressed until something else
        // took the focus). The next key that moves the focus shows it again.
        function test_hand_back_after_a_tap_draws_no_ring() {
            mouseClick(opener);
            tryVerify(function () { return menu.visible; }, 1000, "a tap opens the menu");
            waitForRendering(menu);
            var row = findChild(menu, "actionMenuAction0");
            verify(row !== null);
            mouseClick(row);
            verify(!menu.visible);
            tryVerify(function () { return opener.activeFocus; }, 1000, "the opener takes the keyboard back");
            compare(PressGate.focusVisible, false, "a tap was the last press");
            verify(!frameOf(opener).visible, "no ring after a tap");
            keyClick(Qt.Key_Shift);
            verify(opener.activeFocus);
            verify(!frameOf(opener).visible, "a modifier pressed alone shows no ring");
            keyClick(Qt.Key_Tab);
            tryVerify(function () { return nextButton.activeFocus; }, 1000, "Tab moves on");
            verify(PressGate.focusVisible);
            verify(frameOf(nextButton).visible, "a key shows the ring where the focus is");
            keyClick(Qt.Key_Tab, Qt.ShiftModifier);
            tryVerify(function () { return opener.activeFocus; }, 1000, "Shift+Tab comes back");
            verify(frameOf(opener).visible, "and the opener draws it now");
        }
        // A key, then the same hand-back in code: the ring is drawn, as a
        // keyboard user needs to see where the focus went.
        function test_hand_back_after_a_key_draws_the_ring() {
            nextButton.forceActiveFocus();
            keyClick(Qt.Key_Tab, Qt.ShiftModifier);
            tryVerify(function () { return opener.activeFocus; }, 1000);
            keyClick(Qt.Key_Return);
            tryVerify(function () { return menu.visible; }, 1000, "Return opens the menu");
            waitForRendering(menu);
            var row = findChild(menu, "actionMenuAction1");
            row.forceActiveFocus();
            keyClick(Qt.Key_Return);
            verify(!menu.visible);
            tryVerify(function () { return opener.activeFocus; }, 1000, "the opener takes the keyboard back");
            verify(frameOf(opener).visible, "the ring after a key");
        }
        // PlexToggle has two focus marks: the custom ring, which follows the
        // input modality, and Basic's own indicator, which follows Qt's
        // visualFocus (a Tab or Shortcut focus reason only). A tap focuses it
        // with neither; Tab with both; a focus handed back in code after a key
        // with the ring only.
        function test_toggle_mixed_input() {
            mouseClick(toggle);
            verify(toggle.checked, "the tap toggled it");
            verify(toggle.activeFocus, "a tap focuses a Switch");
            verify(!toggle.visualFocus, "no Basic focus mark after a tap");
            verify(!frameOf(toggle).visible, "and no ring");
            nextButton.forceActiveFocus();
            keyClick(Qt.Key_Tab);
            tryVerify(function () { return toggle.activeFocus; }, 1000, "Tab reaches the toggle");
            verify(toggle.visualFocus, "the Basic focus mark after Tab");
            verify(frameOf(toggle).visible, "and the ring");
            nextButton.forceActiveFocus();
            toggle.forceActiveFocus();
            verify(!toggle.visualFocus, "a focus set in code is no visual focus to Qt");
            verify(frameOf(toggle).visible, "the ring follows the last press, a key's");
            mouseClick(toggle);
            verify(!toggle.checked);
            verify(!frameOf(toggle).visible, "a tap hides the ring again");
        }
    }
}
