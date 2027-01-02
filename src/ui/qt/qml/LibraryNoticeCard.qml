// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// What there is to say once about the lists that the window shares with the
// terminal program, at the top of Listen until dismissed (library_notices.h,
// which has the sentences). Seen for three seconds, or dismissed, none of it
// comes again at a later start. Why they are not shared is among it as long as
// that is so, at each start.
UiPanel {
    id: card
    objectName: "libraryNoticeCard"

    property QtObject source: typeof libraryNotices !== "undefined" ? libraryNotices : null
    // The same object with no type of its own: a test may hand in another.
    readonly property var list: source
    readonly property var notices: list ? list.notices : []
    // Whether all of it is on the screen, or its end, when it is higher than that; whoever scrolls it knows.
    property bool inView: true
    // Whether it can be read now. Three seconds of that are what counts as seen, and nothing else is.
    readonly property bool readable: visible && navigationAllowed && inView && Application.state === Qt.ApplicationActive
    property string announced: ""
    property int announcements: 0
    readonly property string speech: notices.join(" ")
    signal leftOutRequested

    visible: notices.length > 0
    height: visible ? body.implicitHeight + 2 * Theme.cardPadding : 0
    Accessible.role: Accessible.AlertMessage
    Accessible.name: !navigationAllowed || !visible ? "" : speech
    readonly property bool navigationAllowed: Navigation.allows(card)
    Accessible.ignored: !navigationAllowed || !visible

    // Read out once, and not while a sheet covers it.
    function announce() {
        if (!visible || !navigationAllowed || announced === speech)
            return;
        announced = speech;
        announcements++;
        if (typeof Accessible.announce === "function")
            Accessible.announce(speech);
    }
    Timer {
        id: announceLater
        interval: 0
        onTriggered: card.announce()
    }
    // The three seconds begin anew with each sentence that came or went.
    function count() {
        if (readable)
            seenLongEnough.restart();
        else
            seenLongEnough.stop();
    }
    onReadableChanged: count()
    onSpeechChanged: {
        announceLater.restart();
        count();
    }
    onVisibleChanged: announceLater.restart()
    onNavigationAllowedChanged: announceLater.restart()
    Component.onCompleted: {
        announceLater.restart();
        count();
    }

    Timer {
        id: seenLongEnough
        objectName: "libraryNoticeSeen"
        interval: 3000
        onTriggered: card.list.seen()
    }

    Column {
        id: body
        x: Theme.cardPadding
        y: Theme.cardPadding
        width: parent.width - 2 * Theme.cardPadding
        spacing: 16

        Column {
            width: parent.width
            spacing: 10
            Repeater {
                model: card.notices
                Text {
                    required property string modelData
                    objectName: "libraryNoticeText"
                    width: body.width
                    text: modelData
                    // A sentence can name a folder.
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(15)
                    color: Theme.textPrimary
                }
            }
        }
        Column {
            width: parent.width
            spacing: 8
            OutlineButton {
                objectName: "libraryNoticeLeftOut"
                visible: card.list ? card.list.leadsToLeftOut : false
                width: parent.width
                text: qsTr("What was left out")
                onClicked: card.leftOutRequested()
            }
            OutlineButton {
                objectName: "libraryNoticeDismiss"
                width: parent.width
                text: qsTr("Dismiss")
                onClicked: card.list.dismiss()
            }
        }
    }
}
