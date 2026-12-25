// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// Segmented selector (the Appearance setting): equal segments in one outlined
// track, selected segment tinted cyan.
Rectangle {
    id: control

    property var model: []
    property int currentIndex: 0
    signal selected(int index)

    // A name for the choice as a whole (the Scan list's "Gain"), which makes
    // the control a node above its segments. Unnamed, it is no node: the
    // segments are the choice. Named, it has its own gate, as every node a
    // screen reader reaches does: Qt lifts a part with none over its covered
    // parent, and it stayed in the tree under a sheet.
    property string accessibleName: ""
    Accessible.name: !navigationAllowed || !visible || accessibleName.length === 0 ? "" : accessibleName
    readonly property bool navigationAllowed: Navigation.allows(control)
    // Gate first: see OutlineButton.
    Accessible.ignored: !navigationAllowed || !visible || accessibleName.length === 0

    // Give the keyboard to segment @p index (the chosen one by default), for a
    // caller whose focused control went away under it. With none chosen, or
    // that one disabled, the first enabled segment takes it (issue #899).
    // Returns whether a segment has the focus.
    function focusSegment(index) {
        var item = segments.itemAt(index === undefined ? currentIndex : index);
        for (var i = 0; (!item || !item.enabled) && i < segments.count; ++i)
            item = segments.itemAt(i);
        if (!item || !item.enabled)
            return false;
        item.forceActiveFocus();
        return true;
    }

    property real labelHeight: 0
    // Issue #646: every label at one size, the smallest any of them needs for
    // its words to fit (WholeWordLabel), so a shrunk label never sits beside
    // larger ones.
    property real labelPixelSize: 0
    function shareLabelSize() {
        var size = 0;
        for (var i = 0; i < segments.count; ++i) {
            var item = segments.itemAt(i) as Segment;
            if (item && (size <= 0 || item.fitPixelSize < size))
                size = item.fitPixelSize;
        }
        labelPixelSize = size;
    }
    function measureLabels() {
        var measured = 0;
        for (var i = 0; i < segments.count; ++i) {
            var item = segments.itemAt(i) as Segment;
            if (item)
                measured = Math.max(measured, item.textHeight);
        }
        labelHeight = measured;
    }
    implicitHeight: Math.max(54, labelHeight + 30)
    radius: Theme.radiusButton
    color: Theme.dark ? Theme.bg : Theme.panel
    border.width: 1
    border.color: Theme.controlBorder

    Row {
        anchors.fill: parent
        anchors.margins: 3

        Repeater {
            id: segments
            model: control.model
            onItemAdded: {
                control.shareLabelSize();
                Qt.callLater(control.measureLabels);
            }
            onItemRemoved: {
                control.shareLabelSize();
                Qt.callLater(control.measureLabels);
            }

            component Segment: Rectangle {
                id: segment
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: Navigation.allows(segment) && segment.visible
                required property int index
                required property var modelData
                // The label's laid-out height (code_map "Qt QML editing
                // convention"), at the size it is drawn at.
                readonly property real textHeight: segmentLabel.height
                onTextHeightChanged: Qt.callLater(control.measureLabels)
                readonly property real fitPixelSize: segmentLabel.fitPixelSize
                onFitPixelSizeChanged: control.shareLabelSize()

                // Held while it has the focus (see OutlineButton).
                activeFocusOnTab: (Navigation.allows(control) && visible && enabled) || activeFocus
                Accessible.role: Accessible.RadioButton
                Accessible.name: !navigationAllowed || !visible ? "" : modelData
                Accessible.focusable: navigationAllowed && visible
                Accessible.checkable: true
                Accessible.checked: active
                readonly property bool navigationAllowed: Navigation.allows(control)
                Accessible.ignored: !navigationAllowed || !visible
                Accessible.onPressAction: choose()
                function choose() {
                    if (!enabled || !Navigation.allows(control) || !control.visible)
                        return;
                    // Issue #718: a choice made mid-word keeps the word.
                    Navigation.commitComposing(false);
                    control.selected(index);
                }
                Keys.onPressed: function (event) {
                    if (Navigation.activationPress(event, Window.activeFocusItem))
                        choose();
                }
                Keys.onReleased: function (event) {
                    Navigation.activationRelease(event);
                }
                FocusFrame {}
                readonly property bool active: control.currentIndex === index

                width: (control.width - 6) / control.model.length
                height: parent.height
                radius: Theme.radiusButton - 3
                color: active ? Theme.chipSelectedFill : "transparent"
                border.width: active ? 1 : 0
                border.color: Theme.cyan

                // Issue #646: whole words at every text size; the segment's
                // name reads the label in full when it is elided.
                WholeWordLabel {
                    id: segmentLabel
                    anchors.centerIn: parent
                    width: parent.width - 12
                    horizontalAlignment: Text.AlignHCenter
                    text: modelData
                    basePixelSize: 13
                    measureWeight: Font.DemiBold
                    sharedPixelSize: control.labelPixelSize
                    font.weight: parent.active ? Font.DemiBold : Font.Normal
                    color: parent.active ? Theme.cyan : Theme.textSecondary
                }

                GatedTapHandler {
                    onAllowedTap: choose()
                }
            }
            Segment {}
        }
    }
}
