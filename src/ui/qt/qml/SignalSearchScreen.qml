// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "ReceiverText.js" as ReceiverText
import "Util.js" as Util

Item {
    id: screen
    objectName: "signalSearchScreen"
    property var searchModel: null
    property bool sessionActive: false
    // Main sets this while the search stops for a handoff (Explore here, a
    // saved system): the screen says so and its controls are disabled until it
    // closes; Back cancels the handoff and gives them back.
    property bool leaving: false
    // With the controls disabled the screen itself holds focus, so Back still
    // reaches Main.
    onLeavingChanged: {
        if (leaving)
            forceActiveFocus();
    }
    // While a session runs, Back from anywhere on the screen is Main's session
    // policy (as requestClose() delegates it); nothing above the screen would
    // take a key a control left. Idle, the key goes on as before.
    Keys.onEscapePressed: function (event) {
        event.accepted = sessionActive || leaving;
        if (event.accepted)
            backRequested();
    }
    Keys.onBackPressed: function (event) {
        event.accepted = sessionActive || leaving;
        if (event.accepted)
            backRequested();
    }
    // Main binds this to its failure text (connection, USB access and
    // configuration failures, and a receiver that ended the search, worded
    // for this screen). Never assigned here: an assignment would replace
    // that binding, and no later failure would reach this screen, which covers
    // Home's banner.
    property string failure: ""
    // This screen's own refusal of a Start, Resume (searchModel.arm()) or
    // handoff, shown first until the next attempt or until Back closes it; the
    // host's failure, else the search's later message, then the model's error
    // and the store's lines follow it.
    property string localFailure: ""
    // Issue #909 (B3): a recording's problem its sheet could not show, as it
    // closed when the detection's last recording went; until the next
    // recordings sheet opens, or Back closes the screen.
    property string recordingFailure: ""
    property string sourceType: "usb"
    property string host: ""
    property int port: 1234
    // Issue #924: while an app receiver is set, a search starts on it: the
    // idle screen names it in place of the radio choice, and the range editor
    // offers its controls. A search the decoder owns keeps the receiver it
    // runs on (followSessionSource()).
    readonly property var appReceiver: prefs.appReceiver || ({})
    readonly property bool appReceiverSet: ReceiverText.isSet(appReceiver)
    readonly property string nextSourceType: {
        var receiver = appReceiver; // dependency: follow a change of receiver
        return sessionArgs.withAppReceiver({sourceType: sourceType}).sourceType || sourceType;
    }
    // The receiver the running session uses, copied from the decoder's options
    // snapshot (Main binds metrics.radioSource). Home seeds the source fields
    // only when it opens this screen; one reopened over a running search after
    // Activity recreation never passed through it. So while a search the decoder
    // owns runs, the fields follow its receiver: a paused range edit offers that
    // receiver's gain controls, and a stopped search restarts on it.
    property var sessionSource: ({})
    readonly property var status: searchModel ? searchModel.status : ({})
    readonly property var hit: status.hit || ({})
    readonly property int phase: status.phase || 0
    readonly property bool receiving: receivingIn(status)
    // Issue #782: what makes the search's moving lines worth hearing at once
    // (SpeechPacer): a new hit or a change of state. Between these the
    // channel count, the live level and the call details are re-read at most
    // every few seconds.
    readonly property string speechStep: [sessionActive, phase, receiving, status.identifying === true, status.pass || 0,
        status.rangeName || "", hit.id || "", hit.freqMHz || "", hit.confirmed === true, hit.protocol || ""].join("|")
    readonly property bool editable: !sessionActive || phase === 6
    readonly property bool ownedSession: sessionActive && !!status.owned
    // Issue #828: the session's own avoid list exists while a search runs or
    // is paused; a failed search (phase 7) has none, and refuses avoids.
    readonly property bool sessionAvoidsLive: sessionActive && phase !== 7
    // Issue #828: a span skipped because its measurements kept clipping. The
    // status keeps the warning after the search fails or stops, so it shows
    // only while the search runs or is paused, with the next step for that
    // phase and for the gain controls the range editor offers this radio.
    // The line is two sentences: what was skipped, naming the range (a range
    // with no name reads as one), then that advice. The message's speech step
    // holds the advice alone, so a name that changes each pass is heard at
    // the message's pace while the warning appearing, clearing or changing
    // phase is heard at once.
    readonly property bool overloadShown: sessionActive && !!status.overloaded && phase !== 0 && phase !== 7
    readonly property string overloadAdvice: !overloadShown ? "" : phase === 6
        ? (sourceType === "airspy" ? qsTr("Set a lower Airspy gain for the range, then Resume.") : qsTr("Lower the range's receiver gain, then Resume."))
        : (sourceType === "airspy" ? qsTr("Pause, then set a lower Airspy gain for the range.") : qsTr("Pause, then lower the range's receiver gain."))
    readonly property string overloadLine: !overloadShown ? "" : ((status.overloadRange || "").length > 0
        ? qsTr("Part of “%1” was skipped because the receiver is overloaded.").arg(status.overloadRange)
        : qsTr("Part of a range was skipped because the receiver is overloaded.")) + " " + overloadAdvice
    signal closed
    signal backRequested
    signal start(string sourceType, string host, int port, string frequency)
    // A Start refused before it reached Main: any start asked for earlier and
    // still waiting (for USB access) is no longer what this screen wants.
    signal startRefused
    // The settings were read at a start: the receiver is to be shown by them.
    signal settingsRead
    signal stop
    signal saveDetection(var hit)
    // Leave the search for an Explore session on a detection, or for a saved
    // system it matched; Main ends the search first.
    signal exploreDetection(var hit)
    signal startSavedSystem(string uid)
    // The saved systems a detection's matches name (Main's savedSystems).
    property var systems: typeof savedSystems !== "undefined" ? savedSystems : null
    // A sheet over the screen: the detection menu, a detection's recordings
    // (issue #809) or the History details one of them opened.
    readonly property bool menuOpen: detectionMenu.visible || recordingsSheet.visible || callDetails.visible
    function followSessionSource() {
        var source = sessionSource || {};
        if (!ownedSession || ["usb", "airspy", "rtltcp"].indexOf(source.sourceType) < 0)
            return;
        sourceType = source.sourceType;
        if (source.sourceType === "rtltcp") {
            host = source.host || "";
            setPort(source.port || 1234);
        }
    }
    // The port field keeps what was typed until told otherwise, so every
    // assignment from outside sets the field as well as the property.
    function setPort(value) {
        port = value;
        portField.text = String(value);
    }
    /** Fill the receiver as Home opens the screen; that is not an edit. */
    function seed(type, hostName, portNumber) {
        sourceType = Desktop.firstKind(type);
        host = hostName;
        setPort(portNumber);
        openedSource = sourceValue();
        resetView();
    }
    // The receiver as the screen opened (or as a stopped session left it):
    // closing while idle asks only once it differs.
    property string openedSource: ""
    function sourceValue() {
        var tcp = sourceType === "rtltcp";
        return JSON.stringify([sourceType, tcp ? host : "", tcp ? portField.text : ""]);
    }
    // What a start goes by, as the screen shows it.
    function shownValue() {
        return JSON.stringify([searchModel.ranges, appReceiverSet ? appReceiver : sourceValue()]);
    }
    onSessionActiveChanged: {
        if (!sessionActive)
            openedSource = sourceValue();
    }
    onSessionSourceChanged: followSessionSource()
    onOwnedSessionChanged: followSessionSource()
    Component.onCompleted: {
        showLists(visible);
        followSessionSource();
    }
    function requestClose() {
        if (sessionActive) {
            backRequested();
            return;
        }
        if (openedSource.length && sourceValue() !== openedSource) {
            discard.ask(function () {
                screen.localFailure = "";
                screen.recordingFailure = "";
                screen.closed();
            });
            return;
        }
        localFailure = "";
        recordingFailure = "";
        closed();
    }
    DiscardDialog {
        id: discard
    }
    /** Start a search on the screen's receiver: arm the ranges, then ask Main
     * to start the session. Main's retry of a failed search runs this too. */
    function startSearch() {
        if (!searchModel)
            return;
        // A-B1: an rtl_tcp server by the start's own endpoint rule, before the
        // ranges are armed: Number() read "1e3" as port 1000, and any host passed.
        var endpoint = sourceType === "rtltcp" && !appReceiverSet ? sessionArgs.endpointError(host, portField.text) : "";
        if (endpoint.length) {
            localFailure = endpoint;
            startRefused();
            return;
        }
        // Settings that nobody could read before: what is shown is a default,
        // and a search starts only on what was shown.
        if (prefs.settingsProblem) {
            var shown = shownValue();
            prefs.readSettings();
            if (!prefs.settingsProblem)
                settingsRead();
            if (prefs.settingsProblem || shown !== shownValue()) {
                localFailure = prefs.settingsProblem || qsTr("Your settings could only be read now. Check what is shown, then start again.");
                startRefused();
                return;
            }
        }
        var error = searchModel.arm();
        if (error.length) {
            localFailure = error;
            startRefused();
            return;
        }
        var ranges = searchModel.ranges.filter(function (r) { return r.enabled; });
        localFailure = "";
        // The port typed, checked above for rtl_tcp; while an app receiver is
        // set the field is hidden, so the remembered port goes, never NaN.
        var typedPort = parseInt(portField.text.trim(), 10);
        start(sourceType, host, appReceiverSet || isNaN(typedPort) ? port : typedPort, ranges[0].startMHz);
    }
    function act(action) {
        if (searchModel)
            searchModel.control(action, String(status.session || ""), String(hit.id || ""));
    }
    // ---- What the screen shows while a session runs ----
    // The range being searched, as the engine names it from its own
    // configuration: never the retained detection's, which can belong to an
    // earlier range, and a paused edit shows only once Resume applies it.
    // The range name alone gives way when the line would need more than its
    // lines, so the pass and channel count always show. The line count is
    // reserved from the width and the font scale alone: two, or three where
    // the widest pass, bounds and channel count with a shortened name would
    // not fit two (a narrow phone at the largest text).
    readonly property int statusLines: {
        var font = statusMetrics.font;
        var width = statusText.width - 1;
        if (width <= 0)
            return 2;
        var widest = [qsTr("Pass %1").arg("8888"), "…", Util.fill(qsTr("%1–%2 MHz"), ["8888.888888", "8888.888888"]),
                      Util.fill(qsTr("channel %1 of %2"), ["888888", "888888"])].join(" · ");
        return wrappedLines(widest, width) <= 2 ? 2 : 3;
    }
    readonly property string statusLine: {
        var font = statusMetrics.font;
        var pass = qsTr("Pass %1").arg(status.pass || 1);
        var channel = Util.fill(qsTr("channel %1 of %2"), [(status.channel || 0) + 1, status.count || 0]);
        var name = status.rangeName || "";
        if (name.length === 0)
            return [pass, channel].join(" · ");
        var bounds = Util.fill(qsTr("%1–%2 MHz"), [status.rangeStartMHz || "", status.rangeEndMHz || ""]);
        var width = statusText.width - 1;
        var lines = statusLines;
        // Before the measure is made every text reads as one line: that fit is
        // never kept, and the measure's readiness (read here, so the line
        // follows it) fits the line again once it is made (a screen built
        // with a search already running).
        if (!lineMeasure.ready)
            return fitStatusLine(pass, name, bounds, channel, width, lines);
        // A status update that changes none of these (a live level every
        // 250 ms) reuses the fit: no layout runs again.
        var key = [pass, name, bounds, channel, width, lines, font.family, font.pixelSize].join("\u0001");
        if (fitCache.status.key !== key) {
            fitCache.status.key = key;
            fitCache.status.value = fitStatusLine(pass, name, bounds, channel, width, lines);
        }
        return fitCache.status.value;
    }
    /** The status line for @p width and @p lines: the range name whole, or
     * shortened until the pass, bounds and channel count fit. */
    function fitStatusLine(pass, name, bounds, channel, width, lines) {
        var compose = function (n) { return [pass, n, bounds, channel].join(" · "); };
        if (width <= 0 || wrappedLines(compose(name), width) <= lines)
            return compose(name);
        var step = statusMetrics.advanceWidth("M");
        for (var budget = statusMetrics.advanceWidth(name) - step; budget > 0; budget -= step) {
            var shorter = statusMetrics.elidedText(name, Qt.ElideRight, budget);
            if (wrappedLines(compose(shorter), width) <= lines)
                return compose(shorter);
        }
        if (wrappedLines(compose("…"), width) <= lines)
            return compose("…");
        // Bounds wider than any a receiver tunes: the progress stays whole.
        return [pass, channel].join(" · ");
    }
    // The last fit of each line that updates while a search runs, by the
    // inputs that change it (never read by a binding: a cache, not state).
    // How many layouts wrappedLines() has run (tests).
    readonly property var measureTally: lineMeasure.tally
    readonly property var fitCache: ({status: {key: "", value: ""}, values: {key: "", value: ""}})
    /** Lines @p text takes at @p width in the status line's font, or in
     * @p metrics, as Qt lays out a plain Text.Wrap line of that width
     * (lineMeasure): a word exactly as wide as the line takes one line, and
     * a word wider than it breaks where Qt breaks it (issue #902 B10). */
    function wrappedLines(text, width, metrics) {
        var m = metrics || statusMetrics;
        // Read before the measure completes, a layout is not made yet; the
        // flag's change counts again.
        if (!lineMeasure.ready)
            return 1;
        // Layouts run, for the tests that check a live level runs none (a
        // plain object's field: no binding tracks it).
        lineMeasure.tally.layouts++;
        lineMeasure.font = m.font;
        lineMeasure.width = Math.max(0, width);
        lineMeasure.tally.lines = 0;
        lineMeasure.text = text;
        lineMeasure.forceLayout();
        return Math.max(1, lineMeasure.tally.lines);
    }
    // Bumped by every accepted live measurement, so a fresh reading of an
    // unchanged level still marks the cue.
    readonly property var liveSeq: status.liveSeq || 0
    readonly property bool liveShown: receiving && !!status.livePowerValid
    /** Whether @p s is receiving a detection: its hit is live and the phase is a visit's. */
    function receivingIn(s) {
        var h = s.hit || {};
        return sessionActive && !!h.id && h.id !== "0" && !h.ended && [2, 3, 4, 5].indexOf(s.phase || 0) >= 0;
    }
    readonly property int enabledRanges: searchModel ? searchModel.ranges.filter(function (r) { return r.enabled; }).length : 0
    // Ranges are setup: collapsed while a search runs, unless opened here;
    // paused or idle, they are what the screen is for and stay open.
    property bool rangesExpanded: false
    readonly property bool rangesShown: editable || rangesExpanded
    property int historyLimit: 5
    onHistoryLimitChanged: followHistoryWindow()
    onSearchModelChanged: followHistoryWindow()
    // Issue #1052: the model gives only the rows asked for. Hidden, none are:
    // each list handed to QML stays in memory until the engine collects it.
    function followHistoryWindow() {
        if (searchModel)
            searchModel.historyWindow = listsLive ? historyLimit : 0;
    }
    /** Back to how the screen first shows: on every open and every new session. */
    function resetView() {
        rangesExpanded = false;
        historyLimit = 5;
    }
    // How many detections are kept, and that the list stops at @p listed.
    function keptText(count, listed) {
        if (count > listed)
            return Util.fill(qsTr("%1 detections kept. The newest %2 can be listed here; the export has all of them."), [Util.countText(count), Util.countText(listed)]);
        return count === 1 ? qsTr("1 detection kept") : qsTr("%1 detections kept").arg(Util.countText(count));
    }
    readonly property string sessionKey: String(status.session || "")
    onSessionKeyChanged: resetView()
    // Issue #826 B1: whether the history and avoid lists follow their models:
    // the screen's visibility, set first thing as it changes, so the rows
    // freeze before resetView() runs on hide (a binding on `visible` could be
    // told after it and rebuild them while hidden).
    property bool listsLive: false
    // Shown, the rows are asked for before the lists go live; hidden, let go
    // once they are frozen: the lists never see the empty window.
    function showLists(shown) {
        if (shown && searchModel)
            searchModel.historyWindow = historyLimit;
        listsLive = shown;
        followHistoryWindow();
    }
    // Issue #902: the local day the history rows say their found times
    // against (Util.clockText()), and the recordings revision their counts
    // are read at. Both are frozen with the rows while the screen is hidden,
    // as the rows' heights read them: a midnight or a recording kept or
    // deleted meanwhile lands on show. With no saved systems there is no day,
    // and every time carries its date.
    property var shownDay: null
    property var shownRecordingsRevision: 0
    Binding {
        target: screen
        property: "shownDay"
        // Evaluated while `when` is false too.
        value: screen.systems && screen.systems.localDay ? screen.systems.localDay : null
        when: screen.listsLive
        restoreMode: Binding.RestoreNone
    }
    Binding {
        target: screen
        property: "shownRecordingsRevision"
        value: recordings.revision
        when: screen.listsLive
        restoreMode: Binding.RestoreNone
    }
    onVisibleChanged: {
        showLists(visible);
        if (!visible) {
            // Issue #826: a picker still out ends with the screen, as a
            // cancel; a file already being written finishes.
            exportPicker.cancel();
            resetView();
            return;
        }
        forgetHeardExportMessages();
        announceExportLater.restart();
    }
    // ---- Issue #826: exporting detections and avoids as CSV ----
    // One export at a time, from either button: pending from the press until
    // the picker backs out or the file is written. The model holds the rows it
    // took at the press under `exportToken`.
    property string exportKind: ""
    property int exportToken: 0
    property int exportCount: 0
    property string exportReference: ""
    readonly property bool exportPending: exportToken > 0
    // What the last export said, under the button that started it:
    // {text, error, heard}. `heard` once read out; a heard message is gone on
    // the next visit, an unheard one waits to be read.
    property var detectionsExportMessage: ({ text: "", error: false, heard: false })
    property var avoidsExportMessage: ({ text: "", error: false, heard: false })
    // Navigation.announce()'s record of what was read out.
    property string announced: ""
    property int announcements: 0
    readonly property bool avoidsExportShown: !!searchModel && ((searchModel.avoids || []).length > 0 || (sessionAvoidsLive && (searchModel.sessionAvoids || []).length > 0))
    function beginExport(kind) {
        if (!searchModel || exportPending)
            return;
        clearExportMessages();
        // Before the model takes any rows: a failure here leaves nothing held.
        var stamp = Qt.formatDateTime(new Date(systems.realtimeNowMs()), "yyyy-MM-dd");
        // The model takes the rows now; a list that changes later does not change the file.
        var prepared = searchModel.prepareExport(kind) || {};
        var token = Number(prepared.token) || 0;
        if (token <= 0) {
            if ((Number(prepared.count) || 0) === 0)
                setExportMessage(kind, kind === "detections" ? qsTr("No detections to export.") : qsTr("No avoids to export."), false);
            else
                setExportMessage(kind, qsTr("The avoid lists were changing. Try again."), true);
            return;
        }
        exportKind = kind;
        exportToken = token;
        exportCount = Number(prepared.count) || 0;
        exportReference = "";
        // Always a lowercase .csv: Android's save picker adds the type's own
        // extension to a name whose extension differs in case.
        exportPicker.suggestedName = (kind === "detections" ? qsTr("Signal search detections %1") : qsTr("Signal search avoids %1")).arg(stamp) + ".csv";
        exportPicker.open();
    }
    function exportPicked(reference) {
        if (!exportPending) {
            // Not wanted any more: nothing will write a Download-folder row.
            if (exportPicker.savedToDownloads)
                decoderHost.discardPendingDownload(reference);
            return;
        }
        var kind = exportKind, token = exportToken;
        exportReference = reference;
        if (searchModel.saveExport(token, reference))
            return;
        // Refused (a stale token, a write still running): the model has let
        // the Download-folder row go, and no result will follow.
        releaseExport(token);
        setExportMessage(kind, qsTr("The export couldn't be written. Try another location."), true);
    }
    function exportPickCancelled() {
        if (!exportPending)
            return;
        var token = exportToken;
        searchModel.discardExport(token);
        releaseExport(token);
    }
    function exportPickUnavailable(message) {
        if (!exportPending)
            return;
        var kind = exportKind;
        exportPickCancelled();
        setExportMessage(kind, message, true);
    }
    // Let go of export @p token, only while it is still the one held.
    function releaseExport(token) {
        if (token !== exportToken)
            return;
        exportKind = "";
        exportToken = 0;
        exportCount = 0;
        exportReference = "";
    }
    // SignalSearchModel::exportFinished(): a result for an export this screen
    // no longer holds changes nothing.
    function exportFinished(token, ok) {
        if (token <= 0 || token !== exportToken)
            return;
        var kind = exportKind, count = exportCount;
        // The Download folder's name for a save no picker took ("" otherwise).
        var saved = ok && exportPicker.savedToDownloads ? decoderHost.savedDocumentName(exportReference) : "";
        releaseExport(token);
        setExportMessage(kind, ok ? exportedText(kind, count, saved) : qsTr("The export couldn't be written. Try another location."), !ok);
    }
    // The name goes in last, so a % in it is never read as a place marker.
    function exportedText(kind, count, saved) {
        if (kind === "detections") {
            if (saved.length > 0)
                return count === 1 ? qsTr("Exported 1 detection to Download/DSD-neo as %1.").arg(saved)
                    : Util.fill(qsTr("Exported %1 detections to Download/DSD-neo as %2."), [Util.countText(count), saved]);
            return count === 1 ? qsTr("Exported 1 detection.") : qsTr("Exported %1 detections.").arg(Util.countText(count));
        }
        if (saved.length > 0)
            return count === 1 ? qsTr("Exported 1 avoid to Download/DSD-neo as %1.").arg(saved)
                : Util.fill(qsTr("Exported %1 avoids to Download/DSD-neo as %2."), [Util.countText(count), saved]);
        return count === 1 ? qsTr("Exported 1 avoid.") : qsTr("Exported %1 avoids.").arg(Util.countText(count));
    }
    function setExportMessage(kind, text, error) {
        var message = { text: text, error: error === true, heard: false };
        if (kind === "detections")
            detectionsExportMessage = message;
        else
            avoidsExportMessage = message;
        announceExportLater.restart();
    }
    function clearExportMessages() {
        setExportMessage("detections", "", false);
        setExportMessage("avoids", "", false);
    }
    function forgetHeardExportMessages() {
        if (detectionsExportMessage.heard)
            setExportMessage("detections", "", false);
        if (avoidsExportMessage.heard)
            setExportMessage("avoids", "", false);
    }
    // The line showing @p kind's message: the detections one lives in
    // whichever Recent detections Loader is active.
    function exportLine(kind) {
        if (kind === "avoids")
            return avoidsExportLine;
        var loader = sessionDetections.item ? sessionDetections : idleDetections;
        return loader.item ? (loader.item as RecentDetections).exportLine : null;
    }
    // Each message is read out once, as StoreNoticeCard.announceNew() reads
    // its notices: only while its line is on the visible screen with nothing
    // over it. One that arrives while the screen is hidden or under a sheet
    // is read when the line can be reached; a rebuilt line (a Loader swap)
    // never reads a heard one again.
    function announceExport() {
        for (var kind of ["detections", "avoids"]) {
            var message = kind === "detections" ? detectionsExportMessage : avoidsExportMessage;
            var line = exportLine(kind);
            if (message.heard || !message.text.length || !visible || !line || !Navigation.allows(line) || !line.visible)
                continue;
            if (Navigation.announce(screen, line, message.text)) {
                if (kind === "detections")
                    detectionsExportMessage = Object.assign({}, message, { heard: true });
                else
                    avoidsExportMessage = Object.assign({}, message, { heard: true });
            }
        }
    }
    readonly property bool exportLinesReachable: Navigation.allows(screen)
    onExportLinesReachableChanged: announceExportLater.restart()
    // Once every binding has the new message; a Timer, which dies with the
    // screen, rather than Qt.callLater.
    Timer {
        id: announceExportLater
        interval: 0
        onTriggered: screen.announceExport()
    }
    Connections {
        target: screen.searchModel
        ignoreUnknownSignals: true
        function onExportFinished(token, ok) {
            screen.exportFinished(token, ok);
        }
    }
    DocumentPicker {
        id: exportPicker
        objectName: "searchExportPicker"
        mode: "save"
        mimeType: "text/csv"
        nameFilters: [qsTr("CSV files") + " (*.csv)"]
        defaultSuffix: "csv"
        onAccepted: function (reference, displayName) {
            screen.exportPicked(reference);
        }
        onRejected: screen.exportPickCancelled()
        onUnavailable: function (reason, message) {
            screen.exportPickUnavailable(message);
        }
    }
    onLiveSeqChanged: {
        // Read from status itself: `receiving` and liveShown may not have
        // caught up with an update that brought the hit and its first
        // measurement together.
        if (receivingIn(status) && status.livePowerValid)
            liveCue.mark();
    }
    readonly property string phaseLine: [qsTr("Stopped"), (status.rangeName || "").length > 0 ? qsTr("Searching %1…").arg(status.rangeName) : qsTr("Searching…"), qsTr("Tuning…"), qsTr("Trying digital identification…"), qsTr("Listening"), qsTr("Held"), qsTr("Paused"), qsTr("Search error")][phase] || ""
    // The panel's one identification line is short enough for a phone; the
    // full phrase is its accessible name.
    readonly property bool unresolvedShown: receiving && phase !== 2 && !hit.confirmed && !(phase === 3 || status.identifying) && !!hit.unresolved
    readonly property string identificationLine: leaving ? qsTr("Stopping the search…") : !receiving ? phaseLine : phase === 2 ? qsTr("Tuning to detection…") : hit.confirmed ? hit.protocol + qsTr(" · confirmed") : phase === 3 || status.identifying ? qsTr("Trying digital identification…") : hit.unresolved ? qsTr("NFM · digital unresolved") : hit.am ? qsTr("AM monitoring") : qsTr("NFM monitoring")
    readonly property string identificationFull: !leaving && unresolvedShown ? qsTr("NFM monitoring · digital identification unresolved") : identificationLine
    readonly property var knownNames: hit.knownNames || ((hit.knownLabel || "").length > 0 ? [hit.knownLabel] : [])
    /** A detection's details in reading order: its site, access code and
     * tone, the call (slot, target, source), then the call's encryption. All
     * but the tone are checked signalling; the tone is what the analog
     * monitor heard (the last tone held for 1 s, or the latest lock when
     * none was). */
    function detailText(h) {
        return [h.site || "", h.access || "", h.tone || "", h.slot > 0 ? qsTr("Slot %1").arg(h.slot) : "", h.targetText || (h.target ? qsTr("Target %1").arg(h.target) : ""), h.sourceText || (h.source ? qsTr("Source %1").arg(h.source) : ""), h.crypt || ""].filter(function (s) { return s.length > 0; }).join(" · ");
    }
    /** @p text to show wrapped: every space inside a value is made
     * non-breaking, so lines break only after a " · " and a value ("SYS
     * 1183", "KID 0001") never splits, nor does a line start with a
     * separator. Qt may still break a line after a hyphen inside a value
     * ("North-" / "West"). A value wider than @p width in @p metrics with the
     * separator it carries keeps its spaces and wraps at its words (kept
     * whole, the line would break inside it, before that separator); with no
     * @p metrics every value is kept whole. Line breaks stay. Screen readers
     * get the plain text. */
    function keepValues(text, width, metrics) {
        return text.split("\n").map(function (line) {
            var values = line.split(" · ");
            return values.map(function (value, i) {
                var carried = i + 1 < values.length ? value + " ·" : value;
                return metrics && metrics.advanceWidth(carried) > width ? value : value.replace(/ /g, "\u00a0");
            }).join("\u00a0· ");
        }).join("\n");
    }
    /** @p values joined for @p lines lines of @p width (keepValues() text,
     * its lines counted as Qt lays them out, wrappedLines()): all of them, or
     * as many leading ones as fit followed by "…", or the first value alone
     * when it fits but not with "…", so a value is never cut. Only a first
     * value that alone needs more lines is left to the Text's own elision.
     * The last fit is reused while its inputs stay the same (fitCache). */
    function fitValues(values, width, lines, metrics) {
        // Never kept before the measure is made (see statusLine); the
        // readiness is read here, so a binding that calls this follows it.
        if (!lineMeasure.ready)
            return fitValuesUncached(values, width, lines, metrics);
        var m = metrics || statusMetrics;
        var key = [values.join("\u0002"), width, lines, m.font.family, m.font.pixelSize, m.font.weight].join("\u0001");
        if (fitCache.values.key !== key) {
            fitCache.values.key = key;
            fitCache.values.value = fitValuesUncached(values, width, lines, metrics);
        }
        return fitCache.values.value;
    }
    function fitValuesUncached(values, width, lines, metrics) {
        var all = keepValues(values.join(" · "), width, metrics);
        if (width <= 0 || wrappedLines(all, width, metrics) <= lines)
            return all;
        for (var k = values.length - 1; k > 0; --k) {
            var shown = keepValues(values.slice(0, k).concat(["…"]).join(" · "), width, metrics);
            if (wrappedLines(shown, width, metrics) <= lines)
                return shown;
        }
        if (values.length > 1) {
            var first = keepValues(values[0], width, metrics);
            if (wrappedLines(first, width, metrics) <= lines)
                return first;
        }
        return all;
    }
    // The Now panel's actions. "Hold" and "Release Hold" share one cell, so a
    // Hold toggle never reflows the grid; `labels` lists every label a cell can
    // show, and the widest of them sizes every cell.
    readonly property var actionCells: [
        { name: "searchHold", label: phase === 5 ? qsTr("Release Hold") : qsTr("Hold"), labels: [qsTr("Hold"), qsTr("Release Hold")], action: 3 },
        { name: "searchSkip", label: qsTr("Skip"), action: 4 },
        { name: "searchAvoidSession", label: qsTr("Avoid this session"), action: 5 },
        { name: "searchAvoidPermanent", label: qsTr("Avoid permanently"), action: 6 },
        { name: "searchSave", label: qsTr("Save as system"), save: true },
        { name: "searchMore", label: qsTr("More"), more: true, accessibleName: qsTr("More actions for this detection") }
    ]
    /** The saved systems @p h matched, once each, in match order: the ones still saved. */
    function savedTargets(h) {
        var seen = {}, found = [];
        for (var match of (h.matches || [])) {
            var uid = String(match.systemUid || "");
            if (!uid.length || seen[uid] || !systems)
                continue;
            seen[uid] = true;
            var system = systems.getByUid(uid);
            if (system && system.uid)
                found.push({ uid: uid, name: system.name || qsTr("Saved system"), avoided: !!system.avoidSite });
        }
        return found;
    }
    /** How many recordings detection @p h kept (issue #809), read again each
     * time the store's recordings change while the screen shows (issue #902:
     * shownRecordingsRevision); 0 for no detection. */
    function recordingCount(h) {
        var revision = screen.shownRecordingsRevision;
        var key = String(h.recordingKey || "");
        return key.length > 0 ? recordings.recordingCountForDetection(key) : 0;
    }
    function recordingCountText(count) {
        return count === 1 ? qsTr("1 recording") : qsTr("%1 recordings").arg(Util.countText(count));
    }
    /** A history row's recordings action (issue #809): Recordings with their
     * count when it kept any, opening them (it plays nothing by itself, so a
     * screen reader announcing the sheet is not talked over). */
    function recordingsAction(h) {
        var count = recordingCount(h);
        return count > 0 ? [{ text: qsTr("Recordings (%1)").arg(Util.countText(count)), key: "recordings", objectName: "searchActionRecordings" }] : [];
    }
    /** With none kept while Record calls is off, the action is offered last,
     * disabled, saying how later detections keep their audio. None with
     * Record calls on means nothing was decoded to record (an RF-only
     * detection): no action. */
    function recordingsHint(h) {
        return prefs.recordCalls || recordingCount(h) > 0 ? [] : [{ text: qsTr("Recordings"), key: "recordings", objectName: "searchActionRecordings", enabled: false,
            description: qsTr("Record calls is off. Turn it on in Settings to keep the audio of later detections.") }];
    }
    /** What can be done with detection @p h: leaving for it from the Now
     * panel's More, or everything from its history row (@p all), its
     * recordings first when it kept any. */
    function detectionActions(h, all) {
        var items = all ? recordingsAction(h) : [];
        // A detection made on a receiver the app cannot open, or confirmed as
        // a protocol this build does not decode, is neither explored nor
        // saved, and says why (issue #748 B18, B6).
        var refusal = h.handoffRefusal || "";
        items.push({ text: qsTr("Explore here"), key: "explore", objectName: "searchActionExplore", enabled: !refusal, description: refusal });
        var targets = savedTargets(h);
        for (var i = 0; i < targets.length; ++i) {
            var target = targets[i];
            items.push({ text: qsTr("Start “%1”").arg(target.name), key: "start", uid: target.uid, objectName: "searchActionStart" + i, enabled: !target.avoided,
                description: target.avoided ? qsTr("Avoided; remove the avoid in its site list to start it") : "" });
        }
        if (!all)
            return items;
        items.push({ text: qsTr("Save as system"), key: "save", objectName: "searchActionSave", enabled: !refusal, description: refusal });
        // A permanent avoid is excluded already: avoiding it this session too
        // would do nothing (issue #828).
        // Issue #902 B8: for the session running as the menu opened, which it
        // acts on; disabled, saying so, once that session ends, fails or gives
        // way to another while the menu is open.
        if (ownedSession && phase !== 0 && sessionAvoidsLive && !permanentlyAvoided(h))
            items.push({ text: qsTr("Avoid this session"), key: "avoidSession", objectName: "searchActionAvoidSession",
                enabled: function () { return screen.menuSessionLive(); },
                description: function () { return screen.menuSessionLive() ? "" : qsTr("That search session has ended."); } });
        if (permanentlyAvoided(h))
            items.push({ text: qsTr("Remove permanent avoid"), key: "removePermanent", objectName: "searchActionRemovePermanent" });
        else
            items.push({ text: qsTr("Avoid permanently"), key: "avoidPermanent", objectName: "searchActionAvoidPermanent" });
        return items.concat(recordingsHint(h));
    }
    function hitHz(h) {
        return Number(h.frequency) || Math.round(Number(h.freqMHz || 0) * 1e6);
    }
    function permanentlyAvoided(h) {
        var hz = hitHz(h);
        return !!searchModel && (searchModel.avoids || []).some(function (f) { return Number(f) === hz; });
    }
    // Whether the session the detection menu opened in still runs, owned,
    // with its avoid list (issue #902 B8).
    function menuSessionLive() {
        return detectionMenu.session.length > 0 && String(status.session || "") === detectionMenu.session && ownedSession && phase !== 0 && sessionAvoidsLive;
    }
    /** "462.5625 MHz · 14:32:05": detection @p h's frequency and, when it
     * has one, the time it was found (issue #902), as its row says it on
     * @p day. */
    function detectionName(h, day) {
        var mhz = qsTr("%1 MHz").arg(Util.mhzText(hitHz(h)));
        var at = Util.clockText(h.started, day);
        return at.length > 0 ? mhz + " · " + at : mhz;
    }
    function openDetectionMenu(h, all) {
        detectionMenu.target = Object.assign({}, h);
        detectionMenu.session = String(status.session || "");
        detectionMenu.actions = detectionActions(h, all);
        detectionMenu.open();
    }
    FontMetrics { id: statusMetrics; font.family: Theme.sans; font.pixelSize: Theme.fontSize(13) }
    FontMetrics { id: frequencyMetrics; font.family: Theme.mono; font.pixelSize: Theme.fontSize(28) }
    FontMetrics { id: strengthMetrics; font.family: Theme.mono; font.pixelSize: Theme.fontSize(14) }
    FontMetrics { id: identificationMetrics; font.family: Theme.sans; font.pixelSize: Theme.fontSize(16) }
    FontMetrics { id: detailMetrics; font.family: Theme.sans; font.pixelSize: Theme.fontSize(14) }
    FontMetrics { id: historyMetrics; font.family: Theme.sans; font.pixelSize: Theme.fontSize(13) }
    FontMetrics { id: actionMetrics; font.family: Theme.sans; font.pixelSize: Theme.fontSize(15); font.weight: Font.DemiBold }
    // wrappedLines()'s layout: never drawn, and read through the lines it
    // lays out (tally) rather than lineCount, which a binding would track
    // and every other measurement would change under it, a binding loop.
    Text {
        id: lineMeasure
        property bool ready: false
        readonly property var tally: ({lines: 0, layouts: 0})
        visible: false
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        Accessible.ignored: true
        onLineLaidOut: function (line) {
            tally.lines = line.number + 1;
        }
        Component.onCompleted: ready = true
    }
    Rectangle { anchors.fill: parent; color: Theme.bg }
    Column {
        id: header
        // The menu's rows take passive taps: nothing under it may take one too.
        enabled: !screen.menuOpen && !screen.leaving
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        spacing: 8
        Row {
            width: parent.width
            spacing: 12
            // A desktop has nothing behind a running search: Stop ends it.
            IconButton { objectName: "searchBack"; visible: !Desktop.on || !screen.sessionActive; icon: "back"; accessibleName: qsTr("Back"); onClicked: screen.requestClose() }
            ReadableText {
                heading: true
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Signal search")
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(22)
                font.weight: Font.Bold
                color: Theme.textPrimary
            }
        }
        // While a session runs: where the search is. Its lines (statusLines) are
        // always kept for it, so a longer range name or channel count never
        // moves the page. Idle, the slot is the text's own height: its height,
        // not implicitHeight, whose getter lays out pending text and changes
        // itself under the binding reading it (a binding loop).
        Item {
            width: parent.width
            height: screen.sessionActive ? screen.statusLines * Math.ceil(statusMetrics.lineSpacing) : statusText.height
            Text {
                id: statusText
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: statusText.Accessible.focusable
                objectName: "searchStatusLine"
                width: parent.width
                text: screen.sessionActive ? screen.statusLine : qsTr("Find strong signals across your frequency ranges")
                // The range name is typed: drawn as written, never as markup.
                textFormat: Text.PlainText
                color: Theme.textSecondary
                font.family: Theme.sans
                font.pixelSize: screen.sessionActive ? Theme.fontSize(13) : Theme.fontSize(15)
                wrapMode: Text.Wrap
                maximumLineCount: screen.sessionActive ? screen.statusLines : 1000
                elide: Text.ElideRight
                Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                // Gated as every node a screen reader reaches is: behind an
                // open sheet it leaves the tree (issue #828).
                readonly property bool navigationAllowed: Navigation.allows(statusText)
                Accessible.ignored: !navigationAllowed || !visible
                Accessible.name: statusSpeech.spoken
                Accessible.focusable: navigationAllowed && visible
                SpeechPacer {
                    id: statusSpeech
                    shown: statusText.navigationAllowed && statusText.visible
                    step: screen.speechStep
                    read: function () {
                        return statusText.text;
                    }
                }
            }
        }
    }
    PlexFlickable {
        id: scroll
        objectName: "searchScroll"
        anchors.top: header.bottom
        anchors.topMargin: Theme.gap
        anchors.bottom: footer.top
        anchors.bottomMargin: Theme.gap
        anchors.left: parent.left
        anchors.right: parent.right
        contentHeight: content.height + Theme.gap
        clip: true
        enabled: !screen.menuOpen && !screen.leaving
        Column {
            id: content
            x: (parent.width - width) / 2
            width: Math.min(Theme.formWidth, parent.width - 2 * Theme.screenPadding)
            spacing: Theme.gap
            // The message sits above the setup while idle; while a session runs
            // it moves under the Now panel, so a refusal that appears or clears
            // as a detection arrives never moves the panel.
            Item {
                id: idleMessageSlot
                objectName: "searchIdleMessageSlot"
                width: parent.width
                height: searchMessage.height
                visible: !screen.sessionActive && searchMessage.text.length > 0
            }
            Column {
                width: parent.width
                visible: !screen.sessionActive
                spacing: 12
                ReadableText { heading: true; text: qsTr("Radio"); color: Theme.textPrimary; font.family: Theme.sans; font.pixelSize: Theme.fontSize(17); font.weight: Font.DemiBold }
                ReadableText {
                    objectName: "searchReceiverLine"
                    width: parent.width
                    visible: screen.appReceiverSet
                    text: ReceiverText.startsLine(screen.appReceiver)
                    color: Theme.textSecondary
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(14)
                }
                ReadableText {
                    objectName: "searchNoReceiver"
                    width: parent.width
                    visible: !Desktop.hasReceiver
                    text: Desktop.noReceiverText
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(14)
                    color: Theme.alert
                }
                Flow {
                    width: parent.width
                    visible: !screen.appReceiverSet
                    spacing: 10
                    Repeater {
                        model: [{ key: "usb", label: qsTr("USB dongle") }, { key: "airspy", label: "Airspy" }, { key: "rtltcp", label: "RTL-TCP" }]
                        DecodeChip {
                            required property var modelData
                            objectName: "searchSource_" + modelData.key
                            // A running session's receiver shows whatever it is.
                            visible: Desktop.opens(modelData.key) || selected
                            text: modelData.label
                            selected: screen.sourceType === modelData.key
                            onClicked: screen.sourceType = modelData.key
                        }
                    }
                }
                PlexTextField { id: hostField; width: parent.width; visible: screen.sourceType === "rtltcp" && !screen.appReceiverSet; label: qsTr("Host"); text: screen.host; onTextChanged: screen.host = text }
                PlexTextField { id: portField; objectName: "searchPort"; width: parent.width; visible: screen.sourceType === "rtltcp" && !screen.appReceiverSet; label: qsTr("Port"); text: String(screen.port); inputMethodHints: Qt.ImhDigitsOnly }
                ReadableText {
                    width: parent.width
                    text: qsTr("RF strength is not a distance measurement. Search uses one radio; each detection is identified, then monitored before searching continues.")
                    color: Theme.textSecondary
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(14)
                }
            }
            // ---- Now: what is on the air, and what to do with it ----
            // Present for the whole session at one height, a function of width
            // and font scale only: every line keeps its own fixed height (empty
            // or not), and the actions keep their space while hidden, so the
            // page below never moves as detections come and go.
            UiPanel {
                id: nowPanel
                objectName: "searchNowPanel"
                width: parent.width
                height: nowColumn.height + 2 * Theme.cardPadding
                visible: screen.sessionActive
                Column {
                    id: nowColumn
                    x: Theme.cardPadding
                    y: Theme.cardPadding
                    width: parent.width - 2 * Theme.cardPadding
                    spacing: 6
                    Text {
                        id: searchFrequencyText
                        // Issue #902: its reach for the keyboard (PressGate).
                        readonly property bool inReach: searchFrequencyText.Accessible.focusable
                        objectName: "searchFrequency"
                        width: parent.width
                        height: Math.ceil(frequencyMetrics.lineSpacing)
                        // Between detections the slot says what it is for, in
                        // the sans face so it never reads as a frequency.
                        text: screen.receiving ? (screen.hit.freqMHz || "") + " MHz" : qsTr("Waiting for a signal")
                        color: screen.receiving ? Theme.textPrimary : Theme.textSecondary
                        font.family: screen.receiving ? Theme.mono : Theme.sans
                        font.pixelSize: Theme.fontSize(28)
                        // Every digit of a frequency matters: it shrinks to fit
                        // rather than eliding.
                        fontSizeMode: Text.HorizontalFit
                        minimumPixelSize: Theme.fontSize(14)
                        verticalAlignment: Text.AlignVCenter
                        Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                        // Each line of the panel is gated as every node a screen
                        // reader reaches is: behind an open sheet (a detection's
                        // menu) it leaves the tree and holds no name, rather than
                        // being lifted over the covered panel (issue #828).
                        readonly property bool navigationAllowed: Navigation.allows(searchFrequencyText)
                        Accessible.ignored: !navigationAllowed || !visible
                        Accessible.focusable: navigationAllowed && visible
                        Accessible.name: !navigationAllowed || !visible ? "" : text
                    }
                    Item {
                        id: strengthSlot
                        width: parent.width
                        // One line, or two where the widest reading would not fit
                        // one at this width and font scale: a level is never cut
                        // off, and the height still depends on nothing else.
                        readonly property real textWidth: width - liveCue.width - 8
                        readonly property int lines: {
                            // advanceWidth() is a call, which a binding does not
                            // track: reading the font re-measures on a scale change.
                            var font = strengthMetrics.font;
                            return strengthMetrics.advanceWidth(Util.fill(qsTr("Now %1 · detected %2 dBFS"), ["-100.0", "-100.0"])) <= textWidth ? 1 : 2;
                        }
                        height: lines * Math.ceil(strengthMetrics.lineSpacing)
                        // Marks each fresh live measurement: the level of a steady
                        // carrier can read the same for a long time.
                        Rectangle {
                            id: liveCue
                            objectName: "searchLiveCue"
                            property int marks: 0
                            function mark() {
                                marks++;
                                pulse.restart();
                            }
                            width: 7
                            height: 7
                            radius: 3.5
                            // Beside the first line, where "Now" is.
                            y: (Math.ceil(strengthMetrics.lineSpacing) - height) / 2
                            visible: screen.liveShown
                            color: Theme.cyan
                            opacity: 0.4
                            Accessible.ignored: true
                            SequentialAnimation {
                                id: pulse
                                NumberAnimation { target: liveCue; property: "opacity"; to: 1.0; duration: 50 }
                                NumberAnimation { target: liveCue; property: "opacity"; to: 0.4; duration: 170; easing.type: Easing.OutCubic }
                            }
                        }
                        Text {
                            id: strengthText
                            // Issue #902: its reach for the keyboard (PressGate).
                            readonly property bool inReach: strengthText.Accessible.focusable
                            objectName: "searchStrength"
                            // The cue's slot is kept for the whole visit, so the
                            // text does not move as a live level comes and goes.
                            x: screen.receiving ? liveCue.width + 8 : 0
                            width: strengthSlot.textWidth
                            // Both levels, nothing else: the range is in the status
                            // line and in the accessible description.
                            text: !screen.receiving ? "" : screen.status.livePowerValid ? Util.fill(strengthSlot.lines > 1 ? qsTr("Now %1 dBFS\ndetected %2 dBFS") : qsTr("Now %1 · detected %2 dBFS"), [Util.fixed(screen.status.livePower, 1), Util.fixed(screen.hit.power || 0, 1)]) : Util.fixed(screen.hit.power || 0, 1) + qsTr(" dBFS")
                            color: Theme.textSecondary
                            font.family: Theme.mono
                            font.pixelSize: Theme.fontSize(14)
                            wrapMode: Text.Wrap
                            maximumLineCount: strengthSlot.lines
                            elide: Text.ElideRight
                            readonly property string spoken: strengthSpeech.spoken
                            // Android reads a node's name, then its description: the
                            // description adds only the range, never the levels again.
                            Accessible.name: spoken
                            Accessible.description: spoken.length > 0 ? screen.hit.range || "" : ""
                            readonly property bool navigationAllowed: Navigation.allows(strengthText)
                            Accessible.ignored: !navigationAllowed || !visible || text.length === 0
                            // Issue #902: Qt keeps a static text focusable, with SetFocus, whatever its
                            // flags; unreachable, a plain pane.
                            Accessible.role: !navigationAllowed || !visible || text.length === 0 ? Accessible.Pane : Accessible.StaticText
                            Accessible.focusable: navigationAllowed && visible && text.length > 0
                            // The live level moves every tick (issue #782).
                            SpeechPacer {
                                id: strengthSpeech
                                shown: strengthText.navigationAllowed && strengthText.visible && strengthText.text.length > 0
                                step: screen.speechStep
                                read: function () {
                                    return strengthText.text.replace("\n", " · ");
                                }
                            }
                        }
                    }
                    Text {
                        id: identificationText
                        // Issue #902: its reach for the keyboard (PressGate).
                        readonly property bool inReach: identificationText.Accessible.focusable
                        objectName: "searchIdentification"
                        width: parent.width
                        height: Math.ceil(identificationMetrics.lineSpacing)
                        text: screen.identificationLine
                        // Holds the range name while searching.
                        textFormat: Text.PlainText
                        color: Theme.textPrimary
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(16)
                        verticalAlignment: Text.AlignVCenter
                        elide: Text.ElideRight
                        // The full phrase, once: a description repeating the
                        // short form would read the line twice.
                        readonly property bool navigationAllowed: Navigation.allows(identificationText)
                        Accessible.ignored: !navigationAllowed || !visible || text.length === 0
                        // Issue #902: Qt keeps a static text focusable, with SetFocus, whatever its
                        // flags; unreachable, a plain pane.
                        Accessible.role: !navigationAllowed || !visible || text.length === 0 ? Accessible.Pane : Accessible.StaticText
                        Accessible.focusable: navigationAllowed && visible && text.length > 0
                        Accessible.name: !navigationAllowed || !visible || text.length === 0 ? "" : screen.identificationFull
                    }
                    Item {
                        width: parent.width
                        height: 2 * Math.ceil(detailMetrics.lineSpacing)
                        Text {
                            id: searchDetailText
                            // Issue #902: its reach for the keyboard (PressGate).
                            readonly property bool inReach: searchDetailText.Accessible.focusable
                            objectName: "searchDetail"
                            width: parent.width
                            // The hint belongs to a search that is running or paused;
                            // a stopped or failed one shows only its phase and message.
                            readonly property string fullText: !screen.receiving ? ([1, 2, 6].indexOf(screen.phase) >= 0 ? qsTr("Strong signals open here to be identified and monitored.") : "") : screen.detailText(screen.hit)
                            // The values that fit both lines, ending "· …" when
                            // some do not; elision is only the last resort.
                            text: {
                                // advanceWidth() is a call, which a binding does not
                                // track: reading the font re-measures on a scale change.
                                var font = detailMetrics.font;
                                return screen.receiving && fullText.length > 0 ? screen.fitValues(fullText.split(" · "), width, 2, detailMetrics) : fullText;
                            }
                            // Call text comes off the air (a D-STAR callsign can
                            // hold "<b>"): drawn as written, as fitValues()
                            // measured it and a screen reader reads it.
                            textFormat: Text.PlainText
                            color: Theme.textSecondary
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(14)
                            wrapMode: Text.Wrap
                            maximumLineCount: 2
                            elide: Text.ElideRight
                            // Every value, even those the two lines leave off.
                            Accessible.name: detailSpeech.spoken
                            readonly property bool navigationAllowed: Navigation.allows(searchDetailText)
                            Accessible.ignored: !navigationAllowed || !visible || text.length === 0
                            // Issue #902: Qt keeps a static text focusable, with SetFocus, whatever its
                            // flags; unreachable, a plain pane.
                            Accessible.role: !navigationAllowed || !visible || text.length === 0 ? Accessible.Pane : Accessible.StaticText
                            Accessible.focusable: navigationAllowed && visible && text.length > 0
                            // A monitored call's talkgroup and source change with each call (issue #782).
                            SpeechPacer {
                                id: detailSpeech
                                shown: searchDetailText.navigationAllowed && searchDetailText.visible && searchDetailText.text.length > 0
                                step: screen.speechStep
                                read: function () {
                                    return searchDetailText.fullText;
                                }
                            }
                        }
                    }
                    // Two names, then how many more: the names elide, the count
                    // never does. The full list is in the accessible text here
                    // and in the detection's history row.
                    Item {
                        width: parent.width
                        height: Math.ceil(detailMetrics.lineSpacing)
                        readonly property int more: screen.receiving ? Math.max(0, screen.knownNames.length - 2) : 0
                        Text {
                            id: savedNames
                            // Issue #902: its reach for the keyboard (PressGate).
                            readonly property bool inReach: savedNames.Accessible.focusable
                            objectName: "searchSaved"
                            width: Math.min(implicitWidth, parent.width - (savedMore.visible ? savedMore.implicitWidth + 4 : 0))
                            height: parent.height
                            text: !screen.receiving || screen.knownNames.length === 0 ? "" : qsTr("Saved: %1").arg(screen.knownNames.slice(0, 2).join(" / "))
                            // Imported or typed names.
                            textFormat: Text.PlainText
                            color: Theme.textSecondary
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(14)
                            verticalAlignment: Text.AlignVCenter
                            elide: Text.ElideRight
                            readonly property string fullText: text.length > 0 ? qsTr("Saved frequency: %1").arg(screen.knownNames.join(", ")) : ""
                            readonly property bool navigationAllowed: Navigation.allows(savedNames)
                            Accessible.ignored: !navigationAllowed || !visible || text.length === 0
                            // Issue #902: Qt keeps a static text focusable, with SetFocus, whatever its
                            // flags; unreachable, a plain pane.
                            Accessible.role: !navigationAllowed || !visible || text.length === 0 ? Accessible.Pane : Accessible.StaticText
                            Accessible.focusable: navigationAllowed && visible && text.length > 0
                            Accessible.name: !navigationAllowed || !visible || text.length === 0 ? "" : fullText
                        }
                        Text {
                            id: savedMore
                            objectName: "searchSavedMore"
                            x: savedNames.width + 4
                            height: parent.height
                            visible: parent.more > 0
                            text: qsTr("+%1").arg(parent.more)
                            color: Theme.textSecondary
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(14)
                            verticalAlignment: Text.AlignVCenter
                            // Counted in the names' accessible text.
                            Accessible.ignored: true
                        }
                    }
                    // A deterministic grid: three equal columns when every cell
                    // fits the widest label any cell can show at this font
                    // scale, else two when every word of every label fits a
                    // cell (no word breaks mid-way), else one; as many label
                    // lines as the longest label any cell can show wraps to at
                    // the cell width. It works for any number of cells.
                    Item {
                        id: actions
                        objectName: "searchActions"
                        readonly property int spacing: 10
                        readonly property real widest: {
                            // advanceWidth() is a call, which a binding does not
                            // track: reading the font re-measures on a scale change.
                            var font = actionMetrics.font;
                            var widest = 0;
                            for (var cell of screen.actionCells) {
                                for (var label of (cell.labels || [cell.label]))
                                    widest = Math.max(widest, actionMetrics.advanceWidth(label));
                            }
                            return Math.ceil(widest);
                        }
                        // The widest single word any cell can show.
                        readonly property real widestWord: {
                            var font = actionMetrics.font;
                            var widest = 0;
                            for (var cell of screen.actionCells) {
                                for (var label of (cell.labels || [cell.label])) {
                                    for (var word of label.split(" "))
                                        widest = Math.max(widest, actionMetrics.advanceWidth(word));
                                }
                            }
                            return Math.ceil(widest);
                        }
                        readonly property int columns: (width - 2 * spacing) / 3 >= widest + 2 * Theme.cardPadding ? 3
                                                     : (width - spacing) / 2 - 24 >= widestWord ? 2 : 1
                        readonly property real cellWidth: (width - (columns - 1) * spacing) / columns
                        // OutlineButton keeps 12 px either side of its label, which
                        // wraps as wrappedLines() lays it out.
                        readonly property int labelLines: {
                            var font = actionMetrics.font;
                            var lines = 1;
                            for (var cell of screen.actionCells) {
                                for (var label of (cell.labels || [cell.label]))
                                    lines = Math.max(lines, screen.wrappedLines(label, cellWidth - 24, actionMetrics));
                            }
                            return lines;
                        }
                        readonly property real cellHeight: Math.max(Theme.minimumTouchSize, Math.ceil(labelLines * actionMetrics.lineSpacing) + 24)
                        readonly property int rows: Math.ceil(screen.actionCells.length / columns)
                        width: parent.width
                        height: rows * cellHeight + Math.max(0, rows - 1) * spacing
                        Repeater {
                            model: screen.actionCells.length
                            OutlineButton {
                                required property int index
                                readonly property var cell: screen.actionCells[index]
                                objectName: cell.name
                                x: (index % actions.columns) * (actions.cellWidth + actions.spacing)
                                y: Math.floor(index / actions.columns) * (actions.cellHeight + actions.spacing)
                                width: actions.cellWidth
                                height: actions.cellHeight
                                maximumLineCount: actions.labelLines
                                // Hidden, not removed, while nothing is received.
                                visible: screen.receiving
                                // Save as system is off for a receiver the app
                                // cannot open or a protocol it does not decode;
                                // More says why (issue #748 B18, B6).
                                enabled: !(cell.save && screen.hit.handoffRefusal)
                                text: cell.label
                                accessibleName: enabled ? cell.accessibleName || cell.label : cell.label + ". " + screen.hit.handoffRefusal
                                onClicked: {
                                    if (cell.more)
                                        screen.openDetectionMenu(screen.hit, false);
                                    else if (cell.save)
                                        screen.saveDetection(Object.assign({}, screen.hit));
                                    else
                                        screen.act(cell.action);
                                }
                            }
                        }
                    }
                }
            }
            Item {
                id: sessionMessageSlot
                objectName: "searchSessionMessageSlot"
                width: parent.width
                height: searchMessage.height
                visible: screen.sessionActive && searchMessage.text.length > 0
                Text {
                    id: searchMessage
                    // Issue #902: its reach for the keyboard (PressGate).
                    readonly property bool inReach: searchMessage.Accessible.focusable
                    objectName: "searchMessage"
                    parent: screen.sessionActive ? sessionMessageSlot : idleMessageSlot
                    width: parent.width
                    // One line each, in this order: this screen's own refusal,
                    // which never hides what the search says now; a recording's
                    // problem its closed sheet left (issue #909); the host's
                    // failure, else the search's message; the model's own error;
                    // what the store couldn't read or save; then the overload
                    // warning (issue #828).
                    readonly property var lines: [screen.localFailure, screen.recordingFailure, screen.failure || screen.status.message, searchModel ? searchModel.error : "", searchModel ? searchModel.storeMessage || "" : ""]
                    text: lines.concat([screen.overloadLine]).filter(function (s) { return !!s && s.length > 0; }).join("\n")
                    // A failure can name a device, host or path.
                    textFormat: Text.PlainText
                    color: Theme.textPrimary
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(14)
                    // Gated as every node a screen reader reaches is: behind
                    // an open sheet it leaves the tree, and holds no name.
                    readonly property bool navigationAllowed: Navigation.allows(searchMessage)
                    Accessible.role: Accessible.AlertMessage
                    Accessible.ignored: !navigationAllowed || !visible
                    // An alert is no text role Qt makes focusable by itself, and
                    // TalkBack's swipes skip a text node that is not (see
                    // ReadableText): focusable while in the tree.
                    Accessible.focusable: navigationAllowed && visible
                    // A role alone reads nothing (issue #782): the message is its
                    // name, paced, since two ranges that take turns clipping
                    // rename the warning every pass. Every other line changes on
                    // an action or a failure, and is heard at once.
                    Accessible.name: messageSpeech.spoken
                    SpeechPacer {
                        id: messageSpeech
                        shown: searchMessage.navigationAllowed && searchMessage.visible && searchMessage.text.length > 0
                        step: searchMessage.lines.concat([screen.overloadAdvice]).join("\n")
                        read: function () {
                            return searchMessage.text;
                        }
                    }
                }
            }
            Loader {
                id: sessionDetections
                width: parent.width
                active: screen.sessionActive
                visible: active
                sourceComponent: recentDetections
                // A new detections line: an export message not yet read is read from it.
                onItemChanged: announceExportLater.restart()
            }
            ReadableText { heading: true; visible: !screen.sessionActive; text: qsTr("Search ranges"); color: Theme.textPrimary; font.family: Theme.sans; font.pixelSize: Theme.fontSize(17); font.weight: Font.DemiBold }
            UiPanel {
                width: parent.width
                height: rangesToggle.height
                visible: screen.sessionActive
                DisclosureRow {
                    id: rangesToggle
                    objectName: "searchRangesToggle"
                    title: qsTr("Search ranges · %1 enabled").arg(screen.enabledRanges)
                    // Paused, the ranges are open for editing and the row is
                    // their heading; it does not take focus as they open.
                    expandable: !screen.editable
                    expanded: screen.rangesShown
                    showCaret: !screen.editable
                    tapEnabled: !screen.editable
                    // Not a control while paused: the heading of the open ranges.
                    // Either way TalkBack can move to it while it is in the tree
                    // (DisclosureRow's focusable; a heading, see MicroLabel), and
                    // as a heading it takes no Tab focus.
                    Accessible.role: screen.editable ? Accessible.Heading : Accessible.Button
                    accessibleName: screen.editable ? qsTr("Search ranges, %1 enabled").arg(screen.enabledRanges) : screen.rangesExpanded ? qsTr("Hide search ranges") : qsTr("Show search ranges, %1 enabled").arg(screen.enabledRanges)
                    onTapped: screen.rangesExpanded = !screen.rangesExpanded
                }
            }
            Column {
                objectName: "searchRanges"
                width: parent.width
                visible: !screen.sessionActive || screen.rangesShown
                spacing: Theme.gap
                ReadableText {
                    width: parent.width
                    visible: !screen.editable
                    text: qsTr("Pause to edit ranges. Changes apply when you restart the search.")
                    color: Theme.textSecondary
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(13)
                    wrapMode: Text.Wrap
                }
                Repeater {
                    model: searchModel ? searchModel.ranges : []
                    Column {
                        required property var modelData
                        required property int index
                        width: parent.width
                        spacing: 8
                        PlexCheckBox {
                            objectName: "searchRangeEnabled"
                            width: parent.width
                            text: modelData.name + " · " + modelData.startMHz + "–" + modelData.endMHz + " MHz"
                            checked: modelData.enabled
                            enabled: screen.editable
                            onClicked: searchModel.saveRange(index, Object.assign({}, modelData, { enabled: checked }), modelData)
                        }
                        Flow {
                            width: parent.width
                            visible: screen.editable
                            spacing: 8
                            OutlineButton { text: qsTr("Edit"); accessibleName: qsTr("Edit %1").arg(modelData.name); onClicked: editor.openFor(index, modelData) }
                            OutlineButton { text: qsTr("Move up"); enabled: index > 0; onClicked: searchModel.moveRange(index, -1) }
                            OutlineButton { text: qsTr("Remove"); onClicked: searchModel.removeRange(index) }
                        }
                    }
                }
                OutlineButton { visible: screen.editable; width: parent.width; text: qsTr("Add range"); onClicked: editor.openFor(-1, searchModel.defaultRange()) }
            }
            Loader {
                id: idleDetections
                width: parent.width
                active: !screen.sessionActive
                visible: active
                sourceComponent: recentDetections
                onItemChanged: announceExportLater.restart()
            }
            ReadableText { heading: true; visible: screen.sessionAvoidsLive && searchModel && (searchModel.sessionAvoids || []).length > 0; text: qsTr("Avoided this session"); color: Theme.textPrimary; font.family: Theme.sans; font.pixelSize: Theme.fontSize(17); font.weight: Font.DemiBold }
            // Issue #826 B1: the hidden screen keeps both avoid lists as they
            // were (see the history rows' Binding).
            Repeater {
                id: sessionAvoidRows
                OutlineButton {
                    required property var modelData
                    objectName: "searchSessionAvoid"
                    width: parent.width
                    text: qsTr("Stop avoiding · %1 MHz").arg((Number(modelData) / 1e6).toFixed(6))
                    onClicked: searchModel.removeSessionAvoid(Number(modelData))
                }
            }
            Binding {
                target: sessionAvoidRows
                property: "model"
                value: screen.sessionAvoidsLive && searchModel ? (searchModel.sessionAvoids || []) : []
                when: screen.listsLive
                restoreMode: Binding.RestoreNone
            }
            ReadableText { heading: true; visible: searchModel && searchModel.avoids.length > 0; text: qsTr("Permanent avoids"); color: Theme.textPrimary; font.family: Theme.sans; font.pixelSize: Theme.fontSize(17); font.weight: Font.DemiBold }
            Repeater {
                id: permanentAvoidRows
                OutlineButton {
                    required property var modelData
                    objectName: "searchPermanentAvoid"
                    width: parent.width
                    text: qsTr("Remove avoid · %1 MHz").arg((Number(modelData) / 1e6).toFixed(6))
                    onClicked: searchModel.removeAvoid(Number(modelData))
                }
            }
            Binding {
                target: permanentAvoidRows
                property: "model"
                value: searchModel ? searchModel.avoids : []
                when: screen.listsLive
                restoreMode: Binding.RestoreNone
            }
            // Issue #826: both lists the screen shows, in one file. The result
            // line stays when the lists empty meanwhile.
            Column {
                width: parent.width
                spacing: 8
                visible: screen.avoidsExportShown || screen.avoidsExportMessage.text.length > 0
                OutlineButton {
                    objectName: "searchExportAvoids"
                    width: parent.width
                    visible: screen.avoidsExportShown
                    enabled: !screen.exportPending
                    text: qsTr("Export avoids…")
                    onClicked: screen.beginExport("avoids")
                }
                ExportMessage {
                    id: avoidsExportLine
                    objectName: "searchExportAvoidsMessage"
                    message: screen.avoidsExportMessage
                }
            }
        }
    }
    // Recent detections: after Now while a search runs, after the ranges while
    // idle. Five, then Show more adds the next 25.
    component RecentDetections: Column {
        spacing: Theme.gap
        // The export result line, for the screen's announceExport().
        readonly property Item exportLine: detectionsExportLine
        ReadableText { heading: true; text: qsTr("Recent detections"); color: Theme.textPrimary; font.family: Theme.sans; font.pixelSize: Theme.fontSize(17); font.weight: Font.DemiBold }
        ReadableText {
            width: parent.width
            // While the stored detections load (issue #1052) there may be some: the list is not said to be empty.
            readonly property bool loading: !!searchModel && searchModel.historyLoading
            visible: loading || !searchModel || searchModel.historyCount === 0
            text: loading ? qsTr("Loading detections…") : qsTr("Detections appear here even when no digital content is decoded.")
            color: Theme.textSecondary
            wrapMode: Text.Wrap
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
        }
        // Issue #826 B1: the screen is hidden, never destroyed, while a
        // search runs on: a hidden screen builds and destroys no rows (each
        // one an accessibility event on Android). The rows keep their last
        // model while hidden rather than an empty one, so the page keeps its
        // height and the reader's place; they follow the history again on
        // show, and a shrink resetView() made on hide lands then. A Loader
        // item made while hidden starts with no rows and fills on show.
        Binding {
            target: historyRows
            property: "model"
            value: searchModel ? searchModel.history : []
            when: screen.listsLive
            restoreMode: Binding.RestoreNone
        }
        Repeater {
            id: historyRows
            Column {
                required property var modelData
                objectName: "searchHistoryRow"
                width: parent.width
                spacing: 5
                Item {
                    width: parent.width
                    height: Math.max(rowText.height, rowActions.height)
                    Column {
                        id: rowText
                        width: parent.width - rowActions.width - 8
                        spacing: 5
                        ReadableText { objectName: "searchHistoryReading"; width: parent.width; text: screen.keepValues(modelData.freqMHz + " MHz · " + Util.fixed(modelData.power, 1) + " dBFS"); color: Theme.textPrimary; font.family: Theme.mono; font.pixelSize: Theme.fontSize(15); wrapMode: Text.Wrap }
                        Text {
                            id: historyDetail
                            // Issue #902: its reach for the keyboard (PressGate).
                            readonly property bool inReach: historyDetail.Accessible.focusable
                            width: parent.width
                            objectName: "searchHistoryDetail"
                            // Under its verdict, the site, access code,
                            // tone and encryption the detection last had,
                            // in the Now panel's order without the call
                            // (issue #802), then its saved names and how
                            // many recordings it kept (issue #809).
                            readonly property string details: [modelData.site || "", modelData.access || "", modelData.tone || "", modelData.crypt || ""].filter(function (s) { return s.length > 0; }).join(" · ")
                            readonly property int recordingCount: screen.recordingCount(modelData)
                            // Issue #902: when the search found it,
                            // leading the verdict: a clock time today,
                            // with its date on any other day.
                            readonly property string foundText: Util.clockText(modelData.started, screen.shownDay)
                            readonly property string fullText: (foundText ? foundText + " · " : "") + (modelData.confirmed ? modelData.protocol + qsTr(" · confirmed") : qsTr("RF only")) + (modelData.ended ? qsTr(" · ended") : "") + (details ? "\n" + details : "") + (modelData.knownLabel ? "\n" + modelData.knownLabel : "") + (recordingCount > 0 ? "\n" + screen.recordingCountText(recordingCount) : "")
                            text: {
                                // advanceWidth() is a call, which a binding does not
                                // track: reading the font re-measures on a scale change.
                                var font = historyMetrics.font;
                                return screen.keepValues(fullText, width, historyMetrics);
                            }
                            // The first line is the fixed verdict, so AutoText
                            // would draw the names after it as written; plain
                            // text keeps that should a value ever lead the row.
                            textFormat: Text.PlainText
                            // Gated as every node a screen reader reaches
                            // is (ReadableText): behind an open sheet it
                            // leaves the tree, and holds no name there.
                            Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                            readonly property bool navigationAllowed: Navigation.allows(historyDetail)
                            Accessible.ignored: !navigationAllowed || !visible
                            Accessible.focusable: navigationAllowed && visible
                            Accessible.name: !navigationAllowed || !visible ? "" : fullText.replace(/\n/g, " · ")
                            color: Theme.textSecondary
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(13)
                            wrapMode: Text.Wrap
                        }
                    }
                    IconButton {
                        id: rowActions
                        objectName: "searchHistoryActions"
                        anchors.right: parent.right
                        icon: "more"
                        readonly property string foundText: Util.clockText(modelData.started, screen.shownDay)
                        accessibleName: foundText.length > 0 ? Util.fill(qsTr("Actions for %1 MHz, %2"), [Util.mhzText(screen.hitHz(modelData)), foundText]) : qsTr("Actions for %1 MHz").arg(Util.mhzText(screen.hitHz(modelData)))
                        onClicked: screen.openDetectionMenu(modelData, true)
                    }
                }
                Rectangle { width: parent.width; height: 1; color: Theme.panelBorder }
            }
        }
        OutlineButton { objectName: "searchShowMore"; text: qsTr("Show more"); visible: !!searchModel && searchModel.historyCount > screen.historyLimit && screen.historyLimit < searchModel.historyWindowMax; onClicked: screen.historyLimit = Math.min(screen.historyLimit + 25, searchModel.historyWindowMax) }
        // Issue #826: every stored detection, not only the rows shown. The
        // export's state is the screen's, so a Loader swap keeps it.
        Column {
            readonly property bool buttonShown: !!searchModel && searchModel.historyCount > 0
            width: parent.width
            spacing: 8
            visible: buttonShown || detectionsExportLine.text.length > 0
            // Issue #1052: how many the export holds; past what the list can show, where the rest are.
            ReadableText {
                objectName: "searchHistoryCount"
                width: parent.width
                visible: parent.buttonShown && !searchModel.historyLoading
                text: screen.keptText(searchModel ? searchModel.historyCount : 0, searchModel ? searchModel.historyWindowMax : 0)
                color: Theme.textSecondary
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
            }
            OutlineButton {
                objectName: "searchExportDetections"
                width: parent.width
                visible: parent.buttonShown
                enabled: !screen.exportPending && !(searchModel && searchModel.historyLoading)
                text: qsTr("Export detections…")
                onClicked: screen.beginExport("detections")
            }
            ExportMessage {
                id: detectionsExportLine
                objectName: "searchExportDetectionsMessage"
                message: screen.detectionsExportMessage
            }
        }
    }
    Component {
        id: recentDetections
        RecentDetections {}
    }
    Row {
        id: footer
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        spacing: 12
        enabled: !screen.menuOpen && !screen.leaving
        GradientButton {
            objectName: "searchStartPause"
            width: screen.sessionActive ? (parent.width - 12) / 2 : parent.width
            text: !screen.sessionActive ? qsTr("Start search") : screen.phase === 6 ? qsTr("Resume") : qsTr("Pause")
            enabled: searchModel && (screen.sessionActive ? screen.phase !== 7 : Desktop.hasReceiver)
            onClicked: {
                if (screen.sessionActive) {
                    if (screen.phase === 6)
                        screen.localFailure = searchModel.arm();
                    else
                        screen.act(1);
                    return;
                }
                screen.startSearch();
            }
        }
        OutlineButton { objectName: "searchStop"; visible: screen.sessionActive; width: (parent.width - 12) / 2; text: qsTr("Stop"); onClicked: screen.stop() }
    }
    // The idle editor offers the next start's receiver; a search the decoder owns, the one it runs on.
    SignalSearchRangeEditor { id: editor; searchModel: screen.searchModel; sourceType: screen.ownedSession ? screen.sourceType : screen.nextSourceType }
    // One menu for a detection, from its history row or the Now panel's More.
    // It acts on the snapshot it opened with: the row or the hit can change
    // underneath while it is open.
    ActionMenu {
        id: detectionMenu
        objectName: "searchDetectionMenu"
        property var target: ({})
        // The running session as the menu opened (issue #902 B8).
        property string session: ""
        // Its detection's frequency and found time, on the screen's day: a
        // midnight while it is open dates the time, as the row's.
        title: screen.detectionName(target || {}, screen.shownDay)
        onTriggered: function (index) {
            // Qualified: the action grid's id is "actions".
            var item = detectionMenu.actions[index];
            var h = detectionMenu.target;
            if (item.key === "explore")
                screen.exploreDetection(Object.assign({}, h));
            else if (item.key === "start")
                screen.startSavedSystem(item.uid);
            else if (item.key === "save")
                screen.saveDetection(Object.assign({}, h));
            else if (item.key === "avoidSession")
                searchModel.avoidFrequency(detectionMenu.session, screen.hitHz(h));
            else if (item.key === "avoidPermanent")
                searchModel.avoidPermanently(screen.hitHz(h));
            else if (item.key === "removePermanent")
                searchModel.removeAvoid(screen.hitHz(h));
            else if (item.key === "recordings")
                recordingsSheet.openFor(h, Util.mhzText(screen.hitHz(h)));
        }
    }
    // Issue #809: a detection's recordings, from its row's actions. Call
    // details replaces the sheet with the selected recording's History
    // details, which close back to this screen; their Hold is hidden, as a
    // search takes no receiver command.
    DetectionRecordingsSheet {
        id: recordingsSheet
        onCallDetailsRequested: function (record) {
            callDetails.open(record);
        }
        onClosedWithNotice: function (text) {
            screen.recordingFailure = text;
        }
        onVisibleChanged: {
            if (visible)
                screen.recordingFailure = "";
        }
    }
    HistoryDetailSheet {
        id: callDetails
        objectName: "searchCallDetails"
        showHold: false
        showMap: false
    }
}
