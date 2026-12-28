// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Window
import "Util.js" as Util

// Issue #940: the I/Q captures Record I/Q made on this phone, newest first:
// when each began, its centre, length, size and state. A complete capture is
// saved from its row as one ZIP of both files, or both files are shared with
// another app; any capture is deleted, both files at once. None of these runs
// while the capture is recording or a Record attempt holds it, and a capture
// being saved is not deleted. Nothing here deletes anything on its own.
//
// A save holds its pair from the selection to its end (the capture store), so
// the picker comes after the selection: a refused one says why without asking
// for a file, and a picker dismissed, or still out when the screen closes, lets
// the pair go again. The host's end lets it go otherwise (qt_ui.cpp).
Item {
    id: screen
    signal closed

    // The capture store (CaptureStore, "captures").
    property var store: null
    // The host that saves and shares (DecoderHost); its transfer is the one
    // call recordings use too, so one runs at a time across both.
    property var host: decoderHost
    // What the open row menu and the delete confirmation are about.
    property var subject: null
    // The delete this screen asked for, 0 while none.
    property int removeRequest: 0
    // The save this screen began, 0 while none: its result is this screen's to
    // show. Its selection, and where it is written once picked.
    property int saveSelection: 0
    property var saveSelectionMap: ({})
    property string saveReference: ""
    // The host took this screen's save: only then are its progress and Cancel
    // this screen's to show (the transfer is shared with call recordings).
    property bool saveStarted: false
    // A save that ended while the screen was hidden: said when it shows again,
    // and meanwhile on Settings' Manage I/Q captures row (Main).
    // Each kept in turn ({text, problem}), so none overwrites another;
    // Settings shows the latest.
    property var unseen: []
    readonly property string unseenNotice: unseen.length > 0 ? unseen[unseen.length - 1].text : ""
    readonly property bool unseenProblem: unseen.length > 0 && unseen[unseen.length - 1].problem === true
    // A notice to read out that could not be yet (its line not reachable:
    // the screen opening, a modal over it): read out once it is.
    property bool announcePending: false
    readonly property bool noticeReachable: visible && Navigation.allows(noticeText)
    onNoticeReachableChanged: {
        presentWhenSettled();
        announceWhenReachable();
    }
    // How many times the notice was set (say()), and whether kept results were
    // said this turn: an action started in that turn does not clear them.
    property int sayings: 0
    property bool presentedThisTurn: false
    // The notice holds results (a save's, a share's, a delete's end) that
    // later ones join, until the next action the user starts.
    property bool resultsOpen: false
    property bool presentScheduled: false
    // The share this screen asked for, 0 while none.
    property int shareSelection: 0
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
    readonly property bool saving: saveStarted && saveSelection > 0 && !!host && host.recordingTransferActive === true
    readonly property bool canSave: !!host && host.recordingExportSupported === true
    readonly property bool canShare: !!host && host.shareSupported === true

    Keys.onEscapePressed: Navigation.back(screen.Window.window)
    Keys.onBackPressed: Navigation.back(screen.Window.window)
    onVisibleChanged: {
        if (!visible) {
            // Nothing asked here stays armed for a row the screen no longer shows.
            rowMenu.visible = false;
            confirmDelete.visible = false;
            subject = null;
            // A picker still out ends with the screen, and its pair goes again. A
            // save already writing runs on.
            savePicker.cancel();
            // What was said goes with the screen; what lands while it is away
            // is kept (report()) and said when it can be read again.
            notice = "";
            resultsOpen = false;
            announcePending = false;
            return;
        }
        presentWhenSettled();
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
    // An action's own notice (a refusal, or "" as it starts): it ends the
    // results shown, but never replaces results said in the same turn. A
    // problem is read out, and so is a result that is the only place a fact
    // is given (@p readOut: where a Download-folder save went).
    function say(text, problem, readOut) {
        sayings += 1;
        var joined = presentedThisTurn && resultsOpen && notice.length > 0 && text.length > 0;
        show(joined ? notice + " " + text : text, joined ? noticeProblem || problem : problem, text, problem || readOut === true);
        resultsOpen = false;
    }
    // A result: it joins the results already shown, so two that end before
    // the next frame are both seen, and each is read out on its own.
    function sayResult(text, problem, readOut) {
        var joined = resultsOpen && notice.length > 0;
        show(joined ? notice + " " + text : text, joined ? noticeProblem || problem : problem, text, problem || readOut === true);
        resultsOpen = true;
    }
    function show(text, problem, spoken, readOut) {
        notice = text;
        noticeProblem = problem;
        announcePending = readOut && spoken.length > 0 && !Navigation.announce(screen, noticeText, spoken);
    }
    function announceWhenReachable() {
        if (announcePending && noticeReachable)
            announcePending = !Navigation.announce(screen, noticeText, notice);
    }
    // A save's end: on screen when it shows, else kept until it shows again.
    // A save's or a share's end: said when its notice can be read, else kept
    // with any other until it can (the screen hidden, or a menu over it).
    function report(text, problem, readOut) {
        if (noticeReachable && unseen.length === 0) {
            sayResult(text, problem, readOut);
            return;
        }
        unseen = unseen.concat([{text: text, problem: problem === true}]);
        presentWhenSettled();
    }
    // Kept results are said once the turn has settled: a menu hides before its
    // action runs, so a Save or Share chosen there has started (and any
    // confirmation or picker it opened is up) before the notice is checked
    // again. A notice that action set is said after them.
    function presentWhenSettled() {
        if (unseen.length === 0 || presentScheduled)
            return;
        presentScheduled = true;
        var since = sayings;
        Qt.callLater(function () {
            presentScheduled = false;
            presentUnseen(since);
        });
    }
    // Every result kept, oldest first, said and read out together once the
    // notice can be read; @p since: what say() counted when they were due.
    function presentUnseen(since) {
        if (unseen.length === 0 || !noticeReachable)
            return;
        var kept = unseen;
        unseen = [];
        var texts = kept.map(function (entry) {
            return entry.text;
        });
        var problem = kept.some(function (entry) {
            return entry.problem === true;
        });
        if (sayings !== since && notice.length > 0 && !resultsOpen) {
            // The action that came meanwhile said why: that comes after them.
            show(texts.join(" ") + " " + notice, problem || noticeProblem, texts.join(" "), true);
            resultsOpen = true;
        } else {
            sayResult(texts.join(" "), problem, true);
        }
        presentedThisTurn = true;
        Qt.callLater(function () {
            presentedThisTurn = false;
        });
    }
    // An action starting clears the last notice, but never results said in
    // the same turn.
    function clearNotice() {
        if (!presentedThisTurn)
            say("", false);
    }

    // @p row as the list shows it now (its root and folder name), or as it
    // was when it is no longer listed.
    function currentRow(row) {
        for (var i = 0; i < rows.length; i++) {
            if (rows[i].id === row.id && String(rows[i].root || "") === String(row.root || ""))
                return rows[i];
        }
        return row;
    }
    function deleteText(row, deleting) {
        if (row.protected === true)
            return row.state === "recording" ? qsTr("Delete (recording now)")
                : row.state === "pending" ? qsTr("Delete (its start is under way)") : qsTr("Delete (stop listening first)");
        if (row.transferring === true)
            return qsTr("Delete (saving now)");
        return deleting ? qsTr("Delete (another delete is under way)") : qsTr("Delete capture");
    }
    function openRow(row) {
        // The user acts again: what is shown has been seen, and the next result starts afresh.
        resultsOpen = false;
        subject = row;
        rowMenu.title = screen.rowTitle(row);
        // One Delete at a time: the next waits for the last one's answer, so none is lost.
        var deleting = screen.removeRequest !== 0;
        var actions = [];
        // Only a complete pair leaves the phone: one cut short or damaged is
        // offered for Delete alone.
        var complete = row.state === "complete";
        if (complete && canSave)
            actions.push({text: qsTr("Save as ZIP…"), key: "save", objectName: "captureActionSave", description: qsTr("One file holding both, to keep or copy to a computer"), enabled: row.protected !== true});
        if (complete && canShare)
            actions.push({text: qsTr("Share…"), key: "share", objectName: "captureActionShare", description: qsTr("Both files, to another app"), enabled: row.protected !== true});
        actions.push({
            text: screen.deleteText(row, deleting),
            key: "delete",
            destructive: true,
            objectName: "captureActionDelete",
            // Read while the menu is open: a save that ends, or a delete
            // answered, enables it in place (its label follows: rowMenu.label).
            enabled: function () {
                var now = screen.currentRow(row);
                return now.protected !== true && now.transferring !== true && screen.removeRequest === 0;
            }
        });
        rowMenu.actions = actions;
        rowMenu.open();
    }
    // Why the store would not select a capture (CaptureStore::selectForTransfer()).
    function selectRefusalText(error) {
        switch (error) {
        case "tooLarge":
            return screen.tooLargeText();
        case "protected":
            return qsTr("That capture is in use: a start is about to record into it.");
        case "changed":
            return qsTr("That capture changed since the list was read. Try again.");
        case "missing":
            return qsTr("That capture is gone already.");
        case "deleting":
            return qsTr("That capture is being deleted.");
        default:
            return qsTr("Only a complete capture can be saved or shared.");
        }
    }
    function tooLargeText() {
        return qsTr("This capture is 4 GiB or more, too large for one ZIP. Share its two files instead.");
    }
    // The ZIP is named for the capture's own files: dsdneo_<date>_<time>Z.zip.
    function zipName(selection) {
        var name = selection.names && selection.names.length > 0 ? selection.names[0] : "";
        return (name.length > 0 ? name.replace(/\.iq$/, "") : qsTr("I-Q capture")) + ".zip";
    }
    function beginSave(row) {
        // Any transfer running, this screen's or a call recording export: one
        // runs at a time, so the picker is not opened for a save that would be
        // refused.
        if (host && host.recordingTransferActive === true) {
            say(saving ? qsTr("A save is running. Save again when it finishes.") : qsTr("Another save or export is running. Try again when it finishes."), true);
            return;
        }
        // The picker is still asking for this screen's save.
        if (saveSelection > 0)
            return;
        var selection = store.selectForTransfer(row.root, row.id, true);
        if (!selection.selection) {
            say(screen.selectRefusalText(selection.error), true);
            return;
        }
        clearNotice();
        saveSelection = selection.selection;
        saveSelectionMap = selection;
        savePicker.suggestedName = screen.zipName(selection);
        savePicker.open();
    }
    function savePicked(reference) {
        if (saveSelection <= 0) {
            // Not wanted any more: nothing will write a Download-folder row.
            if (savePicker.savedToDownloads)
                host.discardPendingDownload(reference);
            return;
        }
        saveReference = reference;
        // Its end comes as captureTransferFinished() either way.
        saveStarted = host.saveCapture(saveSelectionMap, reference) === true;
    }
    function savePickCancelled() {
        if (saveSelection <= 0)
            return;
        store.releaseTransfer(saveSelection);
        saveSelection = 0;
    }
    // No picker could ask (issue #829): the pair goes again, and the reason shows.
    function savePickUnavailable(message) {
        if (saveSelection <= 0)
            return;
        savePickCancelled();
        say(message, true);
    }
    // DecoderHost::RecordingTransferResult for the save this screen began.
    function saveText(result, saved) {
        switch (result) {
        case 0:
            // The name goes in last, so a % in it is never read as a place marker.
            return saved.length > 0 ? qsTr("Saved the capture to Download/DSD-neo as %1.").arg(saved) : qsTr("Capture saved.");
        case 2:
            return qsTr("Save cancelled.");
        case 3:
            return qsTr("One of the capture's files is gone, so nothing was saved.");
        case 4:
            return qsTr("Another save or export is running. Try again when it finishes.");
        case 5:
            return qsTr("This device can't save captures as a ZIP.");
        case 6:
            return qsTr("The capture changed while it was saved, so nothing was kept. Save it again.");
        case 7:
            return screen.tooLargeText();
        case 8:
            return qsTr("The capture couldn't be saved, and the file you picked may be incomplete or gone.");
        default:
            return qsTr("The capture couldn't be saved. Try another location.");
        }
    }
    function saveFinished(selection, result) {
        if (selection !== saveSelection)
            return;
        // The Download folder's name for a save no picker took ("" otherwise).
        var saved = savePicker.savedToDownloads ? host.savedDocumentName(saveReference) : "";
        saveSelection = 0;
        saveReference = "";
        saveStarted = false;
        // Done and cancelled are no problem; a Download-folder name is read out,
        // as it is said nowhere else.
        report(screen.saveText(result, saved), result !== 0 && result !== 2, saved.length > 0);
    }
    function beginShare(row) {
        // One share at a time: the next waits for this one's offer to answer.
        if (shareSelection > 0) {
            say(qsTr("A share is still opening. Try again once it has."), true);
            return;
        }
        var selection = store.selectForTransfer(row.root, row.id, false);
        if (!selection.selection) {
            say(screen.selectRefusalText(selection.error), true);
            return;
        }
        clearNotice();
        shareSelection = selection.selection;
        host.shareCapture(selection, qsTr("I/Q capture %1").arg(screen.rowTitle(row)));
    }
    function shareFinished(selection, shared) {
        if (selection !== shareSelection)
            return;
        shareSelection = 0;
        // An offer the platform answers late may land with the screen closed.
        if (!shared)
            report(qsTr("The capture couldn't be shared. Try again, or save it as a ZIP."), true, false);
    }
    // A listing changed or removed the row the open menu or the delete
    // confirmation is about: both close, so nothing acts on a capture other
    // than the one they showed (CaptureStore::rowChanged).
    function rowChanged(root, id) {
        if (!subject || subject.id !== id || String(subject.root || "") !== String(root || ""))
            return;
        rowMenu.visible = false;
        confirmDelete.visible = false;
        subject = null;
    }
    function askDelete(row) {
        subject = row;
        confirmDelete.title = qsTr("Delete the capture from %1?").arg(screen.rowTitle(row));
        confirmDelete.message = Desktop.text(qsTr("Both of its files, the samples and their description, are deleted from this phone. This can't be undone."), qsTr("Both of its files, the samples and their description, are deleted from this computer. This can't be undone."));
        confirmDelete.confirmText = qsTr("Delete capture");
        confirmDelete.open();
    }
    function deleteConfirmed() {
        if (!subject || !store || removeRequest !== 0)
            return;
        clearNotice();
        // The row's own root: a folder of that name in another root is never the one deleted.
        removeRequest = store.remove(subject.id, String(subject.root || ""));
        subject = null;
    }
    function removeFinished(id, result) {
        if (id !== removeRequest)
            return;
        removeRequest = 0;
        if (result.ok)
            sayResult(qsTr("Capture deleted."), false);
        else if (result.error === "starting")
            sayResult(qsTr("That capture's start is still under way. Delete it once listening has started or the start was refused."), true);
        else if (result.error === "protected")
            sayResult(qsTr("That capture isn't finished, and listening is on: it may be the one being written. Stop listening, then delete it."), true);
        else if (result.error === "ambiguous")
            sayResult(qsTr("That folder holds more than one capture's files, so it was left alone."), true);
        else if (result.error === "busy")
            sayResult(qsTr("That capture is being saved or shared. Delete it once that ends."), true);
        else if (result.error === "missing")
            sayResult(qsTr("That capture is gone already."), false);
        else if (result.error === "other")
            sayResult(qsTr("That capture's folder holds other files, so it was left alone."), true);
        else
            sayResult(qsTr("The capture couldn't be deleted. Try again."), true);
    }

    Connections {
        target: screen.store
        ignoreUnknownSignals: true
        function onRemoveFinished(id, result) {
            screen.removeFinished(id, result);
        }
        function onRowChanged(root, id) {
            screen.rowChanged(root, id);
        }
    }

    Connections {
        target: screen.host
        ignoreUnknownSignals: true
        function onCaptureTransferFinished(selection, result) {
            screen.saveFinished(selection, result);
        }
        function onCaptureShareFinished(selection, shared) {
            screen.shareFinished(selection, shared);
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

    // The save running and what the screen last said stay above the list,
    // whatever it is scrolled to: a save of an older capture shows both. In a
    // short window, or with large text, they take at most half the room below
    // the header and scroll there on their own, so neither they nor the list
    // goes out of reach.
    PlexFlickable {
        id: pinned
        objectName: "capturesPinned"
        accessibleName: qsTr("Save progress and notices")
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        height: Math.min(pinnedColumn.height, Math.max(0, Math.floor((screen.height - header.height - 2 * Theme.screenPadding) / 2)))
        contentHeight: pinnedColumn.height
        interactive: contentHeight > height
        clip: true

        Column {
            id: pinnedColumn
            x: (parent.width - width) / 2
            width: Math.min(Theme.formWidth, pinned.width - 2 * Theme.screenPadding)
            topPadding: progressPanel.visible || noticeText.visible ? Theme.screenPadding : 0
            spacing: Theme.gap

            // The save running, with its progress and a way out.
            UiPanel {
                id: progressPanel
                objectName: "capturesSaveProgress"
                width: parent.width
                visible: screen.saving
                height: progressColumn.height + 2 * Theme.cardPadding

                Column {
                    id: progressColumn
                    x: Theme.cardPadding
                    y: Theme.cardPadding
                    width: parent.width - 2 * Theme.cardPadding
                    spacing: 10

                    LiveText {
                        objectName: "capturesSaveText"
                        step: String(screen.saving)
                        width: parent.width
                        text: screen.host && screen.host.recordingTransferTotalBytes > 0 ? Util.fill(qsTr("Saving… %1 of %2"), [Util.iqSizeText(screen.host.recordingTransferBytes), Util.iqSizeText(screen.host.recordingTransferTotalBytes)]) : qsTr("Saving…")
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(15)
                        font.weight: Font.DemiBold
                        color: Theme.textPrimary
                    }

                    Rectangle {
                        id: saveProgressBar
                        width: parent.width
                        height: 4
                        radius: 2
                        color: Theme.toggleOffTrack
                        Accessible.role: Accessible.ProgressBar
                        Accessible.name: !navigationAllowed || !visible ? "" : qsTr("Save progress")
                        // Gate first: see OutlineButton. The row menu can open
                        // over a running save.
                        readonly property bool navigationAllowed: Navigation.allows(saveProgressBar)
                        Accessible.ignored: !navigationAllowed || !visible
                        // Read when asked (Android polls it); a plain Item's value raises no
                        // ValueChanged, so it stays live (issue #782).
                        readonly property real value: screen.host ? screen.host.recordingTransferBytes : 0
                        readonly property real minimumValue: 0
                        readonly property real maximumValue: screen.host ? Math.max(0, screen.host.recordingTransferTotalBytes) : 0

                        Rectangle {
                            width: saveProgressBar.maximumValue > 0 ? parent.width * Math.min(1, saveProgressBar.value / saveProgressBar.maximumValue) : 0
                            height: parent.height
                            radius: 2
                            color: Theme.cyan
                        }
                    }

                    OutlineButton {
                        objectName: "capturesCancelSave"
                        width: parent.width
                        text: qsTr("Cancel save")
                        onClicked: screen.host.cancelRecordingTransfer()
                    }
                }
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
        }
    }

    PlexFlickable {
        id: scroll
        objectName: "capturesScroll"
        accessibleName: qsTr("I/Q captures")
        anchors.top: pinned.bottom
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
            // receiver it came from, and Save and Share keep that (D4).
            ReadableText {
                objectName: "capturesWhere"
                width: parent.width
                visible: !screen.empty && screen.rowRoots.length > 0
                text: qsTr("Each capture is a folder with a .iq file and its .iq.json description, in %1. dsd-neo replays one with --iq-replay. A saved or shared capture keeps that description, which names the receiver it came from: the dongle's serial number, or the rtl_tcp server's host and port.").arg(screen.rowRoots.join(qsTr(" and ")))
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
        // The Delete row's label follows the row's state while the menu is open.
        label: function (key) {
            return key === "delete" && screen.subject ? screen.deleteText(screen.currentRow(screen.subject), screen.removeRequest !== 0) : "";
        }
        onTriggered: function (index) {
            var key = actions[index].key;
            if (key === "save")
                screen.beginSave(screen.subject);
            else if (key === "share")
                screen.beginShare(screen.subject);
            else if (key === "delete")
                screen.askDelete(screen.subject);
        }
    }

    ConfirmDialog {
        id: confirmDelete
        objectName: "capturesDeleteConfirm"
        destructive: true
        onConfirmed: screen.deleteConfirmed()
    }

    DocumentPicker {
        id: savePicker
        objectName: "capturesSavePicker"
        mode: "save"
        mimeType: "application/zip"
        nameFilters: [qsTr("Zip archive") + " (*.zip)"]
        defaultSuffix: "zip"
        onAccepted: function (reference, displayName) {
            screen.savePicked(reference);
        }
        onRejected: screen.savePickCancelled()
        onUnavailable: function (reason, message) {
            screen.savePickUnavailable(message);
        }
    }
}
