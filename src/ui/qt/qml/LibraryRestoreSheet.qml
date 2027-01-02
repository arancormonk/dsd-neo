// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// A backup that is staged for the library which the programs share: what it adds, or what goes when it takes the place of
// everything, and while that is done. BackupFlow owns it, asks the model and says how it ended; `question` is the model's
// (backup.inspectFinished, backup.restoreFinished), and null while nobody knows what is here now.
//
// Whenever a question appears or changes, the focus is on what changes nothing. No button is taken before all of them have
// stood where they are for half a second, or for as long as a double click may take here: the second click of a pair, or a
// key that is held, answers nothing that was not read.
//
// A question is never shown again once it was left or refused: BackupFlow has a new one made, and until that is there the
// sheet says so, and can only be left.
ModalSheet {
    id: sheet

    objectName: "libraryRestoreSheet"

    // "add", "replace", or "working" while the model puts it in.
    property string page: "add"
    property bool replacing: false
    property bool asking: false
    // The question that comes after the work: "add" or "replace".
    property string returnsTo: "add"
    property var question: null
    // The backup's own counts and lines.
    property var summary: ({})
    // The session on screen plays a recording: its Stop says so, as the Monitor's does.
    property bool replaying: false
    // Why the last answer did not go through, or what became of the backup that was saved first.
    property string line: ""
    property bool lineProblem: true
    // For a test: what was read out last, and how often something was.
    property string announced: ""
    property int announcements: 0

    signal addRequested
    signal replaceRequested
    signal backUpRequested
    signal askRequested
    signal declined

    readonly property bool known: question !== null
    readonly property bool canAdd: known && !question.addText
    // One of the two could not be worked out, or the backup's own settings not be read.
    readonly property bool canAskAgain: !known || question.addText.length > 0 || question.replaceText.length > 0 || question.settingsUnread
    readonly property bool addsNothing: canAdd && total(question.adds) === 0
    readonly property string replaceObstacle: !known ? "" : question.settingsUnread ? qsTr("The backup's settings can't be read now. Try again, or choose the file again.") : question.replaceText ? question.replaceText : decoderHost.sessionActive ? qsTr("Stop listening first.") : ""
    readonly property string obstacleText: page !== "working" && replaceObstacle.length > 0 ? qsTr("Replacing everything: %1").arg(replaceObstacle) : ""

    accessibleName: title
    closesOnOutsideTap: false
    dismissHandler: function () {
        if (page === "replace")
            turnTo("add");
        else if (page === "add" || asking)
            declined();
    }

    readonly property string title: page === "working" ? (asking ? qsTr("Looking at your lists…") : replacing ? qsTr("Replacing…") : qsTr("Adding…")) : !known ? qsTr("Restore this backup") : page === "replace" ? qsTr("Replace everything?") : addsNothing ? qsTr("Nothing new to add") : qsTr("Add this backup?")
    readonly property string message: page === "working" ? (asking ? "" : qsTr("Keep DSD-neo open until this is done.")) : !known ? qsTr("Your lists could not be read just now. Try again.") : page === "replace" ? replaceText() : addText()

    // Whether what stands here has stood for long enough (a test can set another time), and a number for each time that it
    // changed.
    property bool settled: false
    property int settlesAfter: Math.max(500, Application.styleHints.mouseDoubleClickInterval + 100)
    property int round: 0
    function unsettle() {
        settled = false;
        round++;
        settling.restart();
    }
    Timer {
        id: settling
        interval: sheet.settlesAfter
        onTriggered: sheet.settled = true
    }

    // All that can move a button: what is written here, which buttons there are, and the room for them.
    readonly property string standing: [page, line, message, obstacleText, stopButton.visible, stopButton.text, askButton.visible, addButton.visible, replaceButton.visible, width, height, cancelButton.parent.height, stopButton.y, askButton.y, addButton.y, replaceButton.y, replaceNowButton.y, backUpButton.y, backButton.y, cancelButton.y].join("|")
    onStandingChanged: {
        if (visible)
            unsettle();
    }
    function focusSafely() {
        (page === "replace" ? backButton : cancelButton).forceActiveFocus();
    }

    // A new question (null: none could be made) with @p why over it: the one that the last was, unless that is not possible.
    function ask(next, why, problem) {
        question = next;
        turnTo(next !== null && !next.replaceText && returnsTo === "replace" ? "replace" : "add", why, problem);
    }

    // Shows @p next from its top, and has it read out.
    function turnTo(next, why, problem) {
        page = next;
        line = why || "";
        lineProblem = problem !== false;
        unsettle();
        if (!visible)
            open();
        showFromTop(next === "replace" ? backButton : next === "add" || asking ? cancelButton : workingLine);
        Navigation.announce(sheet, null, [line, title, message, obstacleText].filter(function (part) { return part.length > 0; }).join("\n"));
    }

    // What keeps everything from being replaced came or went while the question stands.
    onReplaceObstacleChanged: {
        if (!visible || page === "working" || !known)
            return;
        unsettle();
        // The button that had the keyboard can be gone, and another one be there for the next press.
        focusSafely();
        Navigation.announce(sheet, null, replaceObstacle.length > 0 ? qsTr("Replacing everything: %1").arg(replaceObstacle) : qsTr("Everything can be replaced now."));
    }

    // @p what: "add", "replace" or "ask", which goes on with the question that was there, with @p why over it meanwhile.
    function work(what, why, problem) {
        if (page !== "working" && known)
            returnsTo = page;
        replacing = what === "replace";
        asking = what === "ask";
        turnTo("working", why, problem);
    }

    function total(counts) {
        return (counts.systems || 0) + (counts.scanLists || 0) + (counts.profiles || 0) + (counts.files || 0);
    }

    // "12 systems, 2 scan lists, 1 decryption profile and 4 imported files"; "" for none.
    function countText(counts) {
        var parts = [];
        function add(n, one, many) {
            if (n > 0)
                parts.push(n === 1 ? one : many.arg(n));
        }
        add(counts.systems, qsTr("1 system"), qsTr("%1 systems"));
        add(counts.scanLists, qsTr("1 scan list"), qsTr("%1 scan lists"));
        add(counts.profiles, qsTr("1 decryption profile"), qsTr("%1 decryption profiles"));
        add(counts.files, qsTr("1 imported file"), qsTr("%1 imported files"));
        return Util.andList(parts);
    }

    function addText() {
        if (!canAdd)
            return question.addText;
        if (addsNothing)
            return [qsTr("There is nothing new to add.") + " " + qsTr("Replacing also brings back its settings.")].concat(notes(false)).join("\n\n");
        var text = [qsTr("This backup adds %1.").arg(countText(question.adds))];
        if (total(question.here) > 0)
            text.push((total(question.here) === 1 ? qsTr("%1 is here already.") : qsTr("%1 are here already.")).arg(countText(question.here)));
        if (question.versions === 1)
            text.push(qsTr("1 is another version of one you have; both stay."));
        else if (question.versions > 1)
            text.push(qsTr("%1 are other versions of ones you have; both stay.").arg(question.versions));
        text.push(qsTr("Your settings stay."));
        return [text.join(" ")].concat(notes(false)).join("\n\n");
    }

    function replaceText() {
        var goes = countText(question.goes);
        var text = goes.length ? qsTr("This removes %1, and takes the backup's settings, search ranges and avoided frequencies.").arg(goes) : qsTr("This takes the backup's settings, search ranges and avoided frequencies.");
        if (question.damaged)
            text += " " + qsTr("What can't be read here goes too.");
        text += " " + qsTr("Imported files stay.");
        return [text, qsTr("Call recordings are kept up to the backup's Storage limit; oldest recordings are removed first. Signal search detections are kept up to the backup's limits; a limit it does not have goes back to the newest 1,000, or to no age limit.")].concat(notes(true)).join("\n\n");
    }

    // What needs a hand afterwards, or is not in the backup. Of an addition only what comes in counts.
    function notes(replaces) {
        var lines = [];
        var replays = summary.recordingsToChoose || 0;
        var extra = summary.systemsWithExtraArgs || 0;
        if (!replaces && question.recordings >= 0)
            replays = question.recordings;
        else if (!replaces && replays > 0)
            replays = -1;
        if (!replaces && question.extras >= 0)
            extra = question.extras;
        else if (!replaces && extra > 0)
            extra = -1;
        if (replays < 0)
            lines.push(qsTr("Replay systems in it may need their recording chosen again."));
        else if (replays > 0)
            lines.push(replays === 1 ? qsTr("1 replay system will need its recording chosen again.") : qsTr("%1 replay systems will need their recording chosen again.").arg(replays));
        if (extra < 0)
            lines.push(qsTr("Systems in it may carry extra decoder options."));
        else if (extra > 0)
            lines.push(extra === 1 ? qsTr("1 system in it carries extra decoder options.") : qsTr("%1 systems in it carry extra decoder options.").arg(extra));
        if (replaces && summary.appExtraArgs === true)
            lines.push(qsTr("Its settings carry extra decoder options."));
        var out = lines.length ? [lines.join(" ")] : [];
        var cutOff = (replaces ? question.replaceCutOff : question.addCutOff) || [];
        if (cutOff.length)
            out.push(qsTr("These lists may not find a file that they name. Import them again together with that file:") + "\n" + Util.firstFew(cutOff));
        if ((summary.notIncluded || []).length)
            out.push(Util.notIncludedText(summary.notIncluded));
        return out;
    }

    // A press counts for what stood there as it began, and only once that was settled.
    function pressed() {
        return settled ? String(round) : "";
    }
    component Choice: OutlineButton {
        signal chosen
        width: parent.width
        repeats: false
        pressKey: sheet.pressed
        onClicked: {
            if (sheet.settled)
                chosen();
        }
    }

    Text {
        objectName: "libraryRestoreTitle"
        width: parent.width
        text: sheet.title
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(17)
        font.weight: Font.Bold
        color: Theme.textPrimary
    }
    ReadableText {
        objectName: "libraryRestoreLine"
        width: parent.width
        visible: text.length > 0
        text: sheet.line
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: sheet.lineProblem ? Theme.alert : Theme.textSecondary
        Accessible.role: !reachable ? Accessible.Pane : sheet.lineProblem ? Accessible.AlertMessage : Accessible.StaticText
    }
    ReadableText {
        id: workingLine
        objectName: "libraryRestoreMessage"
        width: parent.width
        visible: text.length > 0
        text: sheet.message
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSubdued
    }
    // Why everything cannot be replaced now, over the button that it is about.
    ReadableText {
        objectName: "libraryRestoreObstacle"
        width: parent.width
        visible: text.length > 0
        text: sheet.obstacleText
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSecondary
    }
    // The Monitor's own Stop is out of reach under the sheet. Never pressed for the user.
    OutlineButton {
        id: stopButton
        objectName: "libraryRestoreStop"
        width: parent.width
        visible: sheet.page !== "working" && decoderHost.sessionActive
        // 3 is DecoderHost.Stopping, as on the Monitor.
        text: decoderHost.sessionState === 3 ? qsTr("Stopping…") : sheet.replaying ? qsTr("Stop replay") : qsTr("Stop listening")
        // 1 is DecoderHost.Starting, as there.
        enabled: !decoderHost.transitioning || (decoderHost.sessionState === 1 && decoderHost.stopsWhileStarting === true)
        onVisibleChanged: {
            if (sheet.visible && sheet.page !== "working")
                sheet.focusSafely();
        }
        onClicked: decoderHost.stop()
    }
    Choice {
        id: askButton
        objectName: "libraryRestoreAsk"
        visible: sheet.page === "add" && sheet.canAskAgain
        text: qsTr("Try again")
        onChosen: sheet.askRequested()
    }
    GradientButton {
        id: addButton
        objectName: "libraryRestoreAdd"
        width: parent.width
        visible: sheet.page === "add" && sheet.canAdd && !sheet.addsNothing
        text: qsTr("Add")
        repeats: false
        pressKey: sheet.pressed
        onClicked: {
            if (sheet.settled)
                sheet.addRequested();
        }
    }
    Choice {
        id: replaceButton
        objectName: "libraryRestoreReplace"
        visible: sheet.page === "add" && sheet.known
        enabled: sheet.replaceObstacle.length === 0
        text: qsTr("Replace everything…")
        onChosen: sheet.turnTo("replace")
    }
    Choice {
        id: replaceNowButton
        objectName: "libraryRestoreReplaceNow"
        visible: sheet.page === "replace"
        enabled: sheet.replaceObstacle.length === 0
        text: qsTr("Replace")
        border.color: Theme.magenta
        onChosen: sheet.replaceRequested()
    }
    Choice {
        id: backUpButton
        objectName: "libraryRestoreBackUp"
        visible: sheet.page === "replace"
        text: qsTr("Back up first…")
        onChosen: sheet.backUpRequested()
    }
    Choice {
        id: backButton
        objectName: "libraryRestoreBack"
        visible: sheet.page === "replace"
        text: qsTr("Back")
        onChosen: sheet.turnTo("add")
    }
    Choice {
        id: cancelButton
        objectName: "libraryRestoreCancel"
        visible: sheet.page === "add" || (sheet.page === "working" && sheet.asking)
        text: sheet.addsNothing && sheet.page === "add" ? qsTr("Close") : qsTr("Cancel")
        onChosen: sheet.declined()
    }
}
