// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
import QtQuick

// What becomes of a form whose save was refused, because another program changed the same of its record. The form stays as
// it is under the question, with all that was typed.
ModalSheet {
    id: sheet

    property string title: ""
    property string message: ""
    // What each button does; one without is not there.
    property var choices: ({})
    property string announced: ""
    property int announcements: 0
    accessibleName: title

    // Asks about @p said, the answer of the save, when it is such a clash. @p does: {theirs, mine}, and mine gets the record
    // that the save is to go over.
    function askAbout(said, does) {
        if (said.reason !== "clash" || !(said.theirs || !does.mine))
            return;
        choices = {
            theirs: does.theirs,
            mine: does.mine ? function () {
                does.mine(said.theirs);
            } : null
        };
        title = said.question || qsTr("Another program changed this too.");
        message = !does.mine ? qsTr("Nothing was saved yet. “Open theirs” shows it as it is now.")
                : said.question ? qsTr("Nothing was saved yet. “Save mine anyway” replaces that and keeps everything else they changed.")
                : qsTr("Nothing was saved yet. “Save mine anyway” keeps everything they changed.");
        open();
        // The user has read neither, and the focus goes to what changes nothing.
        Navigation.announce(sheet, titleText, title + "\n" + message);
        showFromTop(keepButton);
    }
    function choose(action) {
        visible = false;
        action();
    }

    ReadableText {
        id: titleText
        objectName: "clashTitle"
        width: parent.width
        text: sheet.title
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(17)
        font.weight: Font.Bold
        color: Theme.textPrimary
        Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
    }
    ReadableText {
        objectName: "clashMessage"
        width: parent.width
        text: sheet.message
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSubdued
    }
    GradientButton {
        id: keepButton
        objectName: "clashKeep"
        width: parent.width
        text: qsTr("Keep editing")
        onClicked: sheet.visible = false
    }
    OutlineButton {
        objectName: "clashTheirs"
        width: parent.width
        text: qsTr("Open theirs")
        onClicked: sheet.choose(sheet.choices.theirs)
    }
    OutlineButton {
        objectName: "clashMine"
        width: parent.width
        visible: !!sheet.choices.mine
        text: qsTr("Save mine anyway")
        onClicked: sheet.choose(sheet.choices.mine)
    }
}
