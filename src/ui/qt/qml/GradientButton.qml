// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// The primary action: a 1.5px cyan→magenta gradient border wrapping a quiet fill.
// The gradient is the accent; the inside stays calm so the label carries.
Item {
    id: control
    // Issue #902: its reach for the keyboard (PressGate).
    readonly property bool inReach: control.Accessible.focusable

    property string text: ""
    signal clicked

    property string accessibleName: text
    // As OutlineButton's: what a tap acts on, and whether a held key repeats.
    property var pressKey: null
    property bool repeats: true
    // Issue #718: the part of the gate that depends on typed input, kept apart
    // from `enabled` (busy, permission and other real guards). While a field
    // holds the keyboard's composing word the button stays live, so a tap can
    // commit that word and then recheck this before acting; otherwise the
    // button is disabled exactly as before.
    property bool inputValid: true
    // Whether the press also ends the field's editing (OutlineButton's): false
    // for a form that refuses what was typed and keeps the field and keyboard
    // for the correction, dismissing them itself once it takes the entry.
    property bool finishesEditing: true
    enabled: inputValid || Navigation.composing
    // Held while the button has active focus: Qt refuses to drop activeFocusOnTab
    // from the active focus item (and warns), so a focused button that disables or
    // hides keeps it until the focus has moved, then the gate applies again.
    activeFocusOnTab: (Navigation.allows(control) && enabled && inputValid && visible) || activeFocus
    Accessible.role: Accessible.Button
    // Named only while in the tree, from the gate itself (see OutlineButton).
    Accessible.name: !navigationAllowed || !visible ? "" : accessibleName
    // Issue #782: focusable only while in the tree, so a copy Android still
    // holds of a covered or hidden control (no event tells it the control
    // left the tree) is not a swipe stop.
    Accessible.focusable: navigationAllowed && visible
    readonly property bool navigationAllowed: Navigation.allows(control)
    Accessible.ignored: !navigationAllowed || !visible
    Accessible.onPressAction: activate()
    function activate() {
        if (!enabled || !Navigation.allows(control) || !control.visible)
            return;
        // Finish the keyboard's word and the field's editing before the action
        // reads the form; the validity bindings re-evaluate on the spot.
        Navigation.commitComposing(control.finishesEditing);
        if (inputValid)
            clicked();
    }
    Keys.onPressed: function (event) {
        if (Navigation.activationPress(event, Window.activeFocusItem) && (repeats || !event.isAutoRepeat))
            activate();
    }
    Keys.onReleased: function (event) {
        Navigation.activationRelease(event);
    }
    FocusFrame {}

    implicitHeight: Math.max(Theme.minimumTouchSize, label.implicitHeight + 24)

    // Disabled dims the gradient stroke and label but keeps the fill opaque —
    // control-level opacity would let the gradient bleed through the inside.
    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusButton
        opacity: control.enabled && control.inputValid ? 1.0 : 0.35
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop {
                position: 0.0
                color: Theme.cyan
            }
            GradientStop {
                position: 1.0
                color: Theme.magenta
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        anchors.margins: 1.5
        radius: Theme.radiusButton - 1.5
        color: Theme.dark ? Theme.bg : Theme.panel

        Rectangle {
            anchors.fill: parent
            radius: parent.radius
            color: Qt.alpha(Theme.cyan, tap.pressed && control.enabled && control.inputValid ? 0.10 : 0.0)

            Behavior on color {
                ColorAnimation {
                    duration: 120
                }
            }
        }
    }

    Text {
        id: label
        anchors.centerIn: parent
        width: Math.max(0, control.width - 24)
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        text: control.text
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(15)
        font.weight: Font.Bold
        opacity: control.enabled && control.inputValid ? 1.0 : 0.45
        color: Theme.textPrimary
    }

    GatedTapHandler {
        id: tap
        enabled: control.enabled
        pressKey: control.pressKey
        onAllowedTap: control.activate()
    }
}
