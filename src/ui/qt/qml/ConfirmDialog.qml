// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick

ModalSheet {
    id: sheet

    property string title: qsTr("Confirm")
    property string message: ""
    property string confirmText: qsTr("Confirm")
    property string cancelText: qsTr("Cancel")
    property bool showCancel: true
    property bool destructive: false
    // An alert line under the message: why the last confirm did not go through.
    property string error: ""
    // False leaves the sheet open on confirm, for a handler that may keep it
    // (with an error) for another try; the handler closes it otherwise.
    property bool closeOnConfirm: true
    signal confirmed
    signal cancelled
    accessibleName: title

    // Why it is asked once more, above the question; empty the first time.
    property string reason: ""
    property string announced: ""
    property int announcements: 0
    // Ask once more, still open or open again, by the title as it is now. The user has read neither that nor why, so both
    // are read out and in view, and the focus leaves the action.
    function askAgain(why) {
        error = "";
        if (!visible)
            open();
        reason = why;
        Navigation.announce(sheet, reasonText, why + "\n" + title);
        showFromTop(cancelButton);
    }
    onVisibleChanged: {
        if (!visible)
            reason = "";
    }

    function confirm() {
        if (!visible)
            return;
        if (closeOnConfirm)
            visible = false;
        confirmed();
    }
    function cancel() {
        if (!visible)
            return;
        visible = false;
        cancelled();
    }
    dismissHandler: cancel

    ReadableText {
        id: reasonText
        objectName: "confirmReason"
        width: parent.width
        visible: text.length > 0
        text: sheet.reason
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.alert
        Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
    }
    Text {
        objectName: "confirmTitle"
        width: parent.width
        text: sheet.title
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(17)
        font.weight: Font.Bold
        color: Theme.textPrimary
    }
    ReadableText {
        objectName: "confirmMessage"
        width: parent.width
        text: sheet.message
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSubdued
    }
    ReadableText {
        objectName: "confirmError"
        width: parent.width
        visible: text.length > 0
        text: sheet.error
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.alert
        Accessible.role: Accessible.AlertMessage
    }
    OutlineButton {
        objectName: "confirmActionButton"
        width: parent.width
        text: sheet.confirmText
        border.color: sheet.destructive ? Theme.magenta : Theme.controlBorder
        onClicked: sheet.confirm()
    }
    OutlineButton {
        id: cancelButton
        objectName: "confirmCancelButton"
        visible: sheet.showCancel
        width: parent.width
        text: sheet.cancelText
        onClicked: sheet.cancel()
    }
}
