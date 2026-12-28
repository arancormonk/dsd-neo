// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// The mouse over a control in a desktop window (Desktop.hover() makes it; a phone
// has none): a light shade over the control, and a hand for the pointer. It says
// nothing a control does not say without a mouse.
Rectangle {
    id: shade

    /** The control's GatedTapHandler; null for a Qt Quick Control. Untyped: that type names Desktop, which names this one. */
    property var tap: null
    // The control, whose corners the shade takes where it has any.
    readonly property var control: parent
    /** A click here would reach the control. */
    readonly property bool usable: (tap === null || tap.enabled) && !!parent && parent.enabled && Navigation.allows(parent)

    objectName: "hoverShade"
    anchors.fill: parent
    radius: control && control.radius !== undefined ? control.radius : 8
    color: Qt.alpha(Theme.textPrimary, 0.05)
    visible: hover.hovered && usable

    HoverHandler {
        id: hover
        parent: shade.parent
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad | PointerDevice.Stylus
        // The innermost control alone: a row's button, not the row as well. One that takes no click, as the switch in a
        // row that is all one control, leaves it to what is around it.
        enabled: shade.usable
        blocking: true
        cursorShape: Qt.PointingHandCursor
    }
}
