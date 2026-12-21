// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// One toggle row: title, helper line, switch. The shape every panel that asks a
// yes/no question uses - the settings panels and the RadioReference import
// options. The divider is the caller's to ask for, because only the caller knows
// whether the row is the last one in its panel.
Item {
    id: row
    // Issue #902: its reach for the keyboard (PressGate).
    readonly property bool inReach: row.Accessible.focusable

    property string title: ""
    property string subtitle: ""
    // Why the last change did not take, under the helper line in the alert
    // colour; empty for none (issue #697: a refused scan-list switch).
    property string note: ""
    property bool checked: false
    property bool showDivider: false
    // Issue #940: what a tap would do now (GatedTapHandler.pressKey): a press whose key changed before its release is
    // dropped, never turned into the opposite toggle. Null: a tap toggles whatever the row shows at the release.
    property var pressKey: null
    signal toggled(bool checked)

    width: parent ? parent.width : 0
    height: Math.max(Theme.minimumTouchSize, labels.implicitHeight + 24)
    // Held while it has the focus (see OutlineButton).
    activeFocusOnTab: (Navigation.allows(row) && visible && enabled) || activeFocus
    Accessible.role: Accessible.Switch
    Accessible.name: !navigationAllowed || !visible ? "" : title
    Accessible.focusable: navigationAllowed && visible
    Accessible.description: !navigationAllowed || !visible ? "" : note.length > 0 ? subtitle + "\n" + note : subtitle
    Accessible.checkable: true
    Accessible.checked: checked
    readonly property bool navigationAllowed: Navigation.allows(row)
    Accessible.ignored: !navigationAllowed || !visible
    Accessible.onPressAction: activate()
    Accessible.onToggleAction: activate()
    function activate() {
        if (enabled && Navigation.allows(row) && row.visible) {
            // Issue #718: a choice made mid-word keeps the word.
            Navigation.commitComposing(false);
            toggled(!checked);
        }
    }
    Keys.onPressed: function (event) {
        if (Navigation.activationPress(event, Window.activeFocusItem))
            activate();
    }
    Keys.onReleased: function (event) {
        Navigation.activationRelease(event);
    }
    FocusFrame {}
    GatedTapHandler {
        pressKey: row.pressKey
        onAllowedTap: row.activate()
    }

    Column {
        id: labels
        anchors.left: parent.left
        anchors.right: rowSwitch.left
        anchors.leftMargin: Theme.cardPadding
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
        spacing: 3

        Text {
            width: parent.width
            Accessible.ignored: true
            text: row.title
            // A scan list's name, or a reason that quotes one: drawn as
            // written, never as markup (all three lines).
            textFormat: Text.PlainText
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(15)
            font.weight: Font.DemiBold
            color: Theme.textPrimary
            wrapMode: Text.Wrap
        }

        Text {
            width: parent.width
            visible: text.length > 0
            Accessible.ignored: true
            text: row.subtitle
            textFormat: Text.PlainText
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(12)
            color: Theme.textSubdued
            // Wrapped rather than elided: the helper line is what makes the
            // question answerable, and 62px holds the two 12px lines a wrapped
            // one needs. Eliding instead truncates the longer helpers on a
            // narrow screen, which is where they matter most.
            wrapMode: Text.Wrap
        }

        Text {
            width: parent.width
            visible: text.length > 0
            Accessible.ignored: true
            text: row.note
            textFormat: Text.PlainText
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(12)
            color: Theme.alert
            wrapMode: Text.Wrap
        }
    }

    PlexSwitch {
        id: rowSwitch

        anchors.right: parent.right
        anchors.rightMargin: Theme.cardPadding
        anchors.verticalCenter: parent.verticalCenter
        checked: row.checked
        interactive: false
        onToggled: function (state) {
            row.toggled(state);
        }
    }

    Rectangle {
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: Theme.cardPadding
        height: 1
        visible: row.showDivider
        color: Theme.divider
    }
}
