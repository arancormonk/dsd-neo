// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// Listen's entries of the user's config file, below the saved systems: the file and each of its profiles, which start as
// the file says and are changed in the file alone, so a row has Play and nothing else. Without any it is not there.
Column {
    id: section

    objectName: "configEntriesSection"
    // Listen shows Systems.
    property bool current: false
    // What the saved systems are searched for: only the entries with it in their name are shown.
    property string query: ""

    signal play(string entryId)

    function matches(name) {
        return name.toLowerCase().indexOf(query.trim().toLowerCase()) >= 0;
    }
    readonly property bool shown: current && configEntries.names.some(matches)

    visible: shown
    height: shown ? implicitHeight : 0
    spacing: Theme.gap

    Column {
        width: parent.width
        topPadding: 6
        spacing: 6
        MicroLabel {
            objectName: "configEntriesHeading"
            width: parent.width
            wrapMode: Text.Wrap
            text: qsTr("From %1").arg(configEntries.fileName)
        }
        ReadableText {
            objectName: "configEntriesHint"
            width: parent.width
            text: (configEntries.count > 1 ? qsTr("These start exactly as %1 says. To change one, edit the file.")
                : qsTr("This starts exactly as %1 says. To change it, edit the file.")).arg(configEntries.fileName)
            wrapMode: Text.Wrap
            color: Theme.textSecondary
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(13)
        }
    }

    component EntryRow: UiPanel {
        id: card

        required property string entryId
        required property string name
        required property string detail
        required property string refusal
        readonly property bool matching: section.matches(name)

        objectName: "configEntry"
        width: section.width
        visible: matching
        height: matching ? Math.max(labels.height, playButton.height) + 2 * Theme.cardPadding : 0

        Column {
            id: labels
            x: Theme.cardPadding
            width: playButton.x - 12 - x
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            ReadableText {
                objectName: "configEntryName"
                width: parent.width
                text: Util.oneLine(card.name)
                maximumLineCount: 1
                elide: Text.ElideRight
                color: Theme.textPrimary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(17)
                font.weight: Font.Bold
            }
            ReadableText {
                objectName: "configEntryDetail"
                width: parent.width
                visible: card.detail.length > 0
                text: card.detail
                wrapMode: Text.Wrap
                color: Theme.textSubdued
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(12)
            }
            ReadableText {
                id: refusalText
                objectName: "configEntryRefusal"
                width: parent.width
                visible: card.refusal.length > 0
                text: qsTr("Cannot start: %1").arg(card.refusal)
                wrapMode: Text.Wrap
                color: Theme.alert
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
                // Play is off then, so this takes the keyboard's place on the row and brings it into view.
                activeFocusOnTab: reachable || activeFocus
                FocusFrame {}
            }
        }
        PlayCircle {
            id: playButton
            objectName: "configEntryPlay"
            x: parent.width - Theme.cardPadding - width
            anchors.verticalCenter: parent.verticalCenter
            accessibleName: qsTr("Listen to %1").arg(card.name)
            Accessible.description: navigationAllowed && visible && card.refusal.length > 0 ? refusalText.text : ""
            enabled: card.refusal.length === 0 && !decoderHost.transitioning
            onClicked: section.play(card.entryId)
        }
    }

    Repeater {
        model: configEntries
        EntryRow {}
    }
}
