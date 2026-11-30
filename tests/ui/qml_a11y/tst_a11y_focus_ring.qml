// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import DsdNeo
import "../../../src/ui/qt/qml" as Ui

// The focus ring with a screen reader on: always drawn on the control with the
// focus, a tap or not, since a screen reader's user moves by gestures, not
// keys (qml/tst_focus_ring.qml covers the run without one). This run is on the
// Basic style the app pins, so PlexToggle's own indicator is Basic's: its
// handle's border is 2 with Qt's visualFocus, 1 without.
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
        // As Main's session-menu return does (a deferred forceActiveFocus()).
        onTriggered: Qt.callLater(function () { opener.forceActiveFocus(); })
    }

    TestCase {
        name: "A11yFocusRing"
        when: windowShown

        function initTestCase() {
            verify(testContext.accessibilityActive(), "run with DSD_QML_TEST_ACCESSIBILITY=1");
            tryVerify(function () { return screenReader.active; }, 1000, "the app reads a screen reader as on");
        }
        function frameOf(control) {
            var frame = findChild(control, "focusFrame");
            verify(frame !== null, "the control draws a FocusFrame");
            return frame;
        }
        function handleBorder() {
            var handle = toggle.indicator.children[0];
            verify(handle !== undefined && handle.border !== undefined, "Basic's Switch handle");
            return handle.border.width;
        }
        function cleanup() {
            menu.visible = false;
            toggle.checked = false;
        }
        function test_hand_back_after_a_tap_draws_the_ring() {
            mouseClick(opener);
            tryVerify(function () { return menu.visible; }, 1000, "a tap opens the menu");
            waitForRendering(menu);
            var row = findChild(menu, "actionMenuAction0");
            verify(row !== null);
            mouseClick(row);
            verify(!menu.visible);
            tryVerify(function () { return opener.activeFocus; }, 1000, "the opener takes the keyboard back");
            compare(PressGate.focusVisible, false, "a tap was the last press");
            verify(frameOf(opener).visible, "the ring is drawn for the screen reader");
        }
        function test_toggle_mixed_input() {
            mouseClick(toggle);
            verify(toggle.activeFocus, "a tap focuses a Switch");
            verify(!toggle.visualFocus);
            compare(handleBorder(), 1, "Basic draws no focus on a tap");
            verify(frameOf(toggle).visible, "the ring is drawn for the screen reader");
            nextButton.forceActiveFocus();
            keyClick(Qt.Key_Tab);
            tryVerify(function () { return toggle.activeFocus; }, 1000, "Tab reaches the toggle");
            verify(toggle.visualFocus);
            compare(handleBorder(), 2, "Basic draws its focus after Tab");
            verify(frameOf(toggle).visible);
            nextButton.forceActiveFocus();
            toggle.forceActiveFocus();
            compare(handleBorder(), 1, "a focus set in code is no visual focus to Qt, so Basic draws none");
            verify(frameOf(toggle).visible);
        }
    }
}
