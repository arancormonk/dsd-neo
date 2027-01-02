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

    Ui.ModalSheet {
        id: sheet
        anchors.fill: parent
        Ui.OutlineButton {
            id: first
            width: parent.width
            text: "Go on"
        }
        Item {
            id: between
            width: parent.width
            height: 10
        }
        Ui.OutlineButton {
            id: last
            width: parent.width
            text: "Done"
        }
    }
    // As a form's question whether to let go of its changes.
    Ui.ModalSheet {
        id: over
        parent: sheet
        anchors.fill: parent
        Ui.OutlineButton {
            id: overButton
            width: parent.width
            text: "Keep"
        }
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
            over.visible = false;
            sheet.visible = false;
            between.height = 10;
            testRoot.width = 420;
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
        // A control as wide as its sheet has the whole ring inside what the
        // sheet clips, also where the sheet is scrolled to it, and the sheet
        // is no larger for it.
        function test_a_sheet_cuts_no_ring_data() {
            return [{tag: "360", width: 360, between: 10}, {tag: "1100", width: 1100, between: 10},
                    {tag: "360, scrolled", width: 360, between: 2000}];
        }
        function test_a_sheet_cuts_no_ring(data) {
            testRoot.width = data.width;
            between.height = data.between;
            sheet.open();
            waitForRendering(sheet);
            var scroll = findChild(sheet, "modalSheetScroll");
            for (var button of [first, last, first]) {
                button.forceActiveFocus(Qt.TabFocusReason);
                waitForRendering(sheet);
                var frame = frameOf(button);
                var at = frame.mapToItem(scroll, 0, 0);
                verify(at.x >= 0 && at.x + frame.width <= scroll.width, "its sides");
                tryVerify(function () {
                    var y = frame.mapToItem(scroll, 0, 0).y;
                    return y >= 0 && y + frame.height <= scroll.height;
                }, 1000, "above and below");
            }
            var panel = scroll.parent;
            compare(first.mapToItem(panel, 0, 0).x, Ui.Theme.cardPadding);
            compare(first.width, panel.width - 2 * Ui.Theme.cardPadding);
            if (data.between === 10) {
                compare(panel.height, first.height + last.height + 10 + 2 * 12 + 2 * Ui.Theme.cardPadding);
                compare(scroll.contentHeight, scroll.height, "nothing to scroll");
            }
        }
        // A sheet that is higher than the window is read by the keys that the
        // control with the focus leaves alone; the next Tab brings its control
        // into view again.
        function test_a_sheet_scrolls_by_keys() {
            between.height = 2000;
            sheet.open();
            waitForRendering(sheet);
            var scroll = findChild(sheet, "modalSheetScroll");
            var most = scroll.contentHeight - scroll.height;
            keyClick(Qt.Key_Tab);
            verify(first.activeFocus);
            for (var step of [[Qt.Key_Down, 48], [Qt.Key_Up, 0], [Qt.Key_PageDown, scroll.height * 0.8], [Qt.Key_PageUp, 0], [Qt.Key_End, most], [Qt.Key_Home, 0]]) {
                keyClick(step[0]);
                fuzzyCompare(scroll.contentY, step[1], 0.5);
                wait(20);
                fuzzyCompare(scroll.contentY, step[1], 0.5, "it stays there");
            }
            keyClick(Qt.Key_End);
            verify(first.activeFocus, "the focus is where it was");
            keyClick(Qt.Key_PageUp, Qt.ControlModifier);
            fuzzyCompare(scroll.contentY, most, 0.5);
            keyClick(Qt.Key_Tab, Qt.ShiftModifier);
            keyClick(Qt.Key_Tab);
            tryVerify(function () { return first.mapToItem(scroll, 0, 0).y >= 0; }, 1000, "the focus is in view");
        }
        // The keys that a sheet over it has no use for come here by way of its
        // parent, and are not for the one that is covered.
        function test_a_covered_sheet_is_not_scrolled() {
            between.height = 2000;
            sheet.open();
            waitForRendering(sheet);
            over.open();
            waitForRendering(over);
            overButton.forceActiveFocus();
            var scroll = findChild(sheet, "modalSheetScroll");
            for (var key of [Qt.Key_End, Qt.Key_PageDown, Qt.Key_Down]) {
                keyClick(key);
                compare(scroll.contentY, 0);
            }
            over.visible = false;
            first.forceActiveFocus();
            keyClick(Qt.Key_End);
            verify(scroll.contentY > 0);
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
