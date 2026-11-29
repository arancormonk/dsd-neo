// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import DsdNeo

// The keyboard focus ring. Drawn on the control with the active focus once the
// keyboard is in use (PressGate.focusVisible: a key press shows it, a tap or
// click hides it), as CSS :focus-visible does, so a focus handed back in code
// after a tap (a menu's or sheet's opener) does not look pressed. With a screen
// reader on it is always drawn: its user moves by gestures, not keys.
Rectangle {
    objectName: "focusFrame"
    anchors.fill: parent
    anchors.margins: -2
    z: 10
    visible: parent.activeFocus && (PressGate.focusVisible || (typeof screenReader !== "undefined" && screenReader !== null && screenReader.active))
    color: "transparent"
    radius: Theme.radiusButton + 2
    border.width: 2
    border.color: Theme.textPrimary
    Accessible.ignored: true
}
