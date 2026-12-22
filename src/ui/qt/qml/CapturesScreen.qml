// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Window
import "Util.js" as Util

// Issue #940: the I/Q captures Record I/Q made on this phone, newest first:
// when each began, its centre, length, size and state. A capture is deleted
// from its row, both files at once, and never while it is recording or a
// Record attempt holds it. Nothing here deletes anything on its own.
Item {
    id: screen
    signal closed

    // The capture store (CaptureStore, "captures").
    property var store: null
    // What the open row menu and the delete confirmation are about.
    property var subject: null
    // The delete this screen asked for, 0 while none.
    property int removeRequest: 0
    property string notice: ""
    property bool noticeProblem: false
    // The last problem read out and how many have been, for tests.
    property string announced: ""
    property int announcements: 0

    // Read only while the screen shows: hidden, it builds no row.
    readonly property var rows: store && screen.visible ? store.captures || [] : []
    // The folders the rows shown are in, each once (shared storage, the app's own), in row order.
    readonly property var rowRoots: {
        var roots = [];
        for (var row of screen.rows) {
            var root = String(row.root || "");
            if (root.length > 0 && roots.indexOf(root) < 0)
                roots.push(root);
        }
        return roots;
    }
    readonly property bool listed: !!store && store.listed
    readonly property bool empty: rows.length === 0

    Keys.onEscapePressed: Navigation.back(screen.Window.window)
    Keys.onBackPressed: Navigation.back(screen.Window.window)
    onVisibleChanged: {
        if (!visible) {
            // Nothing asked here stays armed for a row the screen no longer shows.
            rowMenu.visible = false;
            confirmDelete.visible = false;
            subject = null;
            return;
        }
        notice = "";
        if (store)
            store.refresh();
        Qt.callLater(function () {
            if (screen.visible && Navigation.allows(screen))
                screen.forceActiveFocus();
        });
    }

    function stateText(row) {
        switch (row.state) {
        case "complete":
            return qsTr("Complete");
        case "recording":
            return qsTr("Recording");
        case "pending":
            return qsTr("Starting");
        case "ended":
            return qsTr("Ended early: finished when listening stops");
        case "interrupted":
            return qsTr("Interrupted: listening stopped before the file was finished");
        case "partial":
            return qsTr("Incomplete: one of its two files is missing");
        case "notStarted":
            return qsTr("Did not start: nothing was recorded");
        case "unchecked":
            return qsTr("Not checked: its description is too long to check here");
        default:
            return qsTr("Unreadable: its description is damaged");
        }
    }
    function rowTitle(row) {
        return row.startedMs > 0 ? Util.clockText(row.startedMs, savedSystems.localDay) : row.id;
    }
    // The capture under way reads its size from the live measure, which
    // moves without a new listing. A capture its session may still write is
    // not inspected: no centre or length is shown for it, rather than a guess,
    // until it is finished and read.
    function rowText(row) {
        var live = row.state === "recording" && !!store;
        var unread = live || row.state === "ended" || row.state === "pending";
        var parts = [];
        if (!unread && row.centerHz > 0)
            parts.push(Util.fmtMhz(row.centerHz));
        // At its limit as measured now, or as remembered (a later size that cannot be read changes nothing).
        var atLimit = live && (store.liveLimitReached === true || row.limitReached === true);
        if (!unread && row.durationMs > 0)
            parts.push(Util.playbackLengthText(row.durationMs));
        // A live size that cannot be read is unknown: none is shown, rather than the listed one.
        if (!live)
            parts.push(Util.iqSizeText(row.bytes));
        else if (store.liveBytes >= 0)
            parts.push(Util.iqSizeText(store.liveBytes));
        // Why recording ended: the limit first (it held its whole size before any later end), then the reason the
        // finished sidecar records, then the one the decoder gave in its session (kept for this run), else only that
        // it ended early.
        // A capture that held its limit and was then ended by its stream (a restart) is at its limit, not short.
        var heldLimit = row.state === "ended" && row.limitReached === true;
        if (row.limitReached === true && !atLimit && !heldLimit)
            parts.push(qsTr("limit reached"));
        else if (!heldLimit && !live && String(row.endReason || "").length > 0)
            parts.push(row.endReason === "rate_changed" ? qsTr("ended early: the receiver's sample rate changed")
                                                        : qsTr("ended early (%1)").arg(row.endReason));
        else if (!heldLimit && !live && String(row.endNotice || "").length > 0)
            parts.push(qsTr("ended early: %1").arg(row.endNotice));
        else if (!heldLimit && !live && row.endedEarly === true && row.state !== "ended")
            parts.push(qsTr("ended early"));
        parts.push(atLimit || heldLimit ? qsTr("Limit reached: listening goes on, the file is finished when it stops")
                   : live && store.liveStalled ? qsTr("No samples are being saved: the file stopped growing")
                   : screen.stateText(row));
        if ((row.captureDrops || 0) > 0)
            parts.push(qsTr("%1 not written").arg(Util.iqSizeText(row.captureDrops)));
        return parts.join(" · ");
    }
    function rowProblem(row) {
        var stalled = row.state === "recording" && !!store && store.liveStalled && store.liveLimitReached !== true
            && row.limitReached !== true;
        var heldLimit = row.state === "ended" && row.limitReached === true;
        var fine = !stalled && (row.state === "complete" || row.state === "recording" || row.state === "pending" || heldLimit);
        // Only the capture's own losses are shown: the input ring's counter is in samples and covers the whole stream.
        return !fine || (row.captureDrops || 0) > 0;
    }
    function usageText() {
        var n = store.captureCount;
        var count = n === 1 ? qsTr("1 capture") : qsTr("%1 captures").arg(Util.countText(n));
        var used = Util.iqSizeText(store.usedBytes) + " · " + count;
        return store.freeBytes >= 0 ? Util.fill(qsTr("%1 · %2 free"), [used, Util.iqSizeText(store.freeBytes)]) : used;
    }
    function say(text, problem) {
        notice = text;
        noticeProblem = problem;
        if (problem)
            Navigation.announce(screen, noticeText, text);
    }

    function openRow(row) {
        subject = row;
        rowMenu.title = screen.rowTitle(row);
        // One Delete at a time: the next waits for the last one's answer, so none is lost.
        var deleting = screen.removeRequest !== 0;
        rowMenu.actions = [{
            text: deleting && row.protected !== true ? qsTr("Delete (another delete is under way)")
                : row.protected !== true ? qsTr("Delete capture")
                : row.state === "recording" ? qsTr("Delete (recording now)")
                : row.state === "pending" ? qsTr("Delete (its start is under way)") : qsTr("Delete (stop listening first)"),
            key: "delete",
            destructive: true,
            objectName: "captureActionDelete",
            enabled: row.protected !== true && !deleting
        }];
        rowMenu.open();
    }
    function askDelete(row) {
        subject = row;
        confirmDelete.title = qsTr("Delete the capture from %1?").arg(screen.rowTitle(row));
        confirmDelete.message = qsTr("Both of its files, the samples and their description, are deleted from this phone. This can't be undone.");
        confirmDelete.confirmText = qsTr("Delete capture");
        confirmDelete.open();
    }
    function deleteConfirmed() {
        if (!subject || !store || removeRequest !== 0)
            return;
        say("", false);
        // The row's own root: a folder of that name in another root is never the one deleted.
        removeRequest = store.remove(subject.id, String(subject.root || ""));
        subject = null;
    }
    function removeFinished(id, result) {
        if (id !== removeRequest)
            return;
        removeRequest = 0;
        if (result.ok)
            say(qsTr("Capture deleted."), false);
        else if (result.error === "starting")
            say(qsTr("That capture's start is still under way. Delete it once listening has started or the start was refused."), true);
        else if (result.error === "protected")
            say(qsTr("That capture isn't finished, and listening is on: it may be the one being written. Stop listening, then delete it."), true);
        else if (result.error === "ambiguous")
            say(qsTr("That folder holds more than one capture's files, so it was left alone."), true);
        else if (result.error === "missing")
            say(qsTr("That capture is gone already."), false);
        else if (result.error === "other")
            say(qsTr("That capture's folder holds other files, so it was left alone."), true);
        else
            say(qsTr("The capture couldn't be deleted. Try again."), true);
    }

    Connections {
        target: screen.store
        ignoreUnknownSignals: true
        function onRemoveFinished(id, result) {
            screen.removeFinished(id, result);
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    Item {
        id: header
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        height: 46

        IconButton {
            id: back
            objectName: "capturesBack"
            icon: "back"
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            onClicked: screen.closed()
        }

        ReadableText {
            heading: true
            anchors.left: back.right
            anchors.leftMargin: 14
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("I/Q captures")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(22)
            font.weight: Font.Bold
            font.letterSpacing: -0.22
            color: Theme.textPrimary
            elide: Text.ElideRight
        }
    }

    PlexFlickable {
        id: scroll
        objectName: "capturesScroll"
        accessibleName: qsTr("I/Q captures")
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        contentHeight: content.height + 2 * Theme.screenPadding
        clip: true

        Column {
            id: content
            x: (parent.width - width) / 2
            y: Theme.screenPadding
            width: Math.min(Theme.formWidth, parent.width - 2 * Theme.screenPadding)
            spacing: Theme.gap

            LiveText {
                objectName: "capturesUsage"
                width: parent.width
                // The total moves with a capture under way: heard at the readings' pace, a new count at once.
                step: [screen.listed, !!screen.store ? screen.store.captureCount : 0].join("|")
                visible: !screen.empty || !screen.listed
                text: !screen.listed ? qsTr("Counting captures…") : screen.usageText()
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(12)
                color: Theme.textSubdued
                wrapMode: Text.Wrap
            }

            ReadableText {
                objectName: "capturesAway"
                width: parent.width
                visible: !!screen.store && screen.store.storageAway
                text: qsTr("Shared storage isn't available, so the captures on it aren't listed. New captures go to the app's own storage until it's back.")
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
                color: Theme.alert
                Accessible.role: Accessible.AlertMessage
            }

            ReadableText {
                id: noticeText
                objectName: "capturesNotice"
                width: parent.width
                visible: text.length > 0
                text: screen.notice
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
                color: screen.noticeProblem ? Theme.alert : Theme.textSecondary
                Accessible.role: !reachable ? Accessible.Pane : (screen.noticeProblem ? Accessible.AlertMessage : Accessible.StaticText)
            }

            UiPanel {
                objectName: "capturesList"
                width: parent.width
                visible: !screen.empty
                height: rowColumn.height

                Column {
                    id: rowColumn
                    width: parent.width

                    Repeater {
                        model: screen.rows
                        DisclosureRow {
                            id: captureRow
                            required property var modelData
                            required property int index
                            objectName: "captureRow" + index
                            title: screen.rowTitle(modelData)
                            subtitle: screen.rowText(modelData)
                            // A live row's size moves every second: its description keeps the readings' pace, and
                            // a new state, the limit or a stall is heard at once.
                            accessibleDescription: rowSpeech.spoken
                            SpeechPacer {
                                id: rowSpeech
                                shown: captureRow.navigationAllowed && captureRow.visible
                                step: [captureRow.modelData.id, captureRow.modelData.state,
                                       !!screen.store && screen.store.liveLimitReached === true,
                                       !!screen.store && screen.store.liveStalled === true].join("|")
                                read: function () {
                                    return captureRow.subtitle;
                                }
                            }
                            subtitleColor: screen.rowProblem(modelData) ? Theme.alert : Theme.textSubdued
                            showDivider: index + 1 < screen.rows.length
                            onTapped: screen.openRow(modelData)
                        }
                    }
                }
            }

            // Where the files are, and what they carry: a capture names the
            // receiver it came from (D4).
            ReadableText {
                objectName: "capturesWhere"
                width: parent.width
                visible: !screen.empty && screen.rowRoots.length > 0
                text: qsTr("Each capture is a folder with a .iq file and its .iq.json description, in %1. dsd-neo replays one with --iq-replay. The description names the receiver it came from, such as the dongle's serial or the rtl_tcp server.").arg(screen.rowRoots.join(qsTr(" and ")))
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(12)
                color: Theme.textSubdued
            }

            // First use, and after everything was deleted: say how captures get here.
            Column {
                objectName: "capturesEmpty"
                width: parent.width
                visible: screen.empty && screen.listed
                topPadding: 48
                spacing: 8

                ReadableText {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: qsTr("No I/Q captures yet")
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(16)
                    font.weight: Font.DemiBold
                    color: Theme.textSecondary
                    wrapMode: Text.Wrap
                }

                ReadableText {
                    objectName: "capturesEmptyDetail"
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: qsTr("On Listen, open a saved system's More menu and choose Start and record I/Q: it starts the system and saves its RTL-SDR, rtl_tcp or Airspy receiver's raw signal here until you stop listening, to replay later.")
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(13)
                    color: Theme.textSubdued
                    wrapMode: Text.Wrap
                }
            }
        }
    }

    ActionMenu {
        id: rowMenu
        objectName: "capturesRowMenu"
        onTriggered: function (index) {
            if (actions[index].key === "delete")
                screen.askDelete(screen.subject);
        }
    }

    ConfirmDialog {
        id: confirmDelete
        objectName: "capturesDeleteConfirm"
        destructive: true
        onConfirmed: screen.deleteConfirmed()
    }
}
