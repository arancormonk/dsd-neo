// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// The keyboard shortcuts of the desktop window, listed in Settings.
UiPanel {
    objectName: "settingsShortcuts"
    height: shortcutColumn.height + 2 * Theme.cardPadding

    Column {
        id: shortcutColumn
        x: Theme.cardPadding
        y: Theme.cardPadding
        width: parent.width - 2 * Theme.cardPadding
        spacing: 10

        MicroLabel {
            width: parent.width
            wrapMode: Text.Wrap
            text: qsTr("Keyboard shortcuts")
        }

        Repeater {
            model: Desktop.shortcuts

            Item {
                id: shortcutRow
                required property var modelData
                width: shortcutColumn.width
                height: Math.max(shortcutText.height, shortcutKeys.height)

                ReadableText {
                    id: shortcutText
                    anchors.left: parent.left
                    anchors.right: shortcutKeys.left
                    anchors.rightMargin: Theme.gap
                    text: shortcutRow.modelData.text
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(14)
                    color: Theme.textPrimary
                }
                ReadableText {
                    id: shortcutKeys
                    anchors.right: parent.right
                    text: shortcutRow.modelData.keys
                    font.family: Theme.mono
                    font.pixelSize: Theme.fontSize(13)
                    color: Theme.textSecondary
                }
            }
        }
    }
}
