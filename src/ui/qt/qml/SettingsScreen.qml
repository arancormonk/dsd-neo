// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "ReceiverText.js" as ReceiverText
import "Util.js" as Util

// Settings: appearance, units, listening, decoding, and the advanced tuner defaults
// folded shut. Every row writes straight through to the persisted preference.
Item {
    id: screen

    property bool showTitle: true
    property bool advancedOpen: false
    property bool lockoutPending: false
    property bool requestedLockoutPersistence: true
    property string lockoutError: ""
    readonly property string versionText: "DSD-neo " + appVersionText.replace(/^v/, "")
    readonly property bool liveLockoutPersistence: metrics.persistTgLockouts
    // A running session, and whether a live row may be edited now: stopped (the
    // preference alone) or running with the session's options known.
    readonly property bool sessionRunning: decoderHost.sessionState === 2
    readonly property bool liveEditable: decoderHost.sessionState === 0 || decoderHost.sessionState === 4 || (sessionRunning && metrics.optionsKnown)
    readonly property bool lockoutEditable: !lockoutPending && liveEditable
    // Relaxed CRC: the app preference every session the app starts gets (-F), and
    // applied live to a running one, whose own snapshot the switch shows until it
    // confirms, as the lockout row above does.
    property bool relaxedCrcPending: false
    property bool requestedRelaxedCrc: false
    property string relaxedCrcError: ""
    readonly property bool liveRelaxedCrc: metrics.relaxedCrcConfigured === true
    readonly property bool relaxedCrcEditable: !relaxedCrcPending && liveEditable

    // Lists that the programs share: the setting chosen last that was not
    // saved, why, and whether the running session was asked for it all the
    // same. The choice shows what is stored again; the line goes when that
    // setting is saved or the page is left. A text that was typed stays in its
    // field, which says it itself. The last one read out and how many have
    // been, for tests.
    property string refusedSetting: ""
    property string refusedText: ""
    property string announced: ""
    property int announcements: 0
    // While a typed text is saved: why it was not.
    property bool savesTyped: false
    property string typedRefusal: ""
    property bool refusedSent: false
    /** The running session took the choice of the setting @p name, which was made just now. */
    function noteSent(name) {
        if (refusedText.length > 0 && refusedSetting === name)
            refusedSent = true;
    }
    onVisibleChanged: refusedText = ""
    Connections {
        target: prefs instanceof QtObject ? prefs : null
        function onSettingRefused(name, text) {
            if (screen.savesTyped) {
                screen.typedRefusal = text;
                return;
            }
            if (!screen.visible)
                return;
            screen.refusedSetting = name;
            screen.refusedText = text;
            screen.refusedSent = false;
            // Once the session was asked too.
            Qt.callLater(function () {
                if (screen.refusedText.length > 0)
                    Navigation.announce(screen, refusedLine, refusedLine.text);
            });
        }
        function onSettingSaved(name) {
            if (name === screen.refusedSetting)
                screen.refusedText = "";
        }
    }

    /** Runs @p save, which sets one setting to a typed text. @return Why it was not saved, or "". */
    function typedSave(save) {
        typedRefusal = "";
        savesTyped = true;
        save();
        savesTyped = false;
        if (typedRefusal.length)
            Navigation.announce(screen, null, typedRefusal);
        return typedRefusal;
    }
    function saveTyped(field, save) {
        field.saveTyped(function (typed) {
            return screen.typedSave(function () {
                save(typed);
            });
        });
    }

    // Issue #574. In AppPrefs::ScreenMode code order, so a choice's index is its
    // code: 0 System default, 1 Always on, 2 Dim between calls, 3 Off between calls.
    readonly property var screenModeNames: [qsTr("System default"), qsTr("Always on"), qsTr("Dim between calls"), qsTr("Off between calls")]
    // Only the two between-calls modes wait for a delay.
    readonly property bool screenDelayShown: decoderHost.screenPolicySupported && prefs.screenMode >= 2
    readonly property string screenModeSubtitle: {
        var delay = screenDelayText(prefs.screenDelaySec);
        var mode = prefs.screenMode;
        var detail = mode === 1 ? qsTr("Stays on while DSD-neo is open")
            : mode === 2 ? qsTr("While listening, dims after %1 without audio. Audio or a tap brightens it.").arg(delay)
            : mode === 3 ? qsTr("While listening, dims after %1 without audio, then turns off. Audio turns it back on if DSD-neo was on screen when it went off.").arg(delay)
            : qsTr("Follows your phone's screen timeout");
        return Util.fill(qsTr("%1 · %2"), [screenModeNames[mode] || screenModeNames[0], detail]);
    }

    // #786: a GPS roaming distance's choices in the unit shown, the stored
    // one checked. A value picked in the other unit (or restored from a
    // backup made in it) is on neither list here: it is shown as it
    // converts, checked, after the others.
    function openRoamingChoices(title, offered, stored, store) {
        var values = [];
        for (var i = 0; i < offered.length; ++i)
            values.push(offered[i]);
        var current = values.findIndex(function (km) { return Math.abs(km - stored) < 1e-6; });
        if (current < 0) {
            values.push(stored);
            current = values.length - 1;
        }
        roamingChoices.open(title, values.map(function (km) {
            return Util.fmtDistanceSetting(km, prefs.metricUnits);
        }), function (index) {
            store(values[index]);
        }, current);
    }

    function screenDelayText(seconds) {
        if (seconds < 60)
            return qsTr("%1 seconds").arg(seconds);
        return seconds === 60 ? qsTr("1 minute") : qsTr("%1 minutes").arg(seconds / 60);
    }

    onLiveLockoutPersistenceChanged: {
        if (lockoutPending && liveLockoutPersistence === requestedLockoutPersistence) {
            lockoutPending = false;
            lockoutAckTimer.stop();
        }
    }
    onSessionRunningChanged: {
        lockoutPending = false;
        lockoutAckTimer.stop();
        relaxedCrcPending = false;
        relaxedCrcAckTimer.stop();
        relaxedCrcError = "";
    }
    onLiveRelaxedCrcChanged: {
        if (relaxedCrcPending && liveRelaxedCrc === requestedRelaxedCrc) {
            relaxedCrcPending = false;
            relaxedCrcAckTimer.stop();
        }
    }

    Timer {
        id: relaxedCrcAckTimer
        interval: 5000
        onTriggered: {
            screen.relaxedCrcPending = false;
            screen.relaxedCrcError = qsTr("The decoder has not confirmed the change. The switch shows its current setting.");
        }
    }

    Timer {
        id: lockoutAckTimer
        interval: 5000
        onTriggered: {
            screen.lockoutPending = false;
            screen.lockoutError = qsTr("The decoder has not confirmed the change. The switch shows its current setting.");
        }
    }

    Timer {
        id: versionCopied
        interval: 2000
    }

    // Only the lists that the programs share are in the terminal too.
    readonly property bool sharesLists: typeof libraryNotices !== "undefined" && libraryNotices.shared
    readonly property string listsFolder: sharesLists ? libraryNotices.folder : ""
    // Why they are not shared, also once the card on Listen was dismissed.
    property string whyOwnLists: typeof libraryNotices !== "undefined" ? libraryNotices.whyOwn : ""
    readonly property string listsCommand: "dsd-neo --systems"
    function copyOfLists(what, text) {
        if (!decoderHost.copyText(text))
            return;
        listsCopied.what = what;
        listsCopied.restart();
    }
    Timer {
        id: listsCopied
        property string what: ""
        interval: 2000
        onTriggered: what = ""
    }

    function setLockoutPersistence(value) {
        if (!lockoutEditable)
            return;
        lockoutError = "";
        if (sessionRunning && !commands.setPersistTgLockouts(value)) {
            lockoutError = qsTr("Could not change the running decoder's setting. Try again.");
            return;
        }
        prefs.persistTgLockouts = value;
        if (sessionRunning)
            noteSent("decode/persistTgLockouts");
        requestedLockoutPersistence = value;
        lockoutPending = sessionRunning && liveLockoutPersistence !== value;
        if (lockoutPending)
            lockoutAckTimer.restart();
    }

    function setRelaxedCrc(value) {
        if (!relaxedCrcEditable)
            return;
        relaxedCrcError = "";
        if (sessionRunning && !commands.setRelaxedCrc(value)) {
            relaxedCrcError = qsTr("Could not change the running decoder's setting. Try again.");
            return;
        }
        prefs.relaxedCrc = value;
        if (sessionRunning)
            noteSent("decode/relaxedCrc");
        requestedRelaxedCrc = value;
        relaxedCrcPending = sessionRunning && liveRelaxedCrc !== value;
        if (relaxedCrcPending)
            relaxedCrcAckTimer.restart();
    }

    // Issue #708, D8: call recording applies to a running session as well as the
    // next start. The switches show the preference; the line under them says how
    // the running session took it (recordingStatus is scoped to the session).
    readonly property bool recordingLive: decoderHost.sessionActive === true
    // How the last live switch went: "" (sent), the bridge's refusal for that switch
    // ("storage-unavailable", "static-wav", "starting"), or "rejected" (the queue
    // would not take it, or the bridge found no session while one reads as on).
    // The session kept its own setting then.
    property string recordingAttempt: ""
    // Whether the preference of that switch was saved, so that the next start has
    // it: always, but on lists that the programs share.
    property bool recordingSaved: true
    onRecordingLiveChanged: {
        recordingAttempt = "";
        recordingSaved = true;
    }
    readonly property bool signalSearchOwned: typeof signalSearch !== "undefined" && !!signalSearch && !!signalSearch.status && signalSearch.status.owned === true
    // How the running session took a switch, under the switches.
    readonly property var recordingSessionNotices: {
        var notes = [];
        if (!recordingLive)
            return notes;
        var commandState = recordingStatus.commandState;
        var refusal = recordingAttempt;
        var next = recordingSaved ? " " + qsTr("Applies at the next start.") : "";
        if (refusal === "rejected")
            notes.push({text: qsTr("Couldn't change the running session.") + next, problem: true});
        else if (commandState === "pending")
            notes.push({text: qsTr("Applying…"), problem: false});
        else if (commandState === "refused")
            notes.push({text: (signalSearchOwned ? qsTr("Not applied while Signal search runs.") : qsTr("Not applied to this session.")) + next, problem: false});
        else if (commandState === "failed" || commandState === "dropped")
            notes.push({text: qsTr("Couldn't change the running session.") + next, problem: true});
        if (refusal === "storage-unavailable")
            notes.push({text: qsTr("This session has no storage for call recordings.") + next, problem: false});
        else if (refusal === "static-wav")
            notes.push({text: qsTr("This session records to one file (-w in Extra decoder arguments).") + next, problem: false});
        else if (refusal === "starting")
            notes.push({text: qsTr("The session is still starting.") + next, problem: false});
        var failures = recordingStatus.failures;
        if (failures > 0) {
            var kind = recordingStatus.lastError;
            var why = kind === "write" && recordings.lowSpace ? Desktop.text(qsTr("This phone's storage is full."), qsTr("The disk is full."))
                : kind === "write" ? qsTr("Writing the file failed.")
                : kind === "open" ? qsTr("The file couldn't be created.")
                : qsTr("The file couldn't be finished. It's kept, and shows under Unfinished recordings after DSD-neo restarts.");
            notes.push({text: (failures === 1 ? qsTr("A call couldn't be recorded.") : qsTr("%1 calls couldn't be recorded.").arg(Util.countText(failures))) + " " + why, problem: true});
        }
        if (recordingStatus.journal === "failed")
            notes.push({text: qsTr("New call recordings can't be listed in the app this session. Stop and start listening to try again."), problem: true});
        return notes;
    }
    // What the store reports, under Storage limit. The limit's removals and failed
    // deletes count until the Call recordings screen shows them.
    readonly property var recordingStoreNotices: {
        var notes = [];
        if (!recordings.available)
            notes.push({text: Util.recordingStorageAwayText(), problem: true});
        else if (recordings.lowSpace && prefs.recordCalls)
            notes.push({text: recordings.freeBytes >= 0 ? Desktop.text(qsTr("Only %1 free on this phone. Calls stop recording when it's full."), qsTr("Only %1 free on the disk. Calls stop recording when it's full.")).arg(Util.sizeText(recordings.freeBytes)) : Desktop.text(qsTr("This phone is low on space. Calls stop recording when it's full."), qsTr("The disk is low on space. Calls stop recording when it's full.")), problem: true});
        if (recordings.removedByLimit > 0)
            notes.push({text: Util.removedByLimitText(recordings.removedByLimit), problem: false});
        if (recordings.deleteFailures > 0)
            notes.push({text: Util.deleteFailuresText(recordings.deleteFailures, recordings.lastDeleteError, Desktop.on), problem: true});
        if (recordings.deletesCancelled > 0)
            notes.push({text: Util.deletesCancelledText(), problem: true});
        if (recordings.deletesSkipped > 0)
            notes.push({text: Util.deletesSkippedText(), problem: true});
        return notes;
    }
    // Issue #940: a capture save that ended while Captures was closed (CapturesScreen.unseenNotice), said on the
    // Manage I/Q captures row until Captures shows it.
    property string captureNotice: ""
    property bool captureNoticeProblem: false
    // Issue #940: what the I/Q captures hold, as Manage call recordings says it.
    readonly property string captureUsage: !captures.listed ? qsTr("Counting captures…")
        : captures.captureCount === 0 ? qsTr("No captures yet")
        : Util.fill(captures.captureCount === 1 ? qsTr("%1 · 1 capture") : qsTr("%1 · %2 captures"),
                    [Util.iqSizeText(captures.usedBytes), Util.countText(captures.captureCount)])
    readonly property string recordingUsage: !recordings.indexed ? qsTr("Counting recordings…") : recordings.recordingCount + recordings.unfinishedCount === 0 ? qsTr("No recordings yet") : Util.recordingUsageText(recordings.usedBytes, prefs.recordingLimitMb, recordings.recordingCount + recordings.unfinishedCount)

    // Judged from this switch alone: recordingStatus.refusal may be an earlier
    // switch's, so only a refusal counted during this call is this one's.
    function sendRecordingSwitch(send) {
        var before = recordingStatus.refusalCount;
        var sent = send();
        var reason = recordingStatus.refusalCount !== before ? recordingStatus.refusal : "";
        recordingAttempt = sent ? "" : reason === "storage-unavailable" || reason === "static-wav" || reason === "starting" ? reason : "rejected";
    }
    /** Sets the preference @p name to @p value, and keeps whether that was saved. */
    function setRecordingPreference(name, value) {
        prefs[name] = value;
        recordingSaved = !(prefs instanceof QtObject) || prefs[name] === value;
    }
    /** Sends @p submit, the live switch of the preference @p name. */
    function sendRecordingPreference(name, submit) {
        sendRecordingSwitch(submit);
        if (recordingAttempt === "")
            noteSent("recording/" + name);
    }
    function setRecordCalls(on) {
        setRecordingPreference("recordCalls", on);
        if (recordingLive)
            sendRecordingPreference("recordCalls", function () { return commands.setRecordCalls(on, prefs.recordUnknownOnly, analogMaxGapInExtras ? -1 : prefs.analogMaxGapMs, analogPrerollInExtras ? -1 : prefs.analogPrerollMs); });
    }
    // Unknown-only travels with Record calls: it applies only while calls record.
    function setRecordUnknownOnly(on) {
        setRecordingPreference("recordUnknownOnly", on);
        if (recordingLive && prefs.recordCalls)
            sendRecordingPreference("recordUnknownOnly", function () { return commands.setRecordUnknownOnly(on); });
    }
    // Issue #756: the analog pause hold travels with Record calls, as unknown-only
    // does, and the row shows the preference, as the switches do. A hold in Extra
    // decoder arguments wins at every start, so the row then changes nothing and
    // says why, and Record calls on leaves the session's own hold alone. The
    // session builder reads the options as the decoder does: a hold that is
    // another option's value, or comes after "--", is no hold.
    readonly property bool analogMaxGapInExtras: sessionArgs.extraArgsSetPauseHold
    function setAnalogMaxGap(ms) {
        setRecordingPreference("analogMaxGapMs", ms);
        if (recordingLive && prefs.recordCalls)
            sendRecordingPreference("analogMaxGapMs", function () { return commands.setAnalogRecordMaxGap(ms); });
    }
    // Issue #668: the NFM pre-roll goes the same way as the pause hold.
    readonly property bool analogPrerollInExtras: sessionArgs.extraArgsSetPreroll
    function setAnalogPreroll(ms) {
        setRecordingPreference("analogPrerollMs", ms);
        if (recordingLive && prefs.recordCalls)
            sendRecordingPreference("analogPrerollMs", function () { return commands.setAnalogRecordPreroll(ms); });
    }

    // Tuner gain: Automatic (0) or a set 1-49 dB. Only a valid gain is written,
    // when its edit ends while Set is chosen; Automatic writes 0, and Set writes
    // the last valid gain, the preference's own while it is set, else 30 (Set
    // chosen again first commits what was typed, so a valid gain is kept and a
    // refused one gives way). A change from elsewhere (a restore) shows once
    // the field being typed in under Set lets go of the focus: what is typed is
    // never replaced. A valid edit made since the last sync then wins, as the
    // user's latest; a field only focused, never edited, commits nothing, so
    // the change from elsewhere stands.
    property int lastValidManual: 30
    property bool gainResyncPending: false
    // Typed into since the field last showed the preference (or a commit).
    property bool gainEdited: false
    readonly property int storedGain: prefs.gainDb
    onStoredGainChanged: {
        if (settingsGain.mode === 2 && settingsGain.field.input.activeFocus)
            gainResyncPending = true;
        else
            syncGain();
    }
    Component.onCompleted: syncGain()
    function syncGain() {
        gainResyncPending = false;
        gainEdited = false;
        var gain = prefs.gainDb;
        if (gain >= 1 && gain <= 49)
            lastValidManual = gain;
        settingsGain.syncing = true;
        settingsGain.mode = gain === 0 ? 1 : 2;
        settingsGain.manualText = gain === 0 ? String(lastValidManual) : String(gain);
        settingsGain.syncing = false;
    }
    function chooseGainMode(mode) {
        if (mode === 2 && settingsGain.mode === 2)
            commitGain();
        settingsGain.mode = mode;
        gainEdited = false;
        if (mode === 2)
            settingsGain.manualText = String(lastValidManual);
        prefs.gainDb = mode === 2 ? lastValidManual : 0;
        if ((prefs.gainDb === 0) !== (mode !== 2)) // refused
            syncGain();
    }
    function commitGain() {
        if (!gainEdited || settingsGain.mode !== 2 || !settingsGain.valid)
            return;
        gainEdited = false;
        lastValidManual = settingsGain.storedValue;
        var typed = lastValidManual;
        var refusal = typedSave(function () {
            prefs.gainDb = typed;
        });
        settingsGain.field.markRefused(refusal);
        if (!refusal.length)
            return;
        syncGain();
        // What was typed stays, to be tried again once more is typed or Enter
        // is pressed: Enter ends this edit twice. Also when Automatic is what
        // is stored by now.
        Qt.callLater(function () {
            settingsGain.syncing = true;
            settingsGain.mode = 2;
            settingsGain.syncing = false;
            settingsGain.manualText = String(typed);
            settingsGain.field.notSaved = refusal;
        });
    }
    Connections {
        target: settingsGain.field
        function onAccepted() {
            if (settingsGain.field.notSaved.length && !settingsGain.field.refusedNow)
                screen.gainEdited = true;
        }
    }
    // After the field lets go of the focus, so its own commit goes first.
    Timer {
        id: gainResync
        interval: 0
        onTriggered: screen.syncGain()
    }
    Connections {
        target: settingsGain.field.input
        function onActiveFocusChanged() {
            if (!settingsGain.field.input.activeFocus && screen.gainResyncPending)
                gainResync.restart();
        }
    }

    // Issue #924: bring the Receiver row into view with the keyboard focus on
    // it, for a start whose receiver failed (Main routes it here); @p openSheet
    // also opens the Receiver sheet over it.
    function revealReceiver(openSheet) {
        content.forceLayout();
        Theme.revealFocus(settingsScroll, content, receiverPanel);
        if (Navigation.allows(receiverRow))
            receiverRow.forceActiveFocus();
        if (openSheet === true)
            receiverSheet.openEditor(receiverRow);
    }

    // Ruling R12 (issue #924): bring Extra decoder arguments into view with
    // the keyboard focus in it, for a start its arguments refused (Main routes
    // it here). Radio defaults opens first when folded; while it grows, the
    // field is revealed again with each step, so it ends in view.
    property bool extraArgsRevealPending: false
    function revealExtraArgs() {
        advancedOpen = true;
        content.forceLayout();
        if (Navigation.allows(settingsExtraArgs))
            settingsExtraArgs.input.forceActiveFocus();
        extraArgsRevealPending = true;
        revealPendingExtraArgs();
    }
    function revealPendingExtraArgs() {
        if (!extraArgsRevealPending)
            return;
        Theme.revealFocus(settingsScroll, content, settingsExtraArgs);
        if (!advancedHeightAnimation.running)
            extraArgsRevealPending = false;
    }

    signal openDiagnostics
    signal openImports
    signal openCallRecordings
    signal openCaptures
    signal openRadioReferenceAccount
    signal openLicenses

    // Issue #580: Main owns the one backup flow both Settings screens use; these
    // reach it, and the flow's last result comes back for the card.
    property string backupNotice: ""
    property bool backupNoticeProblem: false
    // The action the notice reports on ("export" or "restore"): it shows under
    // that action's row.
    property string backupNoticeAction: ""
    signal exportBackupRequested
    signal restoreBackupRequested
    signal cancelRestoreRequested

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    // Numeric advanced row: a mono field for a whole number from `minimum` to
    // `maximum`; anything else shows `rangeError` and is never reported.
    component ValueRow: Item {
        id: valueRow
        property string title: ""
        property string hint: ""
        property string unit: ""
        property alias text: valueInput.text
        property alias fieldObjectName: valueInput.objectName
        property int minimum: -2147483648
        property int maximum: 2147483647
        property string rangeError: qsTr("Enter a whole number.")
        property bool showDivider: true
        signal edited(string text)
        width: parent ? parent.width : 0
        height: valueInput.implicitHeight + 16
        PlexTextField {
            id: valueInput
            x: Theme.cardPadding
            y: 8
            width: parent.width - 2 * Theme.cardPadding
            label: valueRow.title
            hint: valueRow.hint
            unit: valueRow.unit
            mono: true
            inputMethodHints: Qt.ImhFormattedNumbersOnly
            error: /^-?[0-9]+$/.test(text) && Number(text) >= valueRow.minimum && Number(text) <= valueRow.maximum ? "" : valueRow.rangeError
            onEditingFinished: {
                if (!error.length)
                    screen.saveTyped(valueInput, valueRow.edited);
            }
        }
    }

    component DecimalRow: Item {
        id: decimalRow
        property string title: ""
        property string subtitle: ""
        property string unit: ""
        property alias text: decimalInput.text
        signal edited(string text)
        width: parent ? parent.width : 0
        height: decimalInput.implicitHeight + 16
        PlexTextField {
            id: decimalInput
            objectName: "hangtimePreferenceField"
            x: Theme.cardPadding
            y: 8
            width: parent.width - 2 * Theme.cardPadding
            label: decimalRow.title
            hint: decimalRow.subtitle
            unit: decimalRow.unit
            mono: true
            inputMethodHints: Qt.ImhFormattedNumbersOnly
            error: /^\d{1,2}(\.\d)?$/.test(text) && Number(text) <= 30 ? "" : qsTr("Enter seconds from 0 to 30, e.g. 2.0.")
            onEditingFinished: {
                if (!error.length)
                    screen.saveTyped(decimalInput, decimalRow.edited);
            }
        }
    }

    // Issue #708: notice lines inside a card, each a problem (alert) or a plain
    // note, closed by a divider when rows follow.
    component NoticeList: Column {
        id: noticeList
        property var notices: []
        width: parent ? parent.width : 0
        visible: notices.length > 0

        Column {
            x: Theme.cardPadding
            width: parent.width - 2 * Theme.cardPadding
            topPadding: 2
            bottomPadding: 12
            spacing: 6

            Repeater {
                model: noticeList.notices
                ReadableText {
                    required property var modelData
                    width: parent.width
                    text: modelData.text
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(12)
                    color: modelData.problem ? Theme.alert : Theme.textSecondary
                    Accessible.role: !reachable ? Accessible.Pane : (modelData.problem ? Accessible.AlertMessage : Accessible.StaticText)
                }
            }
        }

        Rectangle {
            x: Theme.cardPadding
            width: parent.width - Theme.cardPadding
            height: 1
            color: Theme.divider
        }
    }

    // Above the page, which can be scrolled to the setting.
    ReadableText {
        id: refusedLine
        objectName: "settingsRefused"
        x: Theme.screenPadding
        y: Theme.screenPadding
        width: parent.width - 2 * Theme.screenPadding
        // Settings that could not be read show as their defaults, which nobody chose.
        readonly property string problem: prefs.settingsProblem || ""
        visible: text.length > 0
        text: screen.refusedText.length > 0 ? screen.refusedText + (screen.refusedSent ? " " + qsTr("The running session was asked for your choice.") : "") : problem
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.alert
        Accessible.role: Accessible.AlertMessage
    }

    PlexFlickable {
        id: settingsScroll
        objectName: "settingsScroll"
        anchors.fill: parent
        anchors.topMargin: refusedLine.visible ? refusedLine.y + refusedLine.height : 0
        contentHeight: content.height + 2 * Theme.screenPadding
        clip: true

        Column {
            id: content

            x: (parent.width - width) / 2
            y: Theme.screenPadding
            width: Math.min(Theme.formWidth, parent.width - 2 * Theme.screenPadding)
            spacing: Theme.gap

            ReadableText {
                heading: true
                visible: screen.showTitle
                height: screen.showTitle ? implicitHeight : 0
                text: qsTr("Settings")
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(24)
                font.weight: Font.Bold
                font.letterSpacing: -0.24
                color: Theme.textPrimary
            }

            // APPEARANCE
            UiPanel {
                objectName: "settingsAppearanceCard"
                width: parent.width
                height: appearanceColumn.height + Theme.cardPadding + 4

                Column {
                    id: appearanceColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    // Inset by the card's padding; the toggle row below brings its own.
                    Column {
                        x: Theme.cardPadding
                        width: parent.width - 2 * Theme.cardPadding
                        spacing: 12

                        MicroLabel {
                            objectName: "settingsAppearanceHeader"
                            width: parent.width
                            wrapMode: Text.Wrap
                            text: qsTr("Appearance")
                        }

                        SegmentedControl {
                            width: parent.width
                            model: [qsTr("System"), qsTr("Light"), qsTr("Dark")]
                            currentIndex: prefs.appearance
                            onSelected: function (index) {
                                prefs.appearance = index;
                            }
                        }

                        ReadableText {
                            objectName: "settingsAppearanceNote"
                            width: parent.width
                            visible: prefs.appearance === 0
                            text: Desktop.text(qsTr("Follows your phone's dark mode schedule."), qsTr("Follows your computer's light or dark mode."))
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(12)
                            color: Theme.textSubdued
                            wrapMode: Text.Wrap
                        }
                    }

                    // Issue #901: denser rows across the app, so more fit on the screen.
                    ToggleRow {
                        objectName: "settingsCompactView"
                        title: qsTr("Compact view")
                        subtitle: qsTr("Fit more systems, scan lists and calls on the screen.")
                        checked: prefs.compactView
                        onToggled: function (state) {
                            prefs.compactView = state;
                        }
                    }
                }
            }

            // UNITS
            UiPanel {
                width: parent.width
                height: unitsColumn.height + Theme.cardPadding + 4

                Column {
                    id: unitsColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsUnitsHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Units")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    ToggleRow {
                        objectName: "metricUnitsToggle"
                        title: qsTr("Use metric units")
                        subtitle: prefs.metricUnits ? qsTr("Distances in kilometers (km)") : qsTr("Distances in miles (mi)")
                        checked: prefs.metricUnits
                        onToggled: function (state) {
                            prefs.metricUnits = state;
                        }
                    }
                }
            }

            // GPS ROAMING (#786): the site chooser's switch, beside the unit its
            // distances are in. Only where the platform has a location feed.
            UiPanel {
                objectName: "settingsRoamingCard"
                width: parent.width
                visible: siteRoaming.available
                height: roamingColumn.height + Theme.cardPadding + 4

                Column {
                    id: roamingColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsRoamingHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("GPS roaming")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    ToggleRow {
                        objectName: "roamingToggle"
                        title: qsTr("Use GPS roaming")
                        subtitle: qsTr("Switch to the nearest saved site of the system you are listening to as you move.")
                        checked: siteRoaming.enabled
                        showDivider: true
                        onToggled: function (state) {
                            siteRoaming.setEnabledByUser(state);
                        }
                    }

                    DisclosureRow {
                        objectName: "roamingMaxDistanceRow"
                        title: qsTr("Roam to sites within")
                        subtitle: Util.fmtDistanceSetting(prefs.roamingMaxDistanceKm, prefs.metricUnits)
                        showDivider: true
                        onTapped: screen.openRoamingChoices(title, prefs.roamingMaxDistanceChoices, prefs.roamingMaxDistanceKm, function (km) {
                            prefs.roamingMaxDistanceKm = km;
                        })
                    }

                    DisclosureRow {
                        objectName: "roamingMarginRow"
                        title: qsTr("Switch when another site is closer by")
                        subtitle: Util.fill(qsTr("%1 · Grows when your location is less precise, and needs readings over 20 seconds"), [Util.fmtDistanceSetting(prefs.roamingMarginKm, prefs.metricUnits)])
                        onTapped: screen.openRoamingChoices(title, prefs.roamingMarginChoices, prefs.roamingMarginKm, function (km) {
                            prefs.roamingMarginKm = km;
                        })
                    }

                    ReadableText {
                        objectName: "roamingNote"
                        width: parent.width - 2 * Theme.cardPadding
                        x: Theme.cardPadding
                        topPadding: 4
                        bottomPadding: 8
                        text: qsTr("Uses precise location while DSD-neo is on screen.")
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                    }
                }
            }

            // LISTENING
            UiPanel {
                width: parent.width
                height: listeningColumn.height + Theme.cardPadding + 4

                Column {
                    id: listeningColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsListeningHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Listening")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    Column {
                        width: parent.width
                        x: Theme.cardPadding
                        spacing: 6
                        ReadableText {
                            width: parent.width - 2 * Theme.cardPadding
                            text: qsTr("Audio output")
                            wrapMode: Text.Wrap
                            color: Theme.textPrimary
                            font.pixelSize: Theme.fontSize(14)
                            font.bold: true
                        }
                        ReadableText {
                            width: parent.width - 2 * Theme.cardPadding
                            text: decoderHost.audioRoute || qsTr("System default")
                            wrapMode: Text.Wrap
                            color: Theme.textSecondary
                            font.pixelSize: Theme.fontSize(14)
                        }
                    }

                    ToggleRow {
                        objectName: "persistTgLockoutsToggle"
                        title: qsTr("Save avoided talkgroups")
                        subtitle: qsTr("Applies to Avoid TG immediately, saving it to the talkgroup list. Off keeps avoids until stop or list reload, and the button reads Avoid TG. Skip is unaffected. Talkgroup-list edits still save.")
                        checked: screen.sessionRunning ? screen.liveLockoutPersistence : prefs.persistTgLockouts
                        enabled: screen.lockoutEditable
                        showDivider: true
                        onToggled: function (value) { screen.setLockoutPersistence(value); }
                    }

                    ReadableText {
                        objectName: "tgLockoutError"
                        width: parent.width - 2 * Theme.cardPadding
                        x: Theme.cardPadding
                        visible: text.length > 0
                        text: screen.lockoutError
                        wrapMode: Text.Wrap
                        color: Theme.textSecondary
                        font.pixelSize: Theme.fontSize(12)
                    }

                    OutlineButton {
                        objectName: "clearTemporaryTgAvoidsButton"
                        width: parent.width - 2 * Theme.cardPadding
                        x: Theme.cardPadding
                        visible: screen.sessionRunning && metrics.temporaryTgAvoidCount + metrics.callSkipCount > 0
                        enabled: screen.lockoutEditable
                        text: qsTr("Clear temporary avoids and call skips — current list (%1)").arg(Util.idText(metrics.temporaryTgAvoidCount + metrics.callSkipCount))
                        onClicked: {
                            screen.lockoutError = commands.clearTemporaryTgAvoids(metrics.tgPolicyContext)
                                ? "" : qsTr("Could not clear temporary avoids. Try again.");
                        }
                    }

                    ToggleRow {
                        objectName: "backgroundListeningToggle"
                        // A desktop window that closes ends the session.
                        visible: !Desktop.on
                        title: qsTr("Keep listening in background")
                        subtitle: qsTr("Notification controls are available when permission is allowed")
                        checked: prefs.backgroundListening
                        showDivider: decoderHost.screenPolicySupported || decoderHost.localDeviceBrokered
                        onToggled: function (state) {
                            prefs.backgroundListening = state;
                            var host = decoderHost;
                            if (state && typeof host.requestNotificationPermission === "function") {
                                prefs.notificationExplained = true;
                                host.requestNotificationPermission();
                            }
                        }
                    }

                    // WP-S2: opt-in applies only to hosts that broker local USB devices.
                    ToggleRow {
                        objectName: "autoStartOnAttachToggle"
                        visible: decoderHost.localDeviceBrokered
                        title: qsTr("Start when a dongle is attached")
                        subtitle: qsTr("Resume the last USB-receiver system or scan list")
                        checked: prefs.autoStartOnAttach
                        showDivider: decoderHost.screenPolicySupported
                        onToggled: function (state) {
                            prefs.autoStartOnAttach = state;
                        }
                    }

                    // Issue #574. Both rows are hidden where the host cannot honor
                    // them: a setting that persists but changes nothing reads as broken.
                    DisclosureRow {
                        objectName: "screenModeRow"
                        visible: decoderHost.screenPolicySupported
                        title: qsTr("Screen")
                        subtitle: screen.screenModeSubtitle
                        showDivider: screen.screenDelayShown
                        onTapped: screenChoices.open(title, screen.screenModeNames, function (index) {
                            prefs.screenMode = index;
                        })
                    }

                    DisclosureRow {
                        objectName: "screenDelayRow"
                        visible: screen.screenDelayShown
                        title: prefs.screenMode === 3 ? qsTr("Turn off after") : qsTr("Dim after")
                        subtitle: screen.screenDelayText(prefs.screenDelaySec)
                        onTapped: {
                            var seconds = prefs.screenDelayChoices;
                            screenChoices.open(title, seconds.map(function (value) {
                                return screen.screenDelayText(value);
                            }), function (index) {
                                prefs.screenDelaySec = seconds[index];
                            });
                        }
                    }
                }
            }

            // RECEIVER (issue #924): one receiver for every radio start while
            // it is set, chosen in its sheet.
            UiPanel {
                id: receiverPanel
                objectName: "settingsReceiverPanel"
                width: parent.width
                height: receiverColumn.height + Theme.cardPadding + 4

                Column {
                    id: receiverColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsReceiverHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Receiver · next start")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        id: receiverRow
                        objectName: "settingsReceiverRow"
                        readonly property var receiver: prefs.appReceiver || ({})
                        title: qsTr("Receiver")
                        subtitle: ReceiverText.summary(receiver)
                        // An answer once one is chosen, and a problem while damaged.
                        subtitleColor: receiver.damaged === true ? Theme.alert : ReceiverText.isSet(receiver) ? Theme.textSecondary : Theme.textSubdued
                        onTapped: receiverSheet.openEditor(receiverRow)
                    }

                    ReadableText {
                        objectName: "settingsReceiverRule"
                        width: parent.width - 2 * Theme.cardPadding
                        x: Theme.cardPadding
                        topPadding: 4
                        bottomPadding: 8
                        text: qsTr("Replaces each system's and scan list's receiver: source, serial, host, port, PPM, bias tee and Airspy settings. RTL gain and bandwidth stay with each system; Airspy gain comes from these settings. UDP, TCP audio and file systems keep their own.")
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                    }
                }
            }

            // DECODING
            UiPanel {
                width: parent.width
                height: decodingColumn.height + Theme.cardPadding + 4

                Column {
                    id: decodingColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsDecodingHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Decoding · next start")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    ToggleRow {
                        title: qsTr("Skip encrypted calls")
                        subtitle: qsTr("Enabled talkgroups can play when keys are usable. Explicit exclusions stay blocked.")
                        checked: prefs.skipEncrypted
                        showDivider: true
                        onToggled: function (state) {
                            prefs.skipEncrypted = state;
                        }
                    }

                    ToggleRow {
                        objectName: "relaxedCrcToggle"
                        title: qsTr("Relaxed CRC")
                        subtitle: qsTr("Applies right away, unlike the rest of this section, and at every start. Accepts control and data whose CRC check failed, and marks them. Needed for DMR RAS (Restricted Access to System) systems, except control and call headers that verify with the default RAS key. A CRC option in Extra decoder arguments wins.")
                        checked: screen.sessionRunning ? screen.liveRelaxedCrc : prefs.relaxedCrc
                        enabled: screen.relaxedCrcEditable
                        showDivider: !relaxedCrcNote.visible && !relaxedCrcErrorText.visible
                        onToggled: function (value) { screen.setRelaxedCrc(value); }
                    }

                    // A scan row with its own -F or --strict-crc decides for the channel
                    // on air: the switch edits the default beneath it.
                    ReadableText {
                        id: relaxedCrcNote
                        objectName: "relaxedCrcChannelNote"
                        width: parent.width - 2 * Theme.cardPadding
                        x: Theme.cardPadding
                        visible: screen.sessionRunning && metrics.relaxedCrcRowOverride === true
                        text: metrics.relaxedCrcEffective === true ? qsTr("This channel: On (scan row)") : qsTr("This channel: Off (scan row)")
                        wrapMode: Text.Wrap
                        color: Theme.textSecondary
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        bottomPadding: relaxedCrcErrorText.visible ? 4 : 12
                    }

                    ReadableText {
                        id: relaxedCrcErrorText
                        objectName: "relaxedCrcError"
                        width: parent.width - 2 * Theme.cardPadding
                        x: Theme.cardPadding
                        visible: text.length > 0
                        text: screen.relaxedCrcError
                        wrapMode: Text.Wrap
                        color: Theme.textSecondary
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        bottomPadding: 12
                    }

                    Rectangle {
                        x: Theme.cardPadding
                        width: parent.width - Theme.cardPadding
                        height: 1
                        visible: relaxedCrcNote.visible || relaxedCrcErrorText.visible
                        color: Theme.divider
                    }

                    ToggleRow {
                        title: qsTr("Auto tuner correction")
                        subtitle: qsTr("Fixes frequency drift on long runs")
                        checked: prefs.autoPpm
                        onToggled: function (state) {
                            prefs.autoPpm = state;
                        }
                    }

                    DecimalRow {
                        title: qsTr("Voice hang time")
                        subtitle: qsTr("Keeps a call's channel after voice stops. Also sets channel-scanning dwell (-Y); scan lists have separate dwell settings.")
                        unit: "s"
                        text: prefs.hangtimeSec.toFixed(1)
                        onEdited: function (value) {
                            prefs.hangtimeSec = Number(value);
                        }
                    }
                }
            }

            // CALL RECORDING (issue #708)
            UiPanel {
                width: parent.width
                height: recordingColumn.height + Theme.cardPadding + 4

                Column {
                    id: recordingColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsCallRecordingHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Call recording")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    ToggleRow {
                        objectName: "recordCallsToggle"
                        title: qsTr("Record calls")
                        subtitle: qsTr("Saves each call you hear so you can replay it from History")
                        checked: prefs.recordCalls
                        showDivider: true
                        onToggled: function (value) { screen.setRecordCalls(value); }
                    }

                    ToggleRow {
                        objectName: "recordUnknownOnlyToggle"
                        title: qsTr("Only unknown talkgroups")
                        subtitle: qsTr("Skip talkgroups in your talkgroup list")
                        checked: prefs.recordUnknownOnly
                        enabled: prefs.recordCalls
                        showDivider: true
                        onToggled: function (value) { screen.setRecordUnknownOnly(value); }
                    }

                    DisclosureRow {
                        objectName: "analogMaxGapRow"
                        title: qsTr("Analog pause hold")
                        subtitle: Util.pauseHoldOn(prefs.analogMaxGapMs) ? qsTr("%1 · Pauses up to this long stay in one recording").arg(Util.pauseHoldText(prefs.analogMaxGapMs)) : qsTr("Off · Each pause over 0.2 seconds starts a new recording")
                        enabled: prefs.recordCalls && !screen.analogMaxGapInExtras
                        showCaret: enabled
                        showDivider: !analogMaxGapExtrasNote.visible
                        onTapped: {
                            var holds = prefs.analogMaxGapChoices;
                            screenChoices.open(title, holds.map(function (ms) {
                                return Util.pauseHoldText(ms);
                            }), function (index) {
                                screen.setAnalogMaxGap(holds[index]);
                            });
                        }
                    }

                    NoticeList {
                        id: analogMaxGapExtrasNote
                        objectName: "analogMaxGapExtrasNote"
                        notices: screen.analogMaxGapInExtras ? [{text: qsTr("Extra decoder arguments set the pause hold (--analog-record-max-gap-ms) for every session, so this setting is not used."), problem: false}] : []
                    }

                    DisclosureRow {
                        objectName: "analogPrerollRow"
                        title: qsTr("NFM pre-roll")
                        subtitle: prefs.analogPrerollMs > 0 ? qsTr("%1 · Recordings start up to this much early").arg(Util.prerollText(prefs.analogPrerollMs)) : qsTr("Off · Recordings may miss a call's first word")
                        enabled: prefs.recordCalls && !screen.analogPrerollInExtras
                        showCaret: enabled
                        showDivider: !analogPrerollExtrasNote.visible && !sessionNoticeList.visible
                        onTapped: {
                            var prerolls = prefs.analogPrerollChoices;
                            screenChoices.open(title, prerolls.map(function (ms) {
                                return Util.prerollText(ms);
                            }), function (index) {
                                screen.setAnalogPreroll(prerolls[index]);
                            });
                        }
                    }

                    NoticeList {
                        id: analogPrerollExtrasNote
                        objectName: "analogPrerollExtrasNote"
                        notices: screen.analogPrerollInExtras ? [{text: qsTr("Extra decoder arguments set the pre-roll (--analog-record-preroll-ms) for every session, so this setting is not used."), problem: false}] : []
                    }

                    NoticeList {
                        id: sessionNoticeList
                        objectName: "recordingNotices"
                        notices: screen.recordingSessionNotices
                    }

                    DisclosureRow {
                        objectName: "recordingLimitRow"
                        title: qsTr("Storage limit")
                        subtitle: qsTr("%1 · Oldest recordings are removed first").arg(Util.limitText(prefs.recordingLimitMb))
                        showDivider: true
                        onTapped: {
                            var limits = prefs.recordingLimitChoices;
                            screenChoices.open(title, limits.map(function (mb) {
                                return Util.limitText(mb);
                            }), function (index) {
                                prefs.recordingLimitMb = limits[index];
                            });
                        }
                    }

                    NoticeList {
                        objectName: "recordingStoreNotices"
                        notices: screen.recordingStoreNotices
                    }

                    DisclosureRow {
                        objectName: "manageCallRecordingsRow"
                        title: qsTr("Manage call recordings")
                        subtitle: screen.recordingUsage
                        onTapped: screen.openCallRecordings()
                    }
                }
            }

            // I/Q CAPTURES (issue #940)
            UiPanel {
                width: parent.width
                height: captureColumn.height + Theme.cardPadding + 4

                Column {
                    id: captureColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsCapturesHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("I/Q captures")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        objectName: "captureLimitRow"
                        title: qsTr("Capture limit")
                        subtitle: qsTr("%1 · A capture stops growing there; listening goes on").arg(Util.iqLimitText(prefs.iqCaptureMaxMb))
                        showDivider: true
                        onTapped: {
                            var limits = prefs.iqCaptureLimitChoices;
                            screenChoices.open(title, limits.map(function (mb) {
                                return Util.iqLimitText(mb);
                            }), function (index) {
                                prefs.iqCaptureMaxMb = limits[index];
                            });
                        }
                    }

                    DisclosureRow {
                        id: manageCapturesRow
                        objectName: "manageCapturesRow"
                        title: qsTr("Manage I/Q captures")
                        subtitle: screen.captureNotice.length > 0 ? screen.captureNotice : screen.captureUsage
                        subtitleColor: screen.captureNotice.length > 0 && screen.captureNoticeProblem ? Theme.alert : Theme.textSubdued
                        // The usage moves with a capture under way: named at the readings' pace (SpeechPacer). A
                        // save's result waiting here is said as it is.
                        accessibleDescription: screen.captureNotice.length > 0 ? screen.captureNotice : captureUsageSpeech.spoken
                        onTapped: screen.openCaptures()
                        SpeechPacer {
                            id: captureUsageSpeech
                            shown: manageCapturesRow.navigationAllowed && manageCapturesRow.visible
                            step: typeof captures === "undefined" || !captures ? "" : String(captures.captureCount)
                            read: function () {
                                return manageCapturesRow.subtitle;
                            }
                        }
                    }
                }
            }

            // SIGNAL SEARCH (issue #1052): what its detection history keeps,
            // whichever limit is reached first.
            UiPanel {
                width: parent.width
                height: searchHistoryColumn.height + Theme.cardPadding + 4

                Column {
                    id: searchHistoryColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsSignalSearchHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Signal search")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        objectName: "searchHistoryRowsRow"
                        title: qsTr("Detections to keep")
                        subtitle: qsTr("%1 · Oldest detections are removed first").arg(Util.countText(prefs.searchHistoryRows))
                        showDivider: true
                        onTapped: {
                            var rows = prefs.searchHistoryRowChoices;
                            screenChoices.open(title, rows.map(function (count) {
                                return Util.countText(count);
                            }), function (index) {
                                prefs.searchHistoryRows = rows[index];
                            });
                        }
                    }

                    DisclosureRow {
                        objectName: "searchHistoryDaysRow"
                        title: qsTr("Detection age limit")
                        subtitle: prefs.searchHistoryDays > 0 ? qsTr("%1 · Older detections are removed").arg(Util.ageLimitText(prefs.searchHistoryDays)) : Util.ageLimitText(0)
                        onTapped: {
                            var days = prefs.searchHistoryDayChoices;
                            screenChoices.open(title, days.map(function (count) {
                                return Util.ageLimitText(count);
                            }), function (index) {
                                prefs.searchHistoryDays = days[index];
                            });
                        }
                    }
                }
            }

            // RADIO DEFAULTS (collapsible)
            UiPanel {
                width: parent.width
                height: advHeader.height + (screen.advancedOpen ? advColumn.height + 8 : 0) + Theme.cardPadding
                clip: true
                onHeightChanged: Qt.callLater(screen.revealPendingExtraArgs)

                Behavior on height {
                    NumberAnimation {
                        id: advancedHeightAnimation
                        duration: 150
                        // Its last step settles a reveal still waiting.
                        onRunningChanged: {
                            if (!running)
                                Qt.callLater(screen.revealPendingExtraArgs);
                        }
                        easing.type: Easing.OutCubic
                    }
                }

                Item {
                    id: advHeader

                    width: parent.width
                    height: Math.max(48, advancedLabel.implicitHeight + 24)

                    MicroLabel {
                        id: advancedLabel
                        objectName: "settingsRadioDefaultsHeader"
                        width: parent.width - 2 * Theme.cardPadding - 28
                        wrapMode: Text.Wrap
                        anchors.left: parent.left
                        anchors.leftMargin: Theme.cardPadding
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Radio defaults · next start")
                    }

                    Caret {
                        anchors.right: parent.right
                        anchors.rightMargin: Theme.cardPadding
                        anchors.verticalCenter: parent.verticalCenter
                        rotation: screen.advancedOpen ? 180 : 0
                        color: Theme.textSubdued

                        Behavior on rotation {
                            NumberAnimation {
                                duration: 150
                                easing.type: Easing.OutCubic
                            }
                        }
                    }

                    GatedTapHandler {
                        // Issue #718: folding hides the field being typed in;
                        // its composing word is committed and the edit
                        // finished first, so the row saves the whole value.
                        onAllowedTap: {
                            Navigation.commitComposing(true);
                            screen.advancedOpen = !screen.advancedOpen;
                        }
                    }
                }

                Column {
                    id: advColumn

                    anchors.top: advHeader.bottom
                    anchors.left: parent.left
                    anchors.right: parent.right
                    visible: screen.advancedOpen
                    spacing: 0

                    Item {
                        width: parent.width
                        height: settingsGain.height + 16

                        GainEditor {
                            id: settingsGain
                            x: Theme.cardPadding
                            y: 8
                            width: parent.width - 2 * Theme.cardPadding
                            title: qsTr("Tuner gain")
                            hint: qsTr("For RTL-SDR and RTL-TCP. Automatic adjusts the receiver gain for you.")
                            modeObjectName: "settingsGainMode"
                            fieldObjectName: "settingsGainDb"
                            hintObjectName: "settingsGainHint"
                            onModeSelected: function (mode) {
                                screen.chooseGainMode(mode);
                            }
                            onDraftEdited: function (text) {
                                settingsGain.manualText = text;
                                screen.gainEdited = true;
                            }
                            onCommitted: screen.commitGain()
                        }
                    }

                    // Issue #899: the squelch NFM and AM sessions start with.
                    Item {
                        width: parent.width
                        height: settingsSquelch.height + 16

                        SquelchEditor {
                            id: settingsSquelch
                            x: Theme.cardPadding
                            y: 8
                            width: parent.width - 2 * Theme.cardPadding
                            setting: prefs.squelch !== undefined ? prefs.squelch : Util.SQUELCH_DEFAULT
                            modeObjectName: "settingsSquelchMode"
                            marginObjectName: "settingsSquelchMargin"
                            hintObjectName: "settingsSquelchHint"
                            onChosen: function (setting) {
                                prefs.squelch = setting;
                            }
                        }
                    }

                    // What the engine runs: it holds the correction to +-200.
                    ValueRow {
                        title: qsTr("PPM correction")
                        hint: qsTr("For RTL-SDR and RTL-TCP")
                        fieldObjectName: "settingsPpm"
                        minimum: -200
                        maximum: 200
                        rangeError: qsTr("Enter a correction from -200 to 200 ppm.")
                        text: String(prefs.ppm)
                        onEdited: function (value) {
                            prefs.ppm = Number(value);
                        }
                    }

                    Item {
                        width: parent.width
                        height: settingsBandwidth.height + 16

                        BandwidthChoice {
                            id: settingsBandwidth
                            x: Theme.cardPadding
                            y: 8
                            width: parent.width - 2 * Theme.cardPadding
                            comboObjectName: "settingsBandwidth"
                            noteObjectName: "settingsBandwidthNote"
                            meaningShown: true
                            meaningObjectName: "settingsBandwidthMeaning"
                            value: prefs.bandwidthKhz
                            onChosen: function (khz) {
                                prefs.bandwidthKhz = khz;
                            }
                        }
                    }

                    ToggleRow {
                        objectName: "settingsBiasTee"
                        title: qsTr("Bias tee")
                        subtitle: qsTr("For RTL-SDR and RTL-TCP. Powers an external LNA.")
                        checked: prefs.biasTee
                        showDivider: true
                        onToggled: function (state) {
                            prefs.biasTee = state;
                        }
                    }

                    Item {

                        width: parent.width
                        height: settingsExtraArgs.implicitHeight + 20

                        PlexTextField {
                            id: settingsExtraArgs
                            objectName: "settingsExtraArgs"
                            x: Theme.cardPadding
                            y: 10
                            width: parent.width - 2 * Theme.cardPadding
                            text: prefs.extraArgs
                            label: qsTr("Extra decoder arguments")
                            placeholderText: qsTr("e.g. -C chan.csv -G group.csv")
                            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                            onEditingFinished: screen.saveTyped(settingsExtraArgs, function (typed) {
                                prefs.extraArgs = typed;
                            })
                        }
                    }
                }
            }

            // LIBRARIES
            UiPanel {
                width: parent.width
                height: importsColumn.height + Theme.cardPadding + 4

                Column {
                    id: importsColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsLibrariesHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Libraries")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        objectName: "settingsImportsRow"
                        title: qsTr("Imported files")
                        subtitle: qsTr("Channel maps, talkgroups, keys, band plans, radio IDs")
                        showDivider: decoderHost.fileBrowserSupported === true
                        onTapped: screen.openImports()
                    }

                    // Issue #830: only where the host has DSD-neo's file browser.
                    ToggleRow {
                        id: chooseFilesRow
                        objectName: "settingsChooseFilesInApp"
                        visible: decoderHost.fileBrowserSupported === true
                        title: qsTr("Choose files in DSD-neo")
                        subtitle: qsTr("Restore, CSV imports and replay files open DSD-neo's file browser instead of Android's picker")
                        checked: prefs.chooseFilesInApp === true
                        onToggled: function (state) {
                            prefs.chooseFilesInApp = state;
                        }
                    }
                }
            }

            // ACCOUNT
            UiPanel {
                width: parent.width
                visible: radioReference.available
                height: accountColumn.height + Theme.cardPadding + 4

                Column {
                    id: accountColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsAccountHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("Account")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        objectName: "settingsAccountRow"
                        title: qsTr("RadioReference")
                        // The fields the account screen asks for: a build
                        // that carries its own application key asks for none.
                        subtitle: radioReference.buildHasAppKey ? qsTr("Username and password") : qsTr("Username, password and application key")
                        onTapped: screen.openRadioReferenceAccount()
                    }
                }
            }

            // BACKUP
            UiPanel {
                width: parent.width
                height: backupColumn.height + Theme.cardPadding + 4

                Column {
                    id: backupColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsBackupHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: backup.shared || screen.whyOwnLists.length > 0 ? qsTr("Backup and lists") : qsTr("Backup")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        objectName: "settingsBackupExportRow"
                        title: qsTr("Export backup")
                        subtitle: qsTr("Encrypted file with your settings, systems, scan lists, imported files and keys")
                        // With its notice under it, the divider goes below the notice.
                        showDivider: !exportNoticeSlot.visible
                        onTapped: screen.exportBackupRequested()
                    }

                    // An export's notice, between its row and Restore's.
                    Item {
                        id: exportNoticeSlot
                        objectName: "settingsBackupExportNoticeSlot"
                        width: parent.width
                        height: backupNotice.height
                        visible: screen.backupNoticeAction === "export" && backupNotice.text.length > 0

                        Rectangle {
                            anchors.bottom: parent.bottom
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.leftMargin: Theme.cardPadding
                            height: 1
                            color: Theme.divider
                        }
                    }

                    // A restore replaces what a running session uses, so it waits
                    // for Stop; one already waiting finishes or is cancelled first.
                    // A backup job on the worker also shuts the row, but is no
                    // reason to stop listening.
                    DisclosureRow {
                        objectName: "settingsBackupRestoreRow"
                        readonly property bool available: backup.restoreAllowed && (backup.shared || !backup.restorePending)
                        enabled: available
                        showCaret: available
                        title: qsTr("Restore from backup")
                        subtitle: backup.shared ? qsTr("Adds to your lists, or replaces everything") : !backup.restoreAllowed && decoderHost.sessionActive ? qsTr("Stop listening to restore") : backup.restorePending ? qsTr("A restore is waiting to finish") : Desktop.text(qsTr("Replaces your setup on this phone"), qsTr("Replaces your setup on this computer"))
                        onTapped: screen.restoreBackupRequested()
                    }

                    // A restore's notice, under its row.
                    Item {
                        id: restoreNoticeSlot
                        objectName: "settingsBackupRestoreNoticeSlot"
                        width: parent.width
                        height: backupNotice.height
                        visible: screen.backupNoticeAction !== "export" && backupNotice.text.length > 0

                        // The flow's last result, in the slot of the action it reports on.
                        // Under the passphrase sheet it leaves the tree (ReadableText).
                        ReadableText {
                            id: backupNotice
                            objectName: "settingsBackupNotice"
                            parent: screen.backupNoticeAction === "export" ? exportNoticeSlot : restoreNoticeSlot
                            x: Theme.cardPadding
                            width: parent.width - 2 * Theme.cardPadding
                            visible: text.length > 0
                            bottomPadding: 10
                            text: screen.backupNotice
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(13)
                            color: screen.backupNoticeProblem ? Theme.alert : Theme.textSecondary
                            Accessible.role: !reachable ? Accessible.Pane : (screen.backupNoticeProblem ? Accessible.AlertMessage : Accessible.StaticText)
                        }
                    }

                    Column {
                        x: Theme.cardPadding
                        width: parent.width - 2 * Theme.cardPadding
                        visible: backup.restorePending
                        bottomPadding: 10
                        spacing: 10

                        // Once its apply has started, only the next start can finish it.
                        ReadableText {
                            objectName: "settingsBackupPendingNotice"
                            width: parent.width
                            text: backup.shared ? qsTr("A restore from %1 was never finished. Restore the backup again, or discard it.").arg(Qt.formatDate(new Date(backup.restorePendingSince), "MMM d, yyyy")) : backup.restoreCancellable ? qsTr("Restore is ready. Close DSD-neo and open it again to finish.") : Util.restorePartWayText()
                            wrapMode: Text.Wrap
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(13)
                            color: Theme.alert
                            Accessible.role: Accessible.AlertMessage
                        }

                        OutlineButton {
                            objectName: "settingsBackupCancelRestore"
                            visible: backup.shared || backup.restoreCancellable
                            width: parent.width
                            text: backup.shared ? qsTr("Discard") : qsTr("Cancel restore")
                            onClicked: screen.cancelRestoreRequested()
                        }
                    }

                    Column {
                        width: parent.width
                        visible: screen.whyOwnLists.length > 0
                        spacing: 14
                        bottomPadding: 10

                        Rectangle {
                            x: Theme.cardPadding
                            width: parent.width - Theme.cardPadding
                            height: 1
                            color: Theme.divider
                        }
                        ReadableText {
                            objectName: "settingsListsWhyOwn"
                            x: Theme.cardPadding
                            width: parent.width - 2 * Theme.cardPadding
                            text: screen.whyOwnLists
                            // It can name a folder.
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(13)
                            color: Theme.textSecondary
                        }
                    }

                    // The lists that the window shares with the terminal program.
                    Column {
                        objectName: "settingsSharedLists"
                        width: parent.width
                        visible: screen.sharesLists

                        Rectangle {
                            x: Theme.cardPadding
                            width: parent.width - Theme.cardPadding
                            height: 1
                            color: Theme.divider
                        }
                        DisclosureRow {
                            objectName: "settingsListsCommandRow"
                            title: qsTr("Your lists in a terminal")
                            subtitle: listsCopied.what === "command" ? qsTr("Command copied") : qsTr("%1 lists the same saved systems and scan lists").arg(screen.listsCommand)
                            showCaret: false
                            showDivider: true
                            onTapped: screen.copyOfLists("command", screen.listsCommand)
                        }
                        DisclosureRow {
                            objectName: "settingsListsFolderRow"
                            readonly property var others: screen.sharesLists ? libraryNotices.otherFolders : []
                            title: qsTr("Folder of your lists")
                            subtitle: listsCopied.what === "folder" ? qsTr("Folder copied") : screen.listsFolder + (others.length > 0 ? "\n" + qsTr("The recordings' folder is used with the lists in %1 too.").arg(others.join(", ")) : "")
                            showCaret: false
                            showDivider: leftOutRow.visible
                            onTapped: screen.copyOfLists("folder", screen.listsFolder)
                        }
                        DisclosureRow {
                            id: leftOutRow
                            objectName: "settingsLeftOutRow"
                            visible: screen.sharesLists && (libraryNotices.lost.length > 0 || libraryNotices.leftOut.length > 0 || libraryNotices.question.length > 0)
                            title: qsTr("What was left out")
                            subtitle: libraryNotices.question.length === 0 ? qsTr("Imports and files that are not among your saved systems") : libraryNotices.paused.length > 0 ? libraryNotices.paused : qsTr("Something of your lists was lost")
                            onTapped: leftOutSheet.show()
                        }
                    }
                }
            }

            // KEYBOARD (a desktop window)
            Loader {
                active: Desktop.on
                visible: active
                width: parent.width
                sourceComponent: SettingsShortcuts {}
            }

            // ABOUT & SUPPORT
            UiPanel {
                width: parent.width
                height: supportColumn.height + Theme.cardPadding + 4

                Column {
                    id: supportColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        objectName: "settingsSupportHeader"
                        width: parent.width
                        wrapMode: Text.Wrap
                        text: qsTr("About & support")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        objectName: "settingsDiagnosticsRow"
                        title: qsTr("Diagnostics")
                        subtitle: qsTr("Current process and previous-run tail; not crash/ANR capture")
                        showDivider: true
                        onTapped: screen.openDiagnostics()
                    }

                    DisclosureRow {
                        objectName: "settingsLicensesRow"
                        title: qsTr("Open source licenses")
                        showDivider: true
                        onTapped: screen.openLicenses()
                    }

                    DisclosureRow {
                        objectName: "settingsVersionRow"
                        title: qsTr("Version")
                        subtitle: versionCopied.running ? qsTr("Version copied") : screen.versionText + " · GPL-3.0"
                        showCaret: false
                        onTapped: {
                            if (decoderHost.copyText(screen.versionText))
                                versionCopied.restart();
                        }
                    }
                }
            }
        }
    }

    LeftOutSheet {
        id: leftOutSheet
    }

    // The Receiver row's sheet (issue #924).
    ReceiverSheet {
        id: receiverSheet
    }

    // The GPS roaming distance rows' choices.
    ChoiceSheet {
        id: roamingChoices
        objectName: "roamingChoices"
        choiceObjectNamePrefix: "roamingChoice"
    }

    // The Screen and delay rows' choices.
    ChoiceSheet {
        id: screenChoices
        objectName: "screenChoices"
        choiceObjectNamePrefix: "screenChoice"
    }
}
