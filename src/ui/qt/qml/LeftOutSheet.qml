// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// What was lost of the lists that the programs share and what was left out of
// them, a row each, and below it what going on with what is here means
// (library_notices.h). Nothing is cleaned up until somebody goes on, and that
// accepts what was lost: all of it is here, whatever else is cut short.
//
// The lists can be read again while it is open. When the question is another
// one then, it is shown from the top and says so, and the button that accepts
// takes no press before all has stood for as long as on LibraryRestoreSheet.
ModalSheet {
    id: sheet
    objectName: "leftOutSheet"
    panelObjectName: "leftOutSheetPanel"
    accessibleName: qsTr("What was left out")

    property QtObject source: typeof libraryNotices !== "undefined" ? libraryNotices : null
    readonly property var list: source
    readonly property var lost: visible && list ? list.lost : []
    readonly property var rows: visible && list ? list.leftOut : []
    readonly property var question: visible && list ? list.question : []
    // A window can leave thousands of files where they are.
    readonly property int most: 50

    /** Opens it, with the focus on what changes nothing. */
    function show() {
        list.forgetRefusal();
        open();
        showAnew();
    }
    // The number of the question that is shown (library_notices.h).
    property int shown: -1
    readonly property int asked: visible && list ? list.asked : -1
    onAskedChanged: {
        if (!visible || asked === shown)
            return;
        showAnew();
        Qt.callLater(readOut);
    }
    function showAnew() {
        shown = asked;
        showFromTop(doneButton);
    }
    function readOut() {
        if (visible && refusalLine.text.length > 0)
            Navigation.announce(sheet, null, refusalLine.text);
    }

    // For a test: what was read out last, and how often something was.
    property string announced: ""
    property int announcements: 0

    // Whether what stands here has stood for long enough (a test can set another time), and a number for each time that it
    // changed: a press counts for what stood there as it began.
    property bool settled: false
    property int settlesAfter: Math.max(500, Application.styleHints.mouseDoubleClickInterval + 100)
    property int round: 0
    readonly property string standing: [visible, asked, refusalLine.text, width, height, askingColumn.y, goOnButton.y].join("|")
    onStandingChanged: {
        settled = false;
        round++;
        settling.restart();
    }
    Timer {
        id: settling
        interval: sheet.settlesAfter
        onTriggered: sheet.settled = true
    }

    ReadableText {
        objectName: "leftOutTitle"
        heading: true
        width: parent.width
        text: qsTr("What was left out")
        wrapMode: Text.Wrap
        color: Theme.textPrimary
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(20)
    }
    // What came of the last press, read first: the rest is as it is now.
    ReadableText {
        id: refusalLine
        objectName: "leftOutRefusal"
        width: parent.width
        visible: text.length > 0
        text: sheet.list ? sheet.list.refusal : ""
        wrapMode: Text.Wrap
        color: Theme.alert
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        Accessible.role: Accessible.AlertMessage
    }
    ReadableText {
        objectName: "leftOutNothing"
        width: parent.width
        visible: sheet.lost.length === 0 && sheet.rows.length === 0 && sheet.question.length === 0 && refusalLine.text.length === 0
        text: qsTr("Nothing is left out any more.")
        wrapMode: Text.Wrap
        color: Theme.textSecondary
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
    }
    Column {
        width: parent.width
        visible: sheet.lost.length > 0
        spacing: 10
        Repeater {
            model: sheet.lost
            ReadableText {
                required property string modelData
                objectName: "leftOutLost"
                width: parent.width
                text: modelData
                wrapMode: Text.Wrap
                color: Theme.textPrimary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
            }
        }
    }
    Column {
        width: parent.width
        visible: sheet.rows.length > 0
        spacing: 10
        Repeater {
            model: sheet.rows.slice(0, sheet.most)
            ReadableText {
                required property string modelData
                objectName: "leftOutRow"
                width: parent.width
                text: modelData
                wrapMode: Text.Wrap
                color: Theme.textPrimary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
            }
        }
        ReadableText {
            objectName: "leftOutMore"
            width: parent.width
            visible: sheet.rows.length > sheet.most
            text: qsTr("And %1 more.").arg(sheet.rows.length - sheet.most)
            wrapMode: Text.Wrap
            color: Theme.textSecondary
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
        }
    }
    Rectangle {
        width: parent.width
        height: 1
        visible: (sheet.lost.length > 0 || sheet.rows.length > 0) && sheet.question.length > 0
        color: Theme.divider
    }
    Column {
        id: askingColumn
        width: parent.width
        visible: sheet.question.length > 0
        spacing: 10
        ReadableText {
            objectName: "leftOutPaused"
            width: parent.width
            visible: text.length > 0
            text: sheet.visible && sheet.list ? sheet.list.paused : ""
            wrapMode: Text.Wrap
            color: Theme.textPrimary
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
        }
        Repeater {
            model: sheet.question
            ReadableText {
                required property string modelData
                objectName: "leftOutQuestion"
                width: parent.width
                text: modelData
                wrapMode: Text.Wrap
                color: Theme.textSecondary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
            }
        }
        OutlineButton {
            id: goOnButton
            objectName: "leftOutGoOn"
            width: parent.width
            text: qsTr("Go on with what is here")
            repeats: false
            pressKey: function () {
                return sheet.settled ? String(sheet.round) : "";
            }
            onClicked: {
                if (!sheet.settled)
                    return;
                sheet.list.goOn(sheet.shown);
                sheet.showFromTop(doneButton);
            }
        }
    }
    OutlineButton {
        id: doneButton
        objectName: "leftOutDone"
        width: parent.width
        text: qsTr("Done")
        onClicked: sheet.visible = false
    }
}
