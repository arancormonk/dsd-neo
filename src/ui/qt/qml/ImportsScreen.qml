// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Window
import "Util.js" as Util

// The imported-files library: every channel map, talkgroup list, key file,
// P25 band plan and radio ID list copied into app storage, with import/update/remove
// flows. The wizard's pickers reference the same library, so a file imported
// here serves any saved system.
Item {
    id: screen
    Keys.onEscapePressed: Navigation.back(screen.Window.window)
    Keys.onBackPressed: Navigation.back(screen.Window.window)
    Component.onCompleted: importedFiles.watch(screen, visible)
    onVisibleChanged: {
        importedFiles.watch(screen, visible);
        if (visible) {
            Qt.callLater(function () {
                if (screen.visible && Navigation.allows(screen) && !Navigation.contains(screen, screen.Window.window.activeFocusItem))
                    screen.forceActiveFocus();
            });
            return;
        }
        // #832, #829: the screen is kept while closed, and every way off it
        // (Back clears importsOpen in Main directly) ends a pick still out, so
        // it never lands later. An import still copying is cancelled, and what
        // it answers is not this visit's to report.
        generation++;
        dropQuestion();
        applied = null;
        csvImport.cancel();
    }

    signal closed
    // Asks Main.qml to push the RadioReference screen over this one.
    signal openRadioReference

    // CSV import routing: a row index means "update that row in place";
    // -1 means a new import of the kind the Import file sheet holds.
    property int pendingRow: -1
    property alias pendingType: kindPicker.kind
    property alias pendingKeyHex: kindPicker.keyHex
    // #831: work that outlives this screen's sheets, which Main waits for
    // before it hands over a file another app opened.
    readonly property bool importActive: csvImport.active
    readonly property bool mapApplyActive: mapApply.pending
    // #832: which visit an import belongs to; every close takes the next.
    property int generation: 0
    // Row the action sheet is open on.
    property int actionRow: -1
    // Shared files: what the sheets are about, as it was when its row was
    // pressed. Another program can put rows in above it, or another file in
    // its place, so its number says nothing later.
    property var chosen: ({})
    // Shared files: the question or removal that is under way, 0 for none, the file it is about, and whether the user
    // has agreed to it: no other removal begins until what came of it was shown.
    property int removal: 0
    property var removalFile: ({})
    property bool removing: false
    // Its answer until it is shown, which only the screen in front does: null for none.
    property var removalAnswer: null
    readonly property bool inFront: visible && Navigation.allows(screen)
    // After whoever closed what was in front has said what came of that.
    onInFrontChanged: Qt.callLater(screen.showRemovalAnswer)
    // Shared files: what is to be sent to the running session once the file is protected for it, one at a time; 0 for
    // none. Without a file nothing is sent when that is through.
    property int applying: 0
    property var applied: null
    // Shared files: those that were updated while the session started, which can have read them before: the kind of
    // each, and what was said of the update.
    property var owed: ({})
    // Transient outcome line under the header; magenta when it reports a problem.
    property string notice: ""
    property bool noticeIsProblem: false
    // The last import problem read out and how many have been, for tests.
    property string announced: ""
    property int announcements: 0

    function nounFor(type, count) {
        if (type === "trunkTargets")
            return count === 1 ? qsTr("target") : qsTr("targets");
        if (type === "chan")
            return count === 1 ? qsTr("channel") : qsTr("channels");
        if (type === "group")
            return count === 1 ? qsTr("talkgroup") : qsTr("talkgroups");
        if (type === "p25Bandplan")
            return count === 1 ? qsTr("identifier") : qsTr("identifiers");
        if (type === "dmrTgKeys")
            return count === 1 ? qsTr("mapping") : qsTr("mappings");
        if (type === "src")
            return count === 1 ? qsTr("radio ID") : qsTr("radio IDs");
        return count === 1 ? qsTr("key") : qsTr("keys");
    }

    // A question that nobody has seen yet ends when something else is begun. What was agreed to goes on, and is
    // answered.
    function dropQuestion() {
        if (removing)
            return;
        removal = 0;
        removalAnswer = null;
    }
    function choose(row) {
        dropQuestion();
        chosen = importedFiles.get(row);
        actionRow = row;
    }
    // The file the sheets are about, as importedFiles.get() gives it.
    function chosenFile() {
        return importedFiles.shared ? chosen : importedFiles.get(actionRow);
    }
    // Before something is done to it: whether it is another file by now, or
    // gone, which is said then, with its sheet closed: nothing behind a sheet
    // is read out. Else actionRow is its row as it is now.
    function chosenIsAnother() {
        if (!importedFiles.shared)
            return false;
        var row = importedFiles.rowStill(chosen.path || "", chosen.mark || "");
        if (row < 0) {
            actionSheet.visible = false;
            notice = importedFiles.changedText;
            noticeIsProblem = true;
            announceProblem();
            return true;
        }
        actionRow = row;
        return false;
    }

    // Issue #748: a talkgroup list with no rows at all (a header only) is a
    // list emptied on purpose, which the decoder takes as it does at startup.
    // Rows that are there but none usable mean a wrong file, and so does any
    // other kind of file with no rows.
    function emptyList(type, accepted, skipped) {
        return type === "group" && accepted === 0 && skipped === 0;
    }

    // Whether a finished import or refresh holds a file the decoder takes.
    function usable(result) {
        return result.ok && (result.error !== "empty" || screen.emptyList(result.type, result.accepted, result.skipped || 0));
    }

    function summaryFor(type, accepted, skipped, importedAt) {
        if (emptyList(type, accepted, skipped))
            return [qsTr("Empty list"), Qt.formatDateTime(new Date(importedAt * 1000), "MMM d")].join(" · ");
        if (accepted === 0)
            return qsTr("No usable rows — check the file format");
        var parts = [accepted < 0 ? qsTr("Rows not counted") : accepted + " " + nounFor(type, accepted)];
        if (skipped > 0)
            parts.push(skipped === 1 ? qsTr("1 row skipped") : qsTr("%1 rows skipped").arg(skipped));
        parts.push(Qt.formatDateTime(new Date(importedAt * 1000), "MMM d"));
        return parts.join(" · ");
    }

    function resultNotice(verb, result) {
        if (!result.ok) {
            screen.notice = Util.importMessage(result, "csv");
            screen.noticeIsProblem = true;
            return;
        }
        if (screen.emptyList(result.type, result.accepted, result.skipped || 0)) {
            screen.notice = qsTr("%1 · empty list").arg(verb);
            screen.noticeIsProblem = false;
            return;
        }
        if (result.error === "empty") {
            screen.notice = qsTr("%1 — no usable rows. Check the file format, then update it.").arg(verb);
            screen.noticeIsProblem = true;
            return;
        }
        // The model already knew the kind when it built this result; reverse-
        // looking it up by path would scan the library twice and quietly name a
        // channel map "keys" if the lookup missed.
        screen.notice = verb + " · " + result.accepted + " " + screen.nounFor(result.type, result.accepted);
        screen.noticeIsProblem = false;
    }

    // Issue #748: a talkgroup list or channel map just replaced in place may be
    // the file the running session uses, and the session would otherwise keep
    // the old table (and write it back over the new file at the next in-app
    // edit). Only the decoder knows which file it uses now: a manual Apply, a
    // restart or a scan row can each change it after the saved system this
    // session started from. So it is asked whenever a session runs, and it
    // reloads the file only if the file is its own. Call after resultNotice().
    function reloadIfInUse(verb, result, told) {
        if (result.type !== "group" && result.type !== "chan")
            return;
        if (importedFiles.shared && decoderHost.sessionState === 1) {
            screen.owed = Object.assign({}, screen.owed, {
                [result.path]: {
                    type: result.type,
                    notice: told === false ? "" : screen.notice
                }
            });
            return;
        }
        if (!decoderHost.running)
            return;
        var sent = result.type === "chan" ? commands.reloadChannelMap(result.path) : commands.reloadGroupList(result.path);
        if (told === false)
            return;
        screen.notice = sent ? qsTr("%1 · sent to the running session").arg(screen.notice) : qsTr("%1, but the decoder is not accepting commands").arg(verb);
        screen.noticeIsProblem = !sent;
    }

    // A refresh is asynchronous — it re-fetches the whole system first — so the
    // outcome arrives here rather than from the tap that asked for it.
    Connections {
        // Null unless this is the live model. The QML suite registers
        // `radioReference` as a plain map of readings, which has no signals to
        // connect to and would warn on every fixture update. Aliased to a local
        // first: the fixture-completeness check reads a dotted access as a
        // reading it must carry, and this is a method.
        target: {
            var rr = radioReference;
            return (typeof rr.refreshRow === "function") ? rr : null;
        }

        function onRefreshFinished(row, result) {
            if (!result.ok) {
                // The model knows why — the site is gone, the credentials are
                // missing, another request retired this one. resultNotice()'s
                // generic "Could not read that file" would name the wrong cause.
                // What became of a shared file is in its own answer: another request can have been made since.
                var why = importedFiles.shared && result.detail ? result.detail : radioReference.errorText;
                screen.notice = why.length > 0 ? why : qsTr("That file could not be refreshed");
                screen.noticeIsProblem = true;
                return;
            }
            screen.resultNotice(qsTr("Refreshed"), result);
            // A reload, never an import: the decoder takes it only for the file
            // it uses, so another system's channel map cannot retune the session
            // onto frequencies it never asked for.
            if (screen.usable(result))
                screen.reloadIfInUse(qsTr("Refreshed"), result);
        }
    }

    // Shared files that cannot be read are said as they happen, once until they can.
    Connections {
        target: importedFiles
        function onReadStateChanged() {
            if (screen.visible && importedFiles.readError.length > 0)
                Navigation.announce(screen, noticeLine, importedFiles.readError);
        }
    }

    // Shared files: one that was updated while the session started is read again once it runs, if it is the session's.
    Connections {
        target: importedFiles.shared ? decoderHost : null
        function onSessionStateChanged() {
            if (decoderHost.sessionState === 1)
                return;
            var later = screen.owed;
            screen.owed = {};
            for (var path in decoderHost.sessionState === 2 ? later : {}) {
                var notice = later[path].notice;
                screen.reloadIfInUse(qsTr("Updated"), {path: path, type: later[path].type}, notice.length > 0 && notice === screen.notice);
            }
        }
    }

    // Shared files: the file is protected for the session while this runs, so the command that names it waits for
    // nobody.
    Connections {
        target: importedFiles
        function onSessionFileHeld(id, refusal) {
            if (id !== screen.applying)
                return;
            screen.applying = 0;
            if (screen.applied === null)
                return;
            if (refusal.length === 0) {
                screen.applyToSession(screen.applied);
                return;
            }
            screen.notice = refusal;
            screen.noticeIsProblem = true;
            screen.announceProblem();
        }
    }
    function applyToSession(entry) {
        if (entry.type === "dmrTgKeys") {
            var context = commands.decryptionContext("", metrics.keyEpoch || "0");
            mapApply.begin(commands.applyDmrKeyMap(entry.path, 0, context), context);
            screen.notice = mapApply.message;
            return;
        }
        var sent = entry.type === "chan" ? commands.importChannelMap(entry.path) : entry.type === "group" ? commands.importGroupList(entry.path) : entry.type === "p25Bandplan" ? commands.importP25Bandplan(entry.path) : entry.type === "src" ? commands.importSrcList(entry.path) : commands.importKeys(entry.path, entry.type === "keysHex");
        screen.notice = sent ? qsTr("Sent to decoder") : qsTr("The decoder is not accepting commands");
        screen.noticeIsProblem = !sent;
    }

    // Shared files: who names the file is for another program to change too, so
    // it is asked beside the interface, and again when the removal finds
    // others than the question named.
    Connections {
        target: importedFiles
        function onRemovalAnswered(id, answer) {
            if (id !== screen.removal)
                return;
            screen.removalAnswer = answer;
            screen.showRemovalAnswer();
        }
    }
    function showRemovalAnswer() {
        if (removalAnswer === null || !inFront)
            return;
        var answer = removalAnswer;
        removalAnswer = null;
        removal = 0;
        removing = false;
        if (answer.state === "ask") {
            removeSheet.question = answer;
            removeSheet.visible = true;
            return;
        }
        var removed = answer.state === "removed";
        // The notice was empty when this began: what it says now came meanwhile, and stays.
        noticeIsProblem = !removed || (notice.length > 0 && noticeIsProblem);
        notice = [notice, removed ? qsTr("Removed") : answer.message].filter(function (line) {
            return line.length > 0;
        }).join("\n");
        if (removed && chosen.path === removalFile.path)
            actionRow = -1;
        announceProblem();
    }

    // An update names its row by the stored path, taken when the pick is
    // asked for: rows can move while the picker is up or the copy runs
    // (another import, a removal), and the path stays the row's. A row with
    // no path is refused by the flow, never imported as a new file.
    function importContext() {
        return {
            replacing: pendingRow >= 0,
            replacePath: pendingRow < 0 ? "" : (importedFiles.shared ? chosen.path : importedFiles.get(pendingRow).path) || "",
            replaceMark: pendingRow >= 0 && importedFiles.shared ? chosen.mark || "" : "",
            generation: generation
        };
    }
    function importPickedFile() {
        var type = pendingRow < 0 ? kindPicker.type : importedFiles.shared ? chosen.type : importedFiles.get(pendingRow).type;
        csvImport.pick(type, importContext());
    }
    // #831: a new import of a file another app opened, its kind already
    // chosen. False while the screen is hidden, since hiding it cancels the
    // import, and while another import runs, which begin() would replace.
    function importIncoming(ref, name, type) {
        if (!screen.visible || csvImport.active)
            return false;
        screen.notice = "";
        dropQuestion();
        pendingRow = -1;
        return csvImport.begin(ref, name, type, importContext());
    }

    CsvImportFlow {
        id: csvImport
        objectName: "importsCsvImport"
        overlayParent: screen
        onFinished: function (result, context) {
            var updated = context.replacing === true;
            if (context.generation !== screen.generation) {
                // A shared file can have gone in just before the cancel: the
                // session that uses it is told all the same, the user is not.
                if (importedFiles.shared && updated && screen.usable(result))
                    screen.reloadIfInUse(qsTr("Updated"), result, false);
                return;
            }
            screen.pendingRow = -1;
            screen.notice = "";
            screen.noticeIsProblem = false;
            if (result.error === "cancelled")
                return;
            screen.resultNotice(updated ? qsTr("Updated") : qsTr("Imported"), result);
            // A new import lands at a new path no session uses yet.
            if (updated && screen.usable(result))
                screen.reloadIfInUse(qsTr("Updated"), result);
            if (result.sitesKept === true)
                screen.addSitesKept();
            screen.announceProblem();
        }
    }
    // The systems naming an updated RadioReference file let go of its site
    // once the file is there; these could not be saved. The update stands, so
    // the line says what is left to do, under a problem it already reports.
    function addSitesKept() {
        var kept = qsTr("The file was updated, but the systems that use it could not be saved. Any that still show a RadioReference site keep it until you change their frequency or files, or add them again.");
        notice = noticeIsProblem ? notice + "\n" + kept : kept;
        noticeIsProblem = true;
    }
    // An import that went wrong is read out once, each time it happens.
    function announceProblem() {
        if (noticeIsProblem)
            Navigation.announce(screen, noticeLine, notice);
    }
    DecryptionApplyFlow {
        id: mapApply
        objectName: "importsMapApply"
        onCompleted: function (success) {
            screen.notice = message;
            screen.noticeIsProblem = !success;
        }
    }
    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    // Header: back chevron, title, count. At large text on a narrow phone the
    // title wraps inside the header, which grows to hold it, and the chevron
    // stays level with its first line (#830).
    Item {
        id: header

        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        height: Math.max(46, title.height)
        readonly property real firstLineCentre: title.lineCount > 1 ? title.height / title.lineCount / 2 : height / 2

        IconButton {
            id: back
            icon: "back"
            anchors.left: parent.left
            y: header.firstLineCentre - height / 2
            onClicked: screen.closed()
        }

        ReadableText {
            id: title
            objectName: "importsTitle"
            heading: true
            x: back.width + 14
            y: lineCount > 1 ? 0 : (header.height - height) / 2
            width: parent.width - x
            text: qsTr("Imported files")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(22)
            font.weight: Font.Bold
            font.letterSpacing: -0.22
            color: Theme.textPrimary
            wrapMode: Text.Wrap
        }
    }

    MicroLabel {
        id: countLabel
        objectName: "importsCount"
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.topMargin: 6
        anchors.leftMargin: Theme.screenPadding
        // Files that the terminal program has too are not known until they were read once, nor is an old "0" a count.
        visible: importedFiles.listed && (importedFiles.count > 0 || importedFiles.readError.length === 0)
        text: importedFiles.count === 1 ? qsTr("1 file") : qsTr("%1 files").arg(importedFiles.count)
    }

    ReadableText {
        id: noticeLine
        objectName: "importsNotice"

        // What came of the last action, and why the list is the one of before.
        readonly property bool problem: screen.noticeIsProblem || importedFiles.readError.length > 0

        anchors.top: countLabel.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.topMargin: 8
        anchors.leftMargin: Theme.screenPadding
        anchors.rightMargin: Theme.screenPadding
        visible: text.length > 0
        text: [screen.notice, screen.notice === importedFiles.listNote ? "" : importedFiles.listNote].filter(function (line) {
            return line.length > 0;
        }).join("\n")
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: problem ? Theme.magenta : Theme.textSubdued
        wrapMode: Text.Wrap
        Accessible.role: !reachable ? Accessible.Pane : (problem ? Accessible.AlertMessage : Accessible.StaticText)
    }

    ListView {
        id: fileList
        Component.onCompleted: Desktop.scrollBar(fileList, true)

        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
        objectName: "importedFilesList"

        anchors.top: noticeLine.visible ? noticeLine.bottom : countLabel.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: radioReferenceButton.visible ? radioReferenceButton.top : importButton.top
        anchors.topMargin: 14
        anchors.bottomMargin: 14
        // The screen padding is the view's, not the delegate's: a vertical
        // ListView writes each item's x itself on every layout pass, so an x
        // declared in the delegate is overwritten with 0 and the cards end up
        // flush against the left edge with the whole inset piled on the right.
        anchors.leftMargin: Theme.screenPadding
        anchors.rightMargin: Theme.screenPadding
        clip: true
        model: importedFiles
        spacing: Theme.gap

        delegate: UiPanel {
            id: fileRow

            required property int index
            required property string name
            required property string path
            required property string type
            required property int accepted
            required property int skipped
            required property var importedAt
            // A shared file whose record cannot be read: nobody knows what it is.
            required property bool unreadable

            width: ListView.view.width
            height: rowColumn.height + 2 * Theme.cardPadding

            // #830: the card is the button that opens its file's actions, for a
            // screen reader's double tap and for Return, keypad Enter and Space
            // as for a tap, each through activate(). Its name and description
            // carry the file's name, kind and summary, which read nothing on
            // their own, so nothing is said twice.
            // The gate read first: see OutlineButton.
            readonly property bool inTree: Navigation.allows(fileRow) && visible
            // Held while focused: see OutlineButton.
            // The keyboard lands on the node (Tab, a sheet's focus return): a
            // focus given to the card itself is passed on to it.
            onActiveFocusChanged: {
                if (activeFocus)
                    cardNode.forceActiveFocus();
            }
            // The card's node is a child that fills it, never the card: the
            // view writes Accessible.ignored on each delegate's root as it lays
            // it out (issue #800, F1), and a card that was its own node came
            // back into the tree, a press, under the screen pushed over it.
            readonly property Item node: cardNode
            // The root gates itself too (a cover with no re-layout leaves
            // nothing of it; re-laid, it is a bare node offering nothing).
            Accessible.ignored: !inTree
            function activate() {
                if (!visible || !Navigation.allows(fileRow))
                    return;
                screen.choose(fileRow.index);
                actionSheet.visible = true;
            }
            Keys.onPressed: function (event) {
                if (Navigation.activationPress(event, Window.activeFocusItem))
                    activate();
            }
            Keys.onReleased: function (event) {
                Navigation.activationRelease(event);
            }
            Item {
                id: cardNode
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: Navigation.allows(cardNode) && cardNode.visible
                objectName: "importedFileNode"
                // Sized by binding, not anchors: a row the view builds is measured at once.
                width: fileRow.width
                height: fileRow.height
                Accessible.role: Accessible.Button
                // No name while out of the tree, as ReadableText: a refresh that
                // lands while the screen is covered renames nothing.
                Accessible.name: fileRow.inTree ? fileRow.name : ""
                // The kind badge's words first.
                Accessible.description: !fileRow.inTree ? "" : fileRow.unreadable ? summaryLine.text : badge.label + " · " + summaryLine.text
                Accessible.focusable: fileRow.inTree
                Accessible.ignored: !fileRow.inTree
                Accessible.onPressAction: fileRow.activate()
                // The card's Tab stop, held while focused (see OutlineButton);
                // keys reach the card from here.
                activeFocusOnTab: fileRow.inTree || activeFocus
                // Rows of shared files come in above it by themselves, and the
                // view then hands the keyboard to its current item.
                onActiveFocusChanged: {
                    if (activeFocus && importedFiles.shared)
                        fileList.currentIndex = fileRow.index;
                }
                // On the card's own edge: the list clips, and a ring drawn outside
                // the card lost its top and sides there.
                FocusFrame {
                    anchors.margins: 0
                    radius: Theme.radiusPanel
                }

                // The card's text inside its node: the node's words are its lines'.
                Column {
                    id: rowColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Theme.cardPadding
                    spacing: 5

                    Item {
                        width: parent.width
                        height: Math.max(fileName.implicitHeight, badge.implicitHeight)

                        Text {
                            id: fileName
                            objectName: "importsFileName"
                            anchors.left: parent.left
                            anchors.right: badge.left
                            anchors.rightMargin: 10
                            anchors.verticalCenter: parent.verticalCenter
                            text: fileRow.name
                            // An imported file's own name: drawn as written.
                            textFormat: Text.PlainText
                            // Read as the card's name.
                            Accessible.ignored: true
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(15)
                            font.weight: Font.DemiBold
                            color: Theme.textPrimary
                            elide: Text.ElideRight
                        }

                        CsvTypeBadge {
                            id: badge
                            objectName: "importsKindBadge"
                            readAlone: false
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            type: fileRow.type
                        }
                    }

                    Text {
                        id: summaryLine
                        objectName: "importsFileSummary"
                        width: parent.width
                        // Read in the card's description.
                        Accessible.ignored: true
                        text: fileRow.unreadable ? qsTr("%1 cannot be read.").arg(fileRow.name) : screen.summaryFor(fileRow.type, fileRow.accepted, fileRow.skipped, Number(fileRow.importedAt))
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: fileRow.accepted === 0 && !screen.emptyList(fileRow.type, fileRow.accepted, fileRow.skipped) ? Theme.magenta : Theme.textSubdued
                        elide: Text.ElideRight
                    }
                }
            }

            GatedTapHandler {
                // Another program can put another file in this one's place while the button is down.
                pressKey: importedFiles.shared ? function () {
                    var file = importedFiles.get(fileRow.index);
                    return file.path + "\n" + file.mark;
                } : null
                onAllowedTap: fileRow.activate()
            }
        }

        // Empty state: an invitation to act, not mood.
        ReadableText {
            // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
            objectName: "importsEmptyMessage"

            anchors.centerIn: parent
            // The view is already inset by the screen padding, so this is the
            // second step in from the edge, not the first.
            width: parent.width - 2 * Theme.screenPadding
            // Nobody knows that there is none before the list was read, nor while it cannot be.
            visible: importedFiles.count === 0 && importedFiles.listed && importedFiles.readError.length === 0
            text: qsTr("No imported files yet. Import a channel map, talkgroup list, key file, P25 band plan, or radio ID list to use it in your systems.")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
            color: Theme.textSubdued
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignHCenter
        }
    }

    // The header here holds only the back chevron and the title, so the second
    // way in stacks above the primary action rather than sitting up there.
    OutlineButton {
        id: radioReferenceButton

        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
        objectName: "importFromRadioReferenceButton"

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: importButton.top
        anchors.margins: Theme.screenPadding
        anchors.bottomMargin: Theme.gap
        visible: radioReference.available
        // Same gate as the refresh action below: both drive the one model and
        // one system at a time, and opening the import screen resets it out
        // from under a refresh this screen started.
        enabled: !radioReference.busy
        text: qsTr("Import from RadioReference")
        onClicked: {
            screen.notice = "";
            screen.dropQuestion();
            screen.openRadioReference();
        }
    }

    GradientButton {
        id: importButton

        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
        objectName: "importFileButton"

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: Theme.screenPadding
        anchors.bottomMargin: 22
        text: qsTr("Import file")
        onClicked: {
            screen.notice = "";
            screen.dropQuestion();
            typeSheet.visible = true;
        }
    }

    // What kind of file is being imported; the parser and the flag differ per kind.
    ModalSheet {
        id: typeSheet
        // #831 B3: a screen reader names each sheet, never "Dialog". Not
        // "Import file", which the sheet's first line says right after.
        accessibleName: qsTr("File contents")

        MicroLabel {
            text: qsTr("Import file")
        }

        ReadableText {
            width: parent.width
            text: qsTr("What does this file contain?")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(15)
            font.weight: Font.DemiBold
            color: Theme.textPrimary
            wrapMode: Text.Wrap
        }

        ImportKindPicker {
            id: kindPicker
            width: parent.width
            kind: "chan"
        }

        GradientButton {
            width: parent.width
            text: qsTr("Choose file")
            onClicked: {
                typeSheet.visible = false;
                screen.pendingRow = -1;
                screen.importPickedFile();
            }
        }
    }

    // Actions on one library file.
    ModalSheet {
        id: actionSheet

        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
        objectName: "importsActionSheet"
        accessibleName: actionTitle.text

        ReadableText {
            id: actionTitle
            width: parent.width
            text: screen.actionRow >= 0 ? screen.chosenFile().name : ""
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(15)
            font.weight: Font.DemiBold
            color: Theme.textPrimary
            elide: Text.ElideRight
        }

        OutlineButton {
            objectName: "channelProfilesButton"
            width: parent.width
            visible: screen.actionRow >= 0 && screen.chosenFile().type === "chan"
            text: qsTr("Channel decryption profiles")
            onClicked: {
                if (screen.chosenIsAnother())
                    return;
                var result = importedFiles.channelProfiles(screen.actionRow);
                channelReview.rows = result.rows || [];
                channelReview.valid = result.ok;
                channelReview.visible = true;
            }
        }
        OutlineButton {
            // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
            objectName: "updateFromFileButton"

            width: parent.width
            // Of a file whose record cannot be read nobody knows what it is.
            visible: screen.chosenFile().unreadable !== true
            text: qsTr("Update from file")
            onClicked: {
                actionSheet.visible = false;
                screen.notice = "";
                if (screen.chosenIsAnother())
                    return;
                screen.pendingRow = screen.actionRow;
                screen.importPickedFile();
            }
        }

        // Gated on the library row's own provenance rather than on a delegate
        // role: the delegate declares only the six roles it renders.
        OutlineButton {
            // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
            objectName: "refreshFromRadioReferenceButton"

            width: parent.width
            visible: radioReference.available && screen.actionRow >= 0 && screen.chosenFile().origin === "radioreference"
            // A second refresh retires the first, which then reports nothing
            // useful; there is no busy indicator on this screen to explain it.
            enabled: !radioReference.busy
            text: qsTr("Refresh from RadioReference")
            onClicked: {
                actionSheet.visible = false;
                screen.notice = "";
                screen.noticeIsProblem = false;
                if (screen.chosenIsAnother())
                    return;
                if (!radioReference.refreshRow(screen.actionRow)) {
                    screen.notice = radioReference.errorText.length > 0 ? radioReference.errorText : qsTr("That file could not be refreshed");
                    screen.noticeIsProblem = true;
                }
            }
        }

        OutlineButton {
            objectName: "applyToSessionButton"
            width: parent.width
            visible: decoderHost.running && screen.chosenFile().unreadable !== true && screen.chosenFile().type !== "vertexKeys" && screen.chosenFile().type !== "trunkTargets"
            enabled: screen.applying === 0
            text: qsTr("Apply to running session")
            onClicked: {
                actionSheet.visible = false;
                if (screen.chosenIsAnother())
                    return;
                if (importedFiles.shared) {
                    screen.notice = "";
                    screen.applied = screen.chosen;
                    screen.applying = importedFiles.holdForSession(screen.chosen.path || "", screen.chosen.mark || "");
                    return;
                }
                screen.applyToSession(screen.chosenFile());
            }
        }

        OutlineButton {
            objectName: "importsRemoveButton"
            width: parent.width
            enabled: !screen.removing
            text: screen.removing && screen.removalAnswer === null ? qsTr("Removing %1…").arg(screen.removalFile.name) : qsTr("Remove")
            onClicked: {
                actionSheet.visible = false;
                if (importedFiles.shared) {
                    screen.notice = "";
                    screen.removalFile = screen.chosen;
                    screen.removal = importedFiles.askRemoval(screen.chosen.path || "", screen.chosen.mark || "");
                    return;
                }
                removeSheet.visible = true;
            }
        }
    }

    ModalSheet {
        id: channelReview
        objectName: "channelReviewSheet"
        property var rows: []
        property bool valid: true
        accessibleName: qsTr("Channel decryption profiles")
        ReadableText {
            width: parent.width
            text: channelReview.valid ? qsTr("Configured row settings. Inherited values come from the session that starts this map.") : qsTr("This map or a companion file could not be read. Update the import before listening.")
            wrapMode: Text.Wrap
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        ListView {
            id: channelRows
            Component.onCompleted: Desktop.scrollBar(channelRows)
            objectName: "channelReviewRows"
            width: parent.width
            height: Math.min(400, contentHeight)
            clip: true
            model: channelReview.rows
            // Its own gate, as every node a screen reader reaches has
            // (ReadableText), though nothing opens over this sheet today.
            delegate: ReadableText {
                required property var modelData
                // An nfm or am row (issue #526) has no keys or identifiers: the parser refuses them there.
                readonly property bool analog: modelData.mode === "nfm" || modelData.mode === "am"
                width: ListView.view.width - Desktop.barRoom
                topPadding: 10
                bottomPadding: 10
                text: (modelData.name || qsTr("Row %1").arg(modelData.index + 1)) + " · " + modelData.frequency + " MHz · " + (modelData.mode || qsTr("Inherited protocol")) + (analog ? "" : "\n" + [qsTr("Keys: inherit session defaults"), qsTr("Keys: direct override"), qsTr("Keys: automatic collection"), qsTr("Keys: explicitly empty")][modelData.keySource] + "\n" + (modelData.force < 0 ? qsTr("Identifiers: inherit") : modelData.force === 0 ? qsTr("Identifiers: normal signaling") : qsTr("Identifier override: %1").arg(modelData.force.toString(16).toUpperCase()))) + (modelData.mode === "dmr" || modelData.mappings >= 0 ? "\n" + (modelData.mappings < 0 ? qsTr("DMR mappings: inherit") : qsTr("DMR mappings: %1").arg(modelData.mappings)) : "") + "\n" + Util.squelchSummary(modelData.squelchDb, modelData.squelchMarginDb, modelData.squelchNoise) + (analog || modelData.bandwidthHz !== undefined ? "\n" + Util.analogBandwidthSummary(modelData.mode === "am", modelData.bandwidthHz) : "") + (modelData.mode === "nfm" || modelData.toneFilter !== undefined ? "\n" + Util.toneFilterSummary(modelData.toneFilter, modelData.toneList) : "") + (modelData.receiveSummary ? "\n" + modelData.receiveSummary : "")
                textFormat: Text.PlainText
                wrapMode: Text.WrapAnywhere
                color: Theme.textPrimary
                font.pixelSize: Theme.fontSize(14)
            }
        }
        OutlineButton {
            width: parent.width
            text: qsTr("Close")
            onClicked: channelReview.visible = false
        }
    }

    // Removing deletes the stored copy; systems that reference it lose the file,
    // so say which ones before it happens.
    ModalSheet {
        id: removeSheet
        objectName: "importsRemoveSheet"
        accessibleName: removeTitle.text

        // Shared files: the question as the library answered it (removalAnswered()). What it says is what is removed,
        // and nothing here is about the file of the other sheet.
        property var question: ({})
        readonly property var heldBy: importedFiles.shared ? question.held || [] : []
        readonly property var profilesUsingFile: importedFiles.shared ? question.profiles || [] : visible && screen.actionRow >= 0 && typeof decryptionProfiles !== "undefined" ? decryptionProfiles.profilesReferencingPath(importedFiles.get(screen.actionRow).path) : []
        readonly property var listsUsingFile: importedFiles.shared ? question.lists || [] : visible && screen.actionRow >= 0 ? scanLists.listsTargetingPath(importedFiles.get(screen.actionRow).path) : []
        readonly property var listsFallingBack: importedFiles.shared ? question.fallbackLists || [] : visible && screen.actionRow >= 0 ? scanLists.listsFallingBackOnPath(importedFiles.get(screen.actionRow).path) : []
        readonly property var usedBy: importedFiles.shared ? question.systems || [] : visible && screen.actionRow >= 0 ? savedSystems.systemsReferencingPath(importedFiles.get(screen.actionRow).path) : []
        // The saved systems using the file that are RadioReference sites and lose that on removal (#962): the ones it
        // takes off a card. SavedSystemsModel::clearPathProvenance()'s rule: any field naming a RadioReference file, and
        // any field but the talkgroup list naming one of the user's own.
        function sitesUsingFile(fromRadioReference) {
            // Only while the sheet shows the warning: the scan reads every saved system.
            if (!removeSheet.visible || removeSheet.usedBy.length === 0)
                return 0;
            if (importedFiles.shared)
                return removeSheet.question.sites || 0;
            var path = importedFiles.get(screen.actionRow).path;
            var count = 0;
            for (var i = 0; i < savedSystems.count; i++) {
                var system = savedSystems.get(i);
                var fields = [system.chanCsvPath, system.keyCsvPath, system.p25BandplanCsvPath, system.srcCsvPath];
                if (fromRadioReference)
                    fields.push(system.groupCsvPath);
                if (system.rrSiteId > 0 && fields.indexOf(path) >= 0)
                    count++;
            }
            return count;
        }
        // The running session's talkgroup list or channel map: removed, the session would write it back outside the
        // library at its next talkgroup edit.
        // Read again when the session starts or stops (decoderHost.sessionState) while the sheet is open.
        readonly property bool sessionFile: {
            void decoderHost.sessionState;
            void decoderHost.sessionStateKnown;
            void sessionRecheck.ticks;
            if (importedFiles.shared)
                return visible && importedFiles.usedBySession(importedFiles.rowForPath(question.path || ""));
            return visible && screen.actionRow >= 0 && importedFiles.usedBySession(screen.actionRow);
        }
        // A service still stopping behind a screen that already reads Failed (Android) says nothing when it ends: the
        // sheet asks again each second while it holds the file.
        Timer {
            id: sessionRecheck
            property int ticks: 0
            interval: 1000
            repeat: true
            running: removeSheet.visible && removeSheet.sessionFile
            onTriggered: ticks++
        }

        ReadableText {
            id: removeTitle
            width: parent.width
            text: importedFiles.shared ? qsTr("Remove %1?").arg(removeSheet.question.name || "") : screen.actionRow >= 0 ? qsTr("Remove %1?").arg(importedFiles.get(screen.actionRow).name) : ""
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(15)
            font.weight: Font.DemiBold
            color: Theme.textPrimary
            wrapMode: Text.Wrap
        }

        ReadableText {
            objectName: "importsRemoveAgain"
            width: parent.width
            visible: removeSheet.question.again === true || removeSheet.question.otherLibrary === true
            text: {
                if (removeSheet.question.otherLibrary === true)
                    return qsTr("The saved systems, scan lists and decryption profiles are others than before, so nothing was removed. Look at who uses this file now.");
                var added = removeSheet.question["new"] || [];
                if (added.length === 0)
                    return qsTr("Who uses this file changed meanwhile, so nothing was removed. Look at the names again.");
                var names = added.slice(0, 3).join(", ");
                return qsTr("Nothing was removed, since the file is used by others by now: %1.").arg(added.length > 3 ? Util.fill(qsTr("%1 and %2 more"), [names, added.length - 3]) : names);
            }
            wrapMode: Text.Wrap
            color: Theme.magenta
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(13)
            Accessible.role: Accessible.AlertMessage
        }

        ReadableText {
            width: parent.width
            objectName: "removeUsedBy"
            visible: removeSheet.usedBy.length > 0
            // A talkgroup list a multi-site import shares (#962) can be used by
            // hundreds of sites: past three, a count. A RadioReference file
            // takes the sites' RadioReference details with it, so they leave
            // their card.
            text: {
                var count = removeSheet.usedBy.length;
                var line = count === 1 ? qsTr("Used by %1 — removing clears it from that system.").arg(removeSheet.usedBy[0]) : count <= 3 ? qsTr("Used by %1 — removing clears it from those systems.").arg(removeSheet.usedBy.join(", ")) : qsTr("Used by %1 saved systems — removing clears it from them.").arg(count);
                // The removal's own test of a RadioReference file (an origin, or a system id).
                var fromRadioReference = !importedFiles.shared && screen.actionRow >= 0 && importedFiles.fromRadioReference(screen.actionRow);
                // Only the systems that are RadioReference sites leave a card; a manual one just loses the file.
                var sites = removeSheet.sitesUsingFile(fromRadioReference);
                // A system can have its place from there and be no site.
                if (importedFiles.shared && removeSheet.question.places > 0)
                    line += " " + (removeSheet.question.places === 1 ? qsTr("One system also loses its place from RadioReference.") : qsTr("%1 systems also lose their place from RadioReference.").arg(removeSheet.question.places));
                if (sites === 0)
                    return line;
                if (sites === count)
                    return line + " " + (count === 1 ? qsTr("That system also loses its RadioReference site details and leaves its card.") : qsTr("Those systems also lose their RadioReference site details and leave their card."));
                return line + " " + (sites === 1 ? qsTr("The RadioReference site among them also loses its site details and leaves its card.") : qsTr("The %1 RadioReference sites among them also lose their site details and leave their card.").arg(sites));
            }
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(13)
            color: Theme.textSubdued
            wrapMode: Text.Wrap
        }

        ReadableText {
            objectName: "importsRemoveHeldBy"
            width: parent.width
            visible: removeSheet.heldBy.length > 0
            text: removeSheet.heldBy.join("\n")
            wrapMode: Text.Wrap
            color: Theme.textSubdued
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(13)
        }
        ReadableText {
            objectName: "importsRemoveProfiles"
            width: parent.width
            visible: removeSheet.profilesUsingFile.length > 0
            text: qsTr("Used by decryption profiles: %1. Choose another file in those profiles before removing it.").arg(removeSheet.profilesUsingFile.join(", "))
            wrapMode: Text.Wrap
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        ReadableText {
            width: parent.width
            visible: removeSheet.listsUsingFile.length > 0
            text: qsTr("Used by scan lists: %1. Removing makes these lists drafts until another target CSV is selected.").arg(removeSheet.listsUsingFile.join(", "))
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: Theme.textSecondary
        }
        ReadableText {
            objectName: "importsRemoveFallbackLists"
            width: parent.width
            visible: removeSheet.listsFallingBack.length > 0
            text: qsTr("Used by scan lists for talkgroups or radio IDs: %1. Removing clears it from those lists.").arg(removeSheet.listsFallingBack.join(", "))
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: Theme.textSecondary
        }
        ReadableText {
            objectName: "importsRemoveSessionFile"
            width: parent.width
            visible: removeSheet.sessionFile
            text: qsTr("Stop listening to remove this file.")
            wrapMode: Text.Wrap
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        OutlineButton {
            width: parent.width
            objectName: "importsRemoveFileButton"
            enabled: removeSheet.profilesUsingFile.length === 0 && removeSheet.heldBy.length === 0 && !removeSheet.sessionFile
            text: qsTr("Remove file")
            onClicked: {
                removeSheet.visible = false;
                if (importedFiles.shared) {
                    var row = importedFiles.rowForPath(removeSheet.question.path || "");
                    if (row >= 0 && !importedFiles.canRemove(row)) {
                        screen.notice = importedFiles.usedBySession(row) ? qsTr("Stop listening to remove this file.") : qsTr("Stop the decoder before removing target CSVs.");
                        screen.noticeIsProblem = true;
                        screen.announceProblem();
                        return;
                    }
                    screen.removalFile = removeSheet.question;
                    screen.removing = true;
                    screen.removal = importedFiles.confirmRemoval(removeSheet.question.id || 0);
                    return;
                }
                var path = importedFiles.get(screen.actionRow).path;
                if (!importedFiles.canRemove(screen.actionRow)) {
                    screen.notice = importedFiles.usedBySession(screen.actionRow) ? qsTr("Stop listening to remove this file.") : qsTr("Stop the decoder before removing target CSVs.");
                    screen.noticeIsProblem = true;
                    return;
                }
                // Another program can share these lists any moment: nothing is begun then.
                var refusal = importedFiles.changeRefusal ? importedFiles.changeRefusal() : "";
                if (refusal) {
                    screen.notice = refusal;
                    screen.noticeIsProblem = true;
                    return;
                }
                // Issue #801: what names the file lets go of it before the file goes, so no system or list is left
                // pointing at a deleted file. Each step stops the removal when it fails, and running it again
                // finishes what is left: a step already done does nothing the second time.
                // Issue #903: a file the user made (a saved talkgroup list) never described a site, so the sites
                // naming it as their group list keep theirs; a RadioReference file still ends its sites' provenance.
                if (!savedSystems.clearCsvPath(path, importedFiles.fromRadioReference(screen.actionRow))) {
                    screen.notice = qsTr("Could not save the systems that use this file, so nothing was removed. Try again.");
                    screen.noticeIsProblem = true;
                    return;
                }
                if (!scanLists.clearCsvPath(path)) {
                    screen.notice = qsTr("Could not save the scan lists that use this file, so the file was kept. Remove it again to finish.");
                    screen.noticeIsProblem = true;
                    return;
                }
                if (!importedFiles.remove(screen.actionRow)) {
                    screen.notice = qsTr("The file was not fully removed. Remove it again to finish.");
                    screen.noticeIsProblem = true;
                    return;
                }
                screen.actionRow = -1;
                screen.notice = qsTr("Removed");
                screen.noticeIsProblem = false;
            }
        }
    }
}
