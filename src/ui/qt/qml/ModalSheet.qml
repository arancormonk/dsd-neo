// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import DsdNeo
import QtQuick.Window

// A centred panel over a dimmed screen.
//
// Only a real tap outside the panel dismisses it: press and release both off
// the panel, with no more movement than a drag threshold. A press that starts
// on the panel and ends beside it, or a drag in the gutter, is not a tap.
// Form sheets (typed input or an in-progress choice) set closesOnOutsideTap to
// false and leave only through their own Cancel/close control, Back or Escape,
// each of which goes through their discard check (issue #718). Menus,
// confirmations, choice sheets, read-only and live-apply sheets keep the
// outside tap.
//
// The barrier accepts every press, so nothing behind the sheet receives
// presses, drags or releases. Panel controls appear above it; taps on
// otherwise empty panel space do not dismiss it.
Rectangle {
    id: sheet

    /** Panel contents, laid out top to bottom. */
    default property alias content: column.data
    /** Gap between the panel's children. */
    property alias spacing: column.spacing
    /** Names the panel item itself, for tests that address it directly. */
    property alias panelObjectName: panelItem.objectName
    property string accessibleName: qsTr("Dialog")
    property var previousFocus: null
    // Issue #902: what stands for the opener (a combo option's selector,
    // `focusReturnTarget`), taken as the opener is captured: the option's
    // delegate may be destroyed while the sheet is open (its model rebuilt).
    property var previousStandIn: null
    onPreviousFocusChanged: {
        if (previousFocus)
            previousStandIn = previousFocus.focusReturnTarget ? previousFocus.focusReturnTarget : null;
    }
    property var dismissHandler: null
    /** Whether a tap outside the panel asks to dismiss; false for form sheets. */
    property bool closesOnOutsideTap: true
    property bool adjustingFocus: false
    readonly property bool isTopModal: Navigation.topModal === sheet
    Accessible.role: Accessible.Dialog
    // Issue #782: nameless while covered or closed, like the rest of it.
    Accessible.name: isTopModal && visible ? accessibleName : ""
    Accessible.ignored: !visible || !isTopModal
    z: 100 + Math.max(0, Navigation.modals.indexOf(sheet))

    // Subclasses with their own open(...) overload bypass this pre-visible focus capture.
    function open() {
        if (visible)
            return;
        // A caller may disable its opener when the sheet becomes visible.
        // Capture focus before those bindings move it to the window root.
        var window = sheet.Window.window;
        var opener = Navigation.openerIn(window);
        visible = true;
        previousFocus = opener;
    }
    // Escape, Back and an outside tap. The composing word is committed first,
    // so a discard check sees what was typed.
    function requestDismiss() {
        Navigation.commitComposing(false);
        if (dismissHandler) {
            dismissHandler();
            return;
        }
        visible = false;
        dismissed();
    }
    // The opener while it is still shown and in reach, else its stand-in,
    // else the item that takes Escape and Back (issue #902,
    // Navigation.restoreFocusFrom()), once: never a surface by itself, which may
    // pass Escape to nothing (a tab Main anchors but does not parent, a
    // layer's loaded screen).
    function restoreFocus(opener, standIn) {
        if (visible)
            return;
        var standsIn = standIn !== undefined ? standIn : (opener && opener.focusReturnTarget ? opener.focusReturnTarget : null);
        Navigation.restoreFocusFrom(sheet, opener, standsIn);
    }
    function focusInside() {
        if (!visible || !isTopModal || adjustingFocus)
            return;
        // The focus a window that is away returns to counts (issue #902): its
        // active focus item is null meanwhile, not outside the sheet.
        var window = sheet.Window.window;
        if (window && !Navigation.contains(sheet, PressGate.focusItemOf(sheet))) {
            adjustingFocus = true;
            sheet.forceActiveFocus();
            adjustingFocus = false;
        }
    }
    Connections {
        target: sheet
        function onVisibleChanged() {
            var window = sheet.Window.window;
            if (sheet.visible) {
                // A reused sheet opens at its top, not where its last visit was
                // scrolled to (issue #718). Before the focus moves below, so the
                // focus reveal that follows still scrolls to a focused field.
                scroll.contentX = 0;
                scroll.contentY = 0;
                Navigation.surfaceOpening(sheet);
                sheet.previousFocus = Navigation.openerIn(window);
                Navigation.clearInput(window);
                Navigation.addModal(sheet);
                sheet.forceActiveFocus();
            } else {
                Navigation.removeModal(sheet);
                // Only input this sheet holds: a sheet above it keeps its
                // field, its word and its keyboard (issue #902).
                if (window && Navigation.contains(sheet, window.activeFocusItem))
                    Navigation.clearInput(window);
                var opener = sheet.previousFocus;
                var standIn = sheet.previousStandIn;
                sheet.previousFocus = null;
                sheet.previousStandIn = null;
                sheet.restoreFocus(opener, standIn);
            }
        }
    }
    Component.onCompleted: {
        if (visible)
            Navigation.addModal(sheet);
    }
    Component.onDestruction: {
        Navigation.removeModal(sheet);
        if (treeRefresh !== null)
            treeRefresh.destroy();
    }
    // What is higher than the panel is read by the keys too: those that the control with the focus has no use for come
    // here. So do those of a sheet over this one, which are not for what it covers. In a field the keys are the field's,
    // whatever it makes of them.
    // Until the focus moves, it stays where they brought it.
    property bool readByKeys: false
    Keys.onPressed: function (event) {
        var most = scroll.contentHeight - scroll.height;
        var focused = sheet.Window.window ? sheet.Window.window.activeFocusItem : null;
        if (!isTopModal || most <= 0 || event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier) || focused && "cursorPosition" in focused)
            return;
        var page = Math.max(48, scroll.height * 0.8);
        var by = {[Qt.Key_PageUp]: -page, [Qt.Key_PageDown]: page, [Qt.Key_Up]: -48, [Qt.Key_Down]: 48, [Qt.Key_Home]: -scroll.contentHeight, [Qt.Key_End]: scroll.contentHeight}[event.key];
        if (by === undefined)
            return;
        readByKeys = true;
        scroll.contentY = Math.max(0, Math.min(most, scroll.contentY + by));
        event.accepted = true;
    }
    Keys.onEscapePressed: Navigation.back(sheet.Window.window)
    Keys.onBackPressed: Navigation.back(sheet.Window.window)
    // It takes its own Escape and Back (Navigation.keyOwner()).
    readonly property Item keyTarget: sheet

    // keyboardRectangle is in window coordinates. Mapping it avoids subtracting
    // the keyboard twice when Android has already resized the usable window.
    property real keyboardTop: Theme.keyboardTop(sheet)
    // Room at the bottom the panel stays out of, as if the sheet ended there:
    // something drawn over the dim that must stay readable (the map's
    // attribution, issue #800). 0 for every other sheet.
    property real bottomInset: 0
    readonly property real availableHeight: Math.max(0, Math.min(height - bottomInset, keyboardTop))
    property real maximumHeight: Math.max(0, availableHeight - 2 * Theme.screenPadding)

    // The control that the focus waits on while the panel is shown from its top: what is new there is to be read first.
    // It is over when the focus moves on.
    property Item waitsOn: null
    function showFromTop(item) {
        item.forceActiveFocus();
        waitsOn = item;
        readByKeys = false;
        Qt.callLater(revealFocus);
    }
    function revealFocus() {
        if (readByKeys)
            return;
        if (waitsOn !== null)
            scroll.contentY = 0;
        else
            Theme.revealFocus(scroll, column, sheet.Window.window ? sheet.Window.window.activeFocusItem : null, scroll.ringRoom);
    }
    /** Scroll @p item, one of the panel's children, into view: an error that appeared below the fold. */
    function reveal(item) {
        column.forceLayout();
        Theme.revealFocus(scroll, column, item, scroll.ringRoom);
    }

    Connections {
        target: sheet.Window.window
        function onActiveFocusItemChanged() {
            // None while another window has it: it comes back to where it was.
            var item = sheet.Window.window.activeFocusItem;
            if (item !== null && item !== sheet.waitsOn)
                sheet.waitsOn = null;
            sheet.readByKeys = false;
            Qt.callLater(sheet.focusInside);
            Qt.callLater(sheet.revealFocus);
        }
    }

    /** Emitted after an outside tap, Escape or Back has hidden a sheet without a dismissHandler. */
    signal dismissed

    /** Whether a point in this sheet's coordinates lies on the panel. */
    function hitsPanel(x, y) {
        var p = sheet.mapToItem(panelItem, x, y);
        return p.x >= 0 && p.y >= 0 && p.x <= panelItem.width && p.y <= panelItem.height;
    }

    anchors.fill: parent
    visible: false
    color: Qt.alpha("#000000", 0.5)

    // Issue #782: tells Android's bridge to read the window's tree again each
    // time this sheet becomes the top layer or stops being it (opened, covered
    // by another sheet, uncovered, closed). Covered or closed, a sheet leaves
    // the accessibility tree, and leaving it raises nothing the bridge passes
    // on, so TalkBack went on swiping through the copy it held of a covered
    // sheet. This item, under the window's content item and never left out of
    // the tree, shows and hides with the sheet's turn on top; the bridge
    // passes a show or hide on as a change to the whole subtree under its
    // parent, the window. Its opacity is 0, so it is reported invisible (an
    // item with no size is not: Qt measures it by its parent, the window), and
    // it has no name: nothing reads or reaches it.
    //
    // It is made the first time the sheet takes the top with a screen reader
    // on, never before: a new item starts out visible, so one built hidden with
    // each sheet raised a show and a hide under the window as its screen was
    // built, each read by the bridge as a change to the whole window (three
    // sheets made the Spectrum's first open about twice as long under TalkBack).
    readonly property bool topTurn: visible && isTopModal
    property Item treeRefresh: null
    onTopTurnChanged: {
        if (topTurn && treeRefresh === null && Window.contentItem !== null && typeof screenReader !== "undefined"
                && screenReader.active)
            treeRefresh = treeRefreshComponent.createObject(Window.contentItem, {
                "objectName": objectName.length ? objectName + "TreeRefresh" : "modalSheetTreeRefresh"
            });
    }
    Component {
        id: treeRefreshComponent
        Item {
            width: 0
            height: 0
            opacity: 0
            visible: sheet.topTurn
            Accessible.role: Accessible.Grouping
            Accessible.focusable: false
        }
    }

    PointerBarrier {
        // A tap, not a click: MouseArea.clicked fires for any press and release
        // inside the area however far the pointer travelled, so a press on the
        // panel's padding that slid off, or a drag in the gutter, would close it.
        property real pressX: 0
        property real pressY: 0
        property bool pressedOutside: false
        property bool moved: false
        onPressed: function (mouse) {
            pressX = mouse.x;
            pressY = mouse.y;
            pressedOutside = !sheet.hitsPanel(mouse.x, mouse.y);
            moved = false;
        }
        onPositionChanged: function (mouse) {
            if (Math.abs(mouse.x - pressX) > Application.styleHints.startDragDistance || Math.abs(mouse.y - pressY) > Application.styleHints.startDragDistance)
                moved = true;
        }
        onCanceled: pressedOutside = false
        onReleased: function (mouse) {
            var tapped = pressedOutside && !moved && !sheet.hitsPanel(mouse.x, mouse.y);
            pressedOutside = false;
            if (!tapped || !sheet.closesOnOutsideTap)
                return;
            sheet.requestDismiss();
            // A sheet dismissed with a field still focused leaves the soft
            // keyboard standing over the screen it went back to.
            InputMethod.hide();
        }
    }

    UiPanel {
        id: panelItem

        anchors.horizontalCenter: parent.horizontalCenter
        y: Math.max(0, (sheet.availableHeight - height) / 2)
        width: Math.min(Theme.formWidth, parent.width - 2 * Theme.screenPadding)
        height: Math.min(sheet.maximumHeight, column.height + 2 * Theme.cardPadding)

        PlexFlickable {
            id: scroll
            objectName: "modalSheetScroll"
            barBeside: true
            ringRoom: 2
            x: Theme.cardPadding - ringRoom
            y: Theme.cardPadding - ringRoom
            width: Math.max(0, parent.width - 2 * x)
            height: Math.max(0, parent.height - 2 * y)
            clip: true
            contentWidth: width
            contentHeight: column.height + 2 * ringRoom
            boundsBehavior: Flickable.StopAtBounds
            onHeightChanged: Qt.callLater(sheet.revealFocus)

            Column {
                id: column
                x: scroll.ringRoom
                y: scroll.ringRoom
                width: Math.max(0, scroll.width - 2 * scroll.ringRoom)
                spacing: 12
            }
        }
    }
}
