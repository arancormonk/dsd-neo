// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick

UiPanel {
    id: card
    property string message: ""
    property string source: ""
    property bool canRetry: false
    // "Reconnect" when the receiver ended the session (#647).
    property string retryText: qsTr("Retry")
    // Says where Edit goes (issue #1044): "Edit arguments" when it opens the
    // app's Extra decoder arguments in Settings.
    property string editText: qsTr("Edit source")
    // False for what is not edited in the window: a config file's entry.
    property bool canEdit: true
    Accessible.role: Accessible.AlertMessage
    Accessible.name: !navigationAllowed || !visible ? "" : message
    Accessible.description: !navigationAllowed || !visible ? "" : source
    readonly property bool navigationAllowed: Navigation.allows(card)
    Accessible.ignored: !navigationAllowed || !visible
    property string announcedMessage: ""
    function announceFailure() {
        if (visible && message.length && announcedMessage !== message && typeof Accessible.announce === "function") {
            announcedMessage = message;
            Accessible.announce(message + " " + source);
        }
    }
    onMessageChanged: announceFailure()
    onVisibleChanged: {
        if (visible)
            announceFailure();
        else
            announcedMessage = "";
    }
    signal retry
    signal edit
    signal dismiss
    signal details
    height: body.implicitHeight + 2 * Theme.cardPadding
    border.color: Theme.alertBorder
    Column {
        id: body
        x: Theme.cardPadding
        y: Theme.cardPadding
        width: parent.width - 2 * Theme.cardPadding
        spacing: 10
        Text {
            width: parent.width - close.width
            text: card.message
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: Theme.textPrimary
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(16)
        }
        Text {
            width: parent.width
            text: card.source
            textFormat: Text.PlainText
            wrapMode: Text.WrapAnywhere
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(13)
        }
        Flow {
            width: parent.width
            spacing: 8
            OutlineButton {
                objectName: "failureRetry"
                width: card.canEdit ? (parent.width - 8) / 2 : parent.width
                text: card.retryText
                enabled: card.canRetry
                onClicked: card.retry()
            }
            OutlineButton {
                objectName: "failureEdit"
                width: (parent.width - 8) / 2
                visible: card.canEdit
                text: card.editText
                onClicked: card.edit()
            }
            OutlineButton {
                width: parent.width
                text: qsTr("Details")
                onClicked: card.details()
            }
        }
    }
    IconButton {
        id: close
        icon: "close"
        anchors.top: parent.top
        anchors.right: parent.right
        accessibleName: qsTr("Dismiss source error")
        onClicked: card.dismiss()
    }
}
