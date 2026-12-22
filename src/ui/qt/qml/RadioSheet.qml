// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// The four settings that decide whether a signal on the waterfall turns into
// audio, put where the waterfall is. Getting them wrong looks identical to
// nothing being on the air, and until now the only way to change them was to
// stop, edit the system and start again — which loses the thing you were
// looking at.
//
// Every control reads the engine, not its own last request: a command can be
// refused, and on Android the service holding these outlives this process, so a
// panel remembering what it asked for would drift from the radio.
//
// With one bounded exception, below: a request that has been sent and not yet
// answered stands in for the reading while it is outstanding. metrics is a
// mirror republished every 250 ms, and these commands are coalescible setters —
// so five taps inside one poll would each read the same stale value, compute the
// same next one, and merge in the queue into a single step. The pending value
// expires after requestTtlMs whatever happens, which is how a refused command
// comes back to what the radio is actually on.
ModalSheet {
    id: sheet

    objectName: "radioSheet"
    panelObjectName: "radioSheetPanel"
    spacing: 14
    property bool savesToSystem: false
    property string saveError: ""
    // Issue #899 (B11): the squelch the session's saved system keeps ("" for
    // none), and whether Clear has taken it out for the next start.
    property string savedSquelch: ""
    property bool savedSquelchCleared: false
    // Navigation.announce()'s record of what was read out.
    property string announced: ""
    property int announcements: 0
    // Why a level was not saved to the system (one set outside the app),
    // shown while a level is the setting.
    property string squelchSaveError: ""
    // Why the saved squelch could not be cleared or saved, shown whatever the
    // setting: the saved one still applies at the next start.
    property string squelchStoreError: ""
    signal settingRequested(string key, var value)
    signal clearSavedSquelchRequested()
    // Issue #940: Record I/Q (an IqRecorder), null where nothing records; the
    // row's link opens the Captures screen.
    property var iqRecorder: null
    signal capturesRequested()
    readonly property var iqStore: iqRecorder ? iqRecorder.store : null
    // At its limit the writer takes no more samples while the snapshot still names it on.
    readonly property bool iqLimitReached: !!iqRecorder && iqRecorder.recording && !!iqStore && iqStore.liveLimitReached === true
    // The Record I/Q status line: how a capture is started (it belongs to a
    // start, so it is never turned on here), what the capture under way is
    // doing, or why it ended.
    readonly property string iqStatus: {
        var r = sheet.iqRecorder;
        if (!r)
            return "";
        // No length is guessed from a clock: the finished capture's own says how long it recorded.
        // A limit seen once stays reached, also when the size can no longer be read.
        if (sheet.iqLimitReached || (r.recording && r.limitHit === true))
            return sheet.iqStore && sheet.iqStore.liveBytes >= 0 ? Util.fill(qsTr("Limit reached · %1"), [Util.iqSizeText(sheet.iqStore.liveBytes)])
                                                                 : Util.fill(qsTr("Limit reached · %1"), [r.limitText]);
        if (r.recording) {
            // An adopted capture's start (-1) and a size that cannot be read (-1) are unknown: left out, never guessed.
            var elapsed = sheet.iqStore ? sheet.iqStore.liveElapsedMs : -1;
            var bytes = sheet.iqStore ? sheet.iqStore.liveBytes : -1;
            var parts = [qsTr("Recording")];
            if (elapsed >= 0)
                parts.push(Util.playbackTimeText(elapsed));
            parts.push(bytes >= 0 ? Util.fill(qsTr("%1 of %2"), [Util.iqSizeText(bytes), r.limitText])
                                  : Util.fill(qsTr("limit %1"), [r.limitText]));
            return parts.join(" · ");
        }
        if (r.phase === "starting")
            return qsTr("Starting the capture.");
        // A capture seen at its limit says so, whatever later ended its stream (a restart).
        if (r.phase === "ended" && r.limitHit === true)
            return Util.fill(qsTr("Limit reached (%1). The file is kept, and finished when listening stops."), [r.limitText]);
        if (r.phase === "ended")
            return r.endedReason.length > 0 ? qsTr("The capture stopped early: %1").arg(r.endedReason)
                                            : qsTr("Ended early. The file is kept, and finished when listening stops.");
        return qsTr("To record a saved system's raw signal, stop listening, then choose Start and record I/Q in its More menu on Listen.");
    }
    // What needs attention: the limit, a file that stopped growing, or why the last attempt did not start.
    readonly property string iqNote: {
        var r = sheet.iqRecorder;
        if (!r)
            return "";
        if (sheet.iqLimitReached)
            return qsTr("The capture reached its %1 limit and saves no more. Listening goes on; stop listening to finish the file.").arg(r.limitText);
        // The writer can stop with no word from the decoder (a full disk, a
        // failed write): a file that stopped growing is said to save nothing.
        if (r.recording && sheet.iqStore && sheet.iqStore.liveStalled)
            return qsTr("No samples are being saved: the file has stopped growing. Stop listening, then check the device's storage.");
        if (r.recording)
            return qsTr("Stop listening to finish the capture.");
        return r.phase === "idle" ? r.notice : "";
    }
    readonly property bool sessionRunning: decoderHost.running
    onSessionRunningChanged: {
        if (!sessionRunning) {
            visible = false;
            forgetRequests();
        }
    }

    // Long enough for several 250 ms polls plus the queue drain — an accepted
    // request is normally reflected well inside it, and a refused one is not
    // left standing for long enough to read as accepted.
    readonly property int requestTtlMs: 1500

    // NaN means "no outstanding request; the engine's reading is the truth".
    property real pendingGain: NaN
    property real pendingPpm: NaN
    property real pendingSquelch: NaN
    // A dynamic squelch requested, by its margin, and which one (auto or noise).
    property real pendingSquelchMargin: NaN
    property int pendingSquelchMode: commands.squelchModeAuto
    property real pendingAnalogWidth: NaN
    property real pendingOtherWidth: NaN

    // Issue #518: while a scan row is on air and takes "this channel" edits,
    // the gain, squelch and width controls can edit that row's own setting for
    // the rest of the session instead of the default every row without its own
    // runs. The row is captured when the scope is chosen, so an edit reaches it
    // however the scan moves on, and the panel goes back to the default when
    // another row comes on air: the readings would no longer be the row's.
    readonly property int rowFields: metrics.scanRowActive === true ? metrics.scanRowEditable : 0
    readonly property int rowRadioFields: rowFields
        & (commands.scanRowFieldSquelch | commands.scanRowFieldWidth | commands.scanRowFieldGain)
    property bool rowScopeChosen: false
    property var rowContext: ({})
    readonly property bool rowScope: rowScopeChosen && rowRadioFields !== 0
    readonly property bool rowGain: rowScope && (rowFields & commands.scanRowFieldGain) !== 0
    readonly property bool rowSquelch: rowScope && (rowFields & commands.scanRowFieldSquelch) !== 0
    readonly property bool rowWidth: rowScope && (rowFields & commands.scanRowFieldWidth) !== 0
    // Only an nfm row takes a tone policy, and only it has an FM discriminator
    // for the noise squelch to quiet.
    readonly property bool rowNfm: rowScope && (rowFields & commands.scanRowFieldTone) !== 0
    // The readings the steppers start from are the row's only while both
    // snapshots are of its scope; between the decoder's two publishes they
    // can pair one row's values with another's identity.
    readonly property bool rowSynced: metrics.scanRowSynced === true
    // In "This channel" a control the row takes no edit of is held, never sent
    // to the default the scope note says is left alone, and so is every row
    // control while the readings are not the row's.
    readonly property bool gainSteppable: !rowScope || (rowGain && rowSynced)
    readonly property bool squelchSteppable: !rowScope || (rowSquelch && rowSynced)
    readonly property string onAirRow: metrics.scanRowActive === true ? metrics.scanRowKey : ""
    onOnAirRowChanged: {
        if (rowScopeChosen)
            chooseScope(false);
    }

    // What each control steps from and displays.
    readonly property bool airspyActive: metrics.airspy !== undefined && metrics.airspy.gain_mode !== undefined
    // A radio input DSD-neo cannot tune has no tuner rows (issue #743): an I/Q
    // replay plays what was recorded, and an I/Q stream's sending program runs
    // its radio. The engine refuses each of those controls there too.
    readonly property bool fixedInput: metrics.replayInput === true || (metrics.radioInput === true && metrics.tunable === false)
    // Under --trunk-scan a target can carry its own rtl_gain. While it is on air the
    // reading is the target's, and the buttons edit the configured gain beneath it,
    // the one every other target runs and the scan restores at each switch.
    readonly property bool gainRowOverride: metrics.tunerGainRowOverride === true
    readonly property int baseGainDb: (gainRowOverride && !rowGain) ? metrics.configuredTunerGainDb : metrics.tunerGainDb
    readonly property int gainDb: isNaN(pendingGain) ? baseGainDb : pendingGain
    readonly property int ppm: isNaN(pendingPpm) ? metrics.ppm : pendingPpm
    // A scan row or target can carry its own squelch (--squelch-db). While it is on
    // air the readout is the row's, and the buttons edit the configured default
    // beneath it: an edit made to the row would be gone the moment the scanner
    // moved on. Whether each level is off is the engine's decision, not the sign
    // of its dB reading: a full-scale default also reads 0 dB and gates everything.
    readonly property bool squelchRowOverride: metrics.squelchRowOverride === true
    // Editing "this channel", the buttons step the threshold the row runs.
    readonly property real baseSquelchDb: rowSquelch ? metrics.effectiveSquelchDb
        : (squelchRowOverride ? metrics.configuredSquelchDb : metrics.squelchDb)
    readonly property bool baseSquelchOff: rowSquelch ? metrics.effectiveSquelchOff
        : (squelchRowOverride ? metrics.configuredSquelchOff : metrics.squelchOff)
    readonly property real squelchDb: isNaN(pendingSquelch) ? baseSquelchDb : pendingSquelch
    // Off is a state of its own, not a very low threshold: squelchDb bottoms out
    // at the -120 dB display floor either way. A pending request speaks for
    // itself, since 0 is what the engine reads as "switch it off".
    readonly property bool squelchOff: isNaN(pendingSquelch) ? baseSquelchOff : pendingSquelch >= 0
    // The auto squelch opens a margin over the noise floor the demodulator
    // learns on each channel. Only an nfm or am row takes it as its own, the
    // rows whose width it edits too, so on any other row "this channel" is a
    // level: there an auto default is off, as the reading says.
    readonly property bool squelchAutoOffered: !rowSquelch || rowWidth
    // The noise squelch opens when the FM discriminator's noise above voice
    // quiets by its margin: an nfm row takes it, and so does the default unless
    // the session is an audio input's AM monitor on its own, which refuses it.
    // A radio's AM monitor takes it and runs it as auto (issue #899), which its
    // status line says ("as auto: ..."), so a switch back to NFM runs Noise.
    readonly property bool squelchNoiseOffered: rowSquelch ? rowNfm : metrics.squelchNoiseOffered === true
    // A noise setting where Noise is not offered -- an am row that inherits
    // it, an audio input's AM monitor -- runs as auto, and the panel shows and
    // steps it as Auto.
    readonly property bool baseSquelchNoiseAsAuto: rowSquelch
        ? (!rowNfm && metrics.effectiveSquelchNoise === true)
        : (!squelchNoiseOffered && metrics.configuredSquelchNoise === true)
    readonly property bool baseSquelchAuto: squelchAutoOffered
        && ((rowSquelch ? metrics.effectiveSquelchAuto === true : metrics.configuredSquelchAuto === true)
            || baseSquelchNoiseAsAuto)
    readonly property bool baseSquelchNoise: rowSquelch ? (rowNfm && metrics.effectiveSquelchNoise === true)
        : (squelchNoiseOffered && metrics.configuredSquelchNoise === true)
    readonly property int baseSquelchMargin: rowSquelch ? metrics.effectiveSquelchMarginDb
        : metrics.configuredSquelchMarginDb
    readonly property bool squelchAuto: !isNaN(pendingSquelchMargin) ? pendingSquelchMode === commands.squelchModeAuto
        : (isNaN(pendingSquelch) && baseSquelchAuto)
    readonly property bool squelchNoise: !isNaN(pendingSquelchMargin) ? pendingSquelchMode === commands.squelchModeNoise
        : (isNaN(pendingSquelch) && baseSquelchNoise)
    // Auto or Noise: the buttons step the margin.
    readonly property bool squelchDynamic: squelchAuto || squelchNoise
    // The margin the buttons step, or the one choosing Auto or Noise starts from.
    readonly property int squelchMargin: !isNaN(pendingSquelchMargin) ? pendingSquelchMargin
        : (baseSquelchMargin > 0 ? baseSquelchMargin : commands.squelchMarginDefaultDb)
    // Issue #782: what makes a moving squelch reading worth hearing at once
    // (SpeechPacer): the gate opening or closing, or the setting changing.
    readonly property string squelchStep: [metrics.squelchGateOpen === true, squelchReading, squelchRowOverride,
        squelchDefaultInForce].join("|")
    // The threshold in force comes first; with a row override that is the row's,
    // and the default being edited is named below it.
    readonly property string squelchReading: (squelchRowOverride && !rowSquelch)
        ? squelchSettingText(metrics.effectiveSquelchAuto === true, metrics.effectiveSquelchNoise === true,
            metrics.effectiveSquelchMarginDb, metrics.effectiveSquelchOff, metrics.effectiveSquelchDb)
        : squelchSettingText(squelchAuto, squelchNoise, squelchMargin, squelchOff, squelchDb)
    // What an auto squelch in force shows: its floor, "learning", or why it is
    // off here. Held while a request is outstanding; it describes the old setting.
    readonly property string squelchAutoStatus: (isNaN(pendingSquelch) && isNaN(pendingSquelchMargin)
        && metrics.squelchAutoStatus !== undefined) ? metrics.squelchAutoStatus : ""
    // Issue #899: the squelch in force is the app's default from Settings
    // (nothing set one for this session), marked "default" as the terminal's
    // readout marks it, the shared decision: under "This channel" too, on an
    // analog row that inherits it. An edit ends it (a row's own squelch
    // overrides it), so a request outstanding hides it.
    readonly property bool squelchDefaultInForce: isNaN(pendingSquelch) && isNaN(pendingSquelchMargin)
        && metrics.squelchAnalogDefault === true
    // What the reading's status line shows and the reading's speech adds in
    // brackets: the default marker, then the dynamic squelch's status.
    readonly property string squelchDetail: squelchDefaultInForce
        ? (squelchAutoStatus !== "" ? qsTr("default") + "; " + squelchAutoStatus : qsTr("default"))
        : squelchAutoStatus
    // Issue #899: a signal search this session runs sets the squelch from its
    // range at each landing, from searching until it stops or fails.
    readonly property var searchStatus: typeof signalSearch !== "undefined" && signalSearch && signalSearch.status
        ? signalSearch.status : ({})
    readonly property bool searchOwnsSquelch: searchStatus.owned === true && searchStatus.phase >= 1
        && searchStatus.phase <= 6

    // 0 dB is the tuner's automatic gain, not silence — worth saying, because
    // "0" next to a signal that vanished reads as a mistake otherwise.
    readonly property bool autoGain: gainDb <= 0

    // Issue #525: the analog channel width, shown under the analog presets. The
    // stepper edits the configured width (0 is the default), and the reading is
    // the width in force as the engine spells it for every frontend: what the
    // front end reports while the monitor runs, with "DSP-limited" when the DSP
    // rate rather than the filter bounds it. Under the AM preset (issue #524)
    // it is the AM width, stepped over the AM widths; otherwise, and while an
    // nfm scan row runs over the AM preset, the NFM width.
    readonly property int analogMode: commands.decodeModeForFlag("-fA")
    readonly property int amMode: commands.decodeModeForFlag("-fM")
    readonly property bool amPreset: amMode >= 0 && metrics.decodeMode === amMode
    readonly property bool analogPreset: (analogMode >= 0 && metrics.decodeMode === analogMode) || amPreset
    // Issue #526: an nfm or am scan row on air runs the width of its kind
    // whatever the configured preset, a digital one included, so its width is in
    // force and shown there too, as the terminal shows it.
    readonly property bool analogRowActive: metrics.analogBandwidthRowActive === true
    readonly property bool analogWidthInForce: analogPreset || analogRowActive
    // The kind the section edits and reads: the configured preset's, or while
    // an analog scan row is on air the kind that row runs (an nfm row runs FM
    // on an AM session too), which is the width the readings describe.
    readonly property bool sectionAm: analogRowActive ? metrics.analogBandwidthAm === true : amPreset
    readonly property var analogWidths: sectionAm ? Util.AM_WIDTHS_HZ : Util.NFM_WIDTHS_HZ
    // The unset default of the kind the section edits.
    readonly property int analogDefaultWidth: sectionAm ? Util.AM_DEFAULT_WIDTH_HZ : Util.NFM_DEFAULT_WIDTH_HZ
    // The width is the radio front end's filter; PCM audio arrives demodulated.
    readonly property bool analogWidthEditable: metrics.radioInput === true
    // A row can carry its own width (--nfm-bandwidth-hz on an nfm row,
    // --am-bandwidth-hz on an am row). While it is on air the readout is the
    // row's, and the stepper edits the configured default of the row's kind
    // beneath it, as the squelch does: an edit made to the row would be gone the
    // moment the scanner moved on. On PCM input the width filters nothing, row
    // or not.
    readonly property bool analogRowOverride: metrics.analogBandwidthRowOverride === true && analogWidthEditable
    readonly property int analogWidthConfigured: isNaN(pendingAnalogWidth)
        ? metrics.analogBandwidthConfiguredHz : pendingAnalogWidth
    // Under another preset an explicit width stays editable on a radio, as the
    // terminal row does: a switch to NFM is held to it, and where the device or
    // the capture forces a DSP rate that cannot filter it, the refusal says to
    // narrow it, which has to be possible before the switch.
    readonly property bool analogWidthOffered: analogWidthInForce
        || (analogWidthEditable && (metrics.analogBandwidthConfiguredHz > 0 || !isNaN(pendingAnalogWidth)))
    // An explicit width steps from itself. The default steps from the width in
    // force, which below a 20 kHz DSP rate is the width the rate leaves rather
    // than 16 kHz for NFM, so the first step from there is one the rate can take.
    // Under a row's own width the width in force is the row's, not the default's,
    // so the default steps from the unset default of the row's kind (16 kHz for
    // an nfm row, 6 kHz for an am row), within what the DSP rate filters.
    readonly property int analogWidthStepFrom: {
        // Editing "this channel", the width setting the row runs, from the same
        // snapshots as its identity: the live front-end reading can already be
        // the next row's.
        if (rowWidth)
            return isNaN(pendingAnalogWidth) ? (metrics.analogBandwidthSettingHz > 0 ? metrics.analogBandwidthSettingHz
                                                                                     : analogDefaultWidth)
                                             : pendingAnalogWidth;
        if (analogWidthConfigured > 0)
            return analogWidthConfigured;
        if (analogRowOverride)
            return analogDefaultWidth;
        if (metrics.analogBandwidthHz > 0)
            return metrics.analogBandwidthHz;
        return analogDefaultWidth;
    }
    // The widest width the DSP rate filters (the running stream's, or with none
    // the rate an RTL-SDR input's DSP bandwidth sets; 0 = not known): the steps
    // skip what the engine would refuse.
    readonly property int analogWidthMax: metrics.analogBandwidthMaxHz > 0 ? metrics.analogBandwidthMaxHz : 0
    readonly property bool analogWidthCanNarrow: analogWidthEditable && (!rowScope || (rowWidth && rowSynced))
        && Util.nextWidthIn(analogWidths, analogWidthStepFrom, -1, analogWidthMax) > 0
    readonly property bool analogWidthCanWiden: analogWidthEditable && (!rowScope || (rowWidth && rowSynced))
        && Util.nextWidthIn(analogWidths, analogWidthStepFrom, 1, analogWidthMax) > 0
    // A request stands in for the reading until the engine answers, spelled as
    // the setting it is ("12.5 kHz", or "default" for 0).
    // Outside the preset, with no analog row on air, no width is in force, so the
    // setting stands in. A row's own width comes first, and the default being
    // edited is named below it (analogWidthDefaultText).
    readonly property string analogWidthReading: {
        if (rowWidth)
            return isNaN(pendingAnalogWidth) ? metrics.analogBandwidthReading : Util.widthKhzText(pendingAnalogWidth);
        if (analogRowOverride)
            return Util.widthKhzText(metrics.analogBandwidthHz);
        if (!isNaN(pendingAnalogWidth))
            return pendingAnalogWidth > 0 ? Util.widthKhzText(pendingAnalogWidth) : qsTr("default");
        if (!analogWidthInForce)
            return analogWidthConfigured > 0 ? Util.widthKhzText(analogWidthConfigured) : qsTr("default");
        return metrics.analogBandwidthReading;
    }
    // The configured width a row's own width shadows, and the row's leave
    // returns to, as the engine names it: the unset default of the row's kind
    // (16 kHz for NFM, 6 kHz for AM).
    readonly property string analogWidthDefaultText: qsTr("default %1").arg(Util.widthKhzText(
        analogWidthConfigured > 0 ? analogWidthConfigured : analogDefaultWidth))

    // The width of the analog kind the section above does not edit: AM, or NFM
    // under the AM preset (AM again while an nfm row runs over the AM
    // preset). Offered on a radio while an explicit one is set, as
    // the terminal offers its row: a switch between NFM and AM is held to it too,
    // and where the device or the capture forces a DSP rate that cannot filter
    // it, the refusal says to narrow it, which has to be possible before the
    // switch. So is AM's default where the engine reports the DSP rate cannot
    // filter it (amBandwidthOffered): a switch to AM is refused there with word
    // to narrow the width. It is a setting only; no width of that kind is in
    // force.
    readonly property bool otherKindAm: !sectionAm
    readonly property var otherWidths: otherKindAm ? Util.AM_WIDTHS_HZ : Util.NFM_WIDTHS_HZ
    readonly property int otherWidthSetting: (otherKindAm
        ? metrics.amBandwidthConfiguredHz : metrics.nfmBandwidthConfiguredHz) || 0
    readonly property int otherWidthConfigured: isNaN(pendingOtherWidth) ? otherWidthSetting : pendingOtherWidth
    readonly property bool otherWidthOffered: analogWidthEditable
        && (otherWidthSetting > 0 || !isNaN(pendingOtherWidth)
            || (otherKindAm ? metrics.amBandwidthOffered : metrics.nfmBandwidthOffered) === true)
    readonly property int otherWidthStepFrom: {
        if (otherWidthConfigured > 0)
            return otherWidthConfigured;
        return otherKindAm ? Util.AM_DEFAULT_WIDTH_HZ : Util.NFM_DEFAULT_WIDTH_HZ;
    }
    readonly property bool otherWidthCanNarrow: analogWidthEditable && !rowScope
        && Util.nextWidthIn(otherWidths, otherWidthStepFrom, -1, analogWidthMax) > 0
    readonly property bool otherWidthCanWiden: analogWidthEditable && !rowScope
        && Util.nextWidthIn(otherWidths, otherWidthStepFrom, 1, analogWidthMax) > 0

    // An outstanding width request belongs to the kind it was sent for, and the
    // two sections swap kinds when the preset moves between NFM and AM, or an
    // nfm row comes on air over the AM preset or leaves: a request left standing
    // would read as the other kind's width, and step from it.
    onSectionAmChanged: forgetWidthRequests()

    function open() {
        // Whatever was outstanding belongs to the last time this was open, and on
        // Android the service may have been driven from elsewhere since.
        forgetRequests();
        chooseScope(false);
        visible = true;
    }

    /** Edit the default (false) or "this channel" (true), capturing the row on air for the latter. */
    function chooseScope(thisChannel) {
        forgetRequests();
        rowContext = thisChannel ? commands.scanRowContext() : ({});
        // The controls show the metrics' row: a context taken from a newer
        // snapshot names a row whose values they do not show yet, so the
        // choice waits for the metrics to catch up rather than step that row
        // from another one's values.
        rowScopeChosen = thisChannel && rowContext.active === true && rowContext.key === onAirRow && rowSynced;
        if (!rowScopeChosen)
            rowContext = ({});
    }

    /** A session edit of the captured row: @p field and @p action as the bridge names them. */
    function rowEdit(field, action, value) {
        commands.editScanRow(rowContext, field, action, value);
    }

    /**
     * "Use default" or "List value" for @p field: the reading changes to a value
     * the panel did not compute, so a step still outstanding for that field no
     * longer stands for it.
     */
    function rowAction(field, action) {
        if (field === commands.scanRowFieldGain) {
            pendingGain = NaN;
            gainTtl.stop();
        } else if (field === commands.scanRowFieldSquelch) {
            pendingSquelch = NaN;
            pendingSquelchMargin = NaN;
            squelchTtl.stop();
        } else if (field === commands.scanRowFieldWidth) {
            forgetWidthRequests();
        }
        rowEdit(field, action, {});
    }

    /** A tuner gain as the panel prints it: 0 is the tuner's automatic gain. */
    function gainText(db) {
        return db <= 0 ? qsTr("auto") : db + " dB";
    }

    /** A squelch reading as the panel prints it. */
    function squelchText(off, db) {
        return off ? qsTr("off") : Math.round(db) + " dB";
    }

    /** A squelch setting as the panel prints it: a dynamic squelch by its margin, a level as squelchText(). */
    function squelchSettingText(auto, noise, margin, off, db) {
        if (noise)
            return qsTr("noise +%1 dB").arg(margin);
        return auto ? qsTr("auto +%1 dB").arg(margin) : squelchText(off, db);
    }

    /** Drop every outstanding request and go back to reading the engine. */
    function forgetRequests() {
        pendingGain = NaN;
        pendingPpm = NaN;
        pendingSquelch = NaN;
        pendingSquelchMargin = NaN;
        gainTtl.stop();
        ppmTtl.stop();
        squelchTtl.stop();
        forgetWidthRequests();
    }

    /** Drop the outstanding channel width requests of both analog sections. */
    function forgetWidthRequests() {
        pendingAnalogWidth = NaN;
        pendingOtherWidth = NaN;
        analogWidthTtl.stop();
        otherWidthTtl.stop();
    }

    // The width command of the kind the section edits (sectionAm).
    function sendAnalogWidth(hz) {
        if (rowWidth)
            rowEdit(commands.scanRowFieldWidth, commands.scanRowEditSet, {"widthHz": hz});
        else if (sectionAm)
            commands.setAmBandwidthHz(hz);
        else
            commands.setNfmBandwidthHz(hz);
    }

    /**
     * Step the channel width through the common channel plans. The engine
     * refuses a width the DSP rate cannot filter, with a message, and keeps the
     * one it had; the pending value then expires back to the reading.
     */
    function stepAnalogWidth(direction) {
        if (!(direction > 0 ? analogWidthCanWiden : analogWidthCanNarrow))
            return;
        var next = Util.nextWidthIn(analogWidths, analogWidthStepFrom, direction, analogWidthMax);
        pendingAnalogWidth = next;
        analogWidthTtl.restart();
        sendAnalogWidth(next);
    }

    /**
     * Return the channel width to the unset default (0). Not a step to the
     * default's width: a save leaves the default out of the config, so a later
     * default reaches it, and the NFM default keeps its own rule (the channel
     * filter runs only at DSP rates of 20 kHz or more).
     */
    function resetAnalogWidth() {
        if (!analogWidthEditable || analogWidthConfigured <= 0 || rowScope)
            return;
        pendingAnalogWidth = 0;
        analogWidthTtl.restart();
        sendAnalogWidth(0);
    }

    // The width command of the other kind (otherKindAm).
    function sendOtherWidth(hz) {
        if (otherKindAm)
            commands.setAmBandwidthHz(hz);
        else
            commands.setNfmBandwidthHz(hz);
    }

    /** Step the other kind's width, as stepAnalogWidth() steps the section's. */
    function stepOtherWidth(direction) {
        if (!(direction > 0 ? otherWidthCanWiden : otherWidthCanNarrow))
            return;
        var next = Util.nextWidthIn(otherWidths, otherWidthStepFrom, direction, analogWidthMax);
        pendingOtherWidth = next;
        otherWidthTtl.restart();
        sendOtherWidth(next);
    }

    /** Return the other kind's width to its unset default (0). */
    function resetOtherWidth() {
        if (!analogWidthEditable || otherWidthConfigured <= 0 || rowScope)
            return;
        pendingOtherWidth = 0;
        otherWidthTtl.restart();
        sendOtherWidth(0);
    }

    /**
     * Nudge the tuner gain, staying inside what an R820T actually offers.
     *
     * A step that lands where the setting already is sends nothing: every
     * accepted gain command restarts the dongle (svc_rtl_set_gain sets
     * rtl_needs_restart), which drops audio and the spectrum — too much to spend
     * on a button press at the end of the range that changes no setting.
     */
    function stepGain(delta) {
        if (!gainSteppable)
            return;
        var next = gainDb + delta;
        if (next < 0)
            next = 0;
        if (next > 49)
            next = 49;
        if (next === gainDb)
            return;
        pendingGain = next;
        gainTtl.restart();
        if (rowGain)
            rowEdit(commands.scanRowFieldGain, commands.scanRowEditSet, {"gainDb": next});
        else
            commands.setTunerGain(next);
    }

    /** Nudge the crystal correction. Real dongles land within about ±100 ppm. */
    function stepPpm(delta) {
        var next = ppm + delta;
        if (next < -200)
            next = -200;
        if (next > 200)
            next = 200;
        if (next === ppm)
            return;
        pendingPpm = next;
        ppmTtl.restart();
        commands.setPpm(next);
    }

    /**
     * Nudge the squelch. Coarse steps: this is a threshold, not a measurement.
     *
     * Off sits one step below the floor. The floor itself is the readback's own:
     * pwr_to_dB() clamps what comes back at -120 dB, so a threshold below that
     * cannot be displayed, and a row's own level goes down to it too. A step
     * down stops on the floor, and the next one switches the squelch off --
     * which the engine spells 0 -- rather than pinning at a value the button
     * can no longer move; stepping up from off lands back on the floor. Above
     * it, -5 dB is the last threshold a step makes, because 0 is off; a level
     * set above it elsewhere stays put on a step up. A step always makes a
     * whole dB (issue #899): the app saves only levels its own controls make.
     */
    function stepSquelch(delta) {
        if (!squelchSteppable)
            return;
        var next = Util.squelchStep(squelchOff, squelchDb, delta, -120);
        if (isNaN(next))
            return;
        requestSquelchDb(next);
    }

    /** Ask for a level squelch of @p db (0 = off), on the row or the default. */
    function requestSquelchDb(db) {
        // The margin the panel shows, an Auto request still outstanding
        // included, read before that request is let go.
        var margin = squelchMargin;
        pendingSquelchMargin = NaN;
        pendingSquelch = db;
        squelchTtl.restart();
        // A row keeps its margin through a level, for a switch back to Auto.
        if (rowSquelch) {
            rowEdit(commands.scanRowFieldSquelch, commands.scanRowEditSet,
                {"squelchDb": Math.round(db), "squelchMarginDb": margin});
            return;
        }
        // The request's tag: what is saved waits for the decoder's answer to it.
        var request = commands.setSquelchDb(db);
        if (request)
            settingRequested("squelch", {mode: "level", db: db, off: db >= 0, request: request});
    }

    /**
     * Ask for a dynamic squelch, @p mode (commands.squelchModeAuto or
     * squelchModeNoise) with @p margin dB, on the row or the default.
     */
    function requestSquelchDynamic(mode, margin) {
        pendingSquelch = NaN;
        pendingSquelchMode = mode;
        pendingSquelchMargin = margin;
        squelchTtl.restart();
        if (rowSquelch) {
            rowEdit(commands.scanRowFieldSquelch, commands.scanRowEditSet,
                {"squelchMode": mode, "squelchMarginDb": margin});
            return;
        }
        var noise = mode === commands.squelchModeNoise;
        var request = noise ? commands.setSquelchNoise(margin) : commands.setSquelchAuto(margin);
        if (request)
            settingRequested("squelch", {mode: noise ? "noise" : "auto", margin: margin, request: request});
    }

    /**
     * Nudge the auto or noise squelch's margin, 1 dB a step within the range
     * the engine takes: a margin is a few dB of quieting or over the floor,
     * not a threshold.
     */
    function stepSquelchMargin(delta) {
        if (!squelchSteppable || !squelchDynamic)
            return;
        var next = Math.max(commands.squelchMarginMinDb, Math.min(commands.squelchMarginMaxDb, squelchMargin + delta));
        if (next === squelchMargin)
            return;
        requestSquelchDynamic(squelchNoise ? commands.squelchModeNoise : commands.squelchModeAuto, next);
    }

    /**
     * The dB | Auto | Noise choice (@p index 0, 1, 2). Auto and Noise start
     * from the margin the setting last ran, or the default; dB goes back to the
     * level the setting kept beneath it.
     */
    function chooseSquelchMode(index) {
        var current = squelchNoise ? 2 : (squelchAuto ? 1 : 0);
        if (!squelchSteppable || index === current)
            return;
        if (index === 1) {
            if (squelchAutoOffered)
                requestSquelchDynamic(commands.squelchModeAuto, squelchMargin);
            return;
        }
        if (index === 2) {
            if (squelchNoiseOffered)
                requestSquelchDynamic(commands.squelchModeNoise, squelchMargin);
            return;
        }
        var levelOff = metrics.configuredSquelchLevelOff === true;
        var db = rowSquelch ? metrics.effectiveSquelchDb : metrics.configuredSquelchDb;
        if (rowSquelch) {
            // A row's own level is whole dB from -120 to -1 (0 is off there),
            // so a legacy full-scale default comes back as -1 dB.
            requestSquelchDb(levelOff ? 0 : Math.min(-1, Math.max(-120, Math.round(db))));
            return;
        }
        // The default gets its level back exactly as stored: a legacy linear
        // full-scale threshold reads 0 dB, which sent as dB would mean off.
        // The pending reading says what comes back until the engine's arrives;
        // a refused request leaves the engine's reading at once. What is saved
        // is the level asked for, once the decoder has answered with it, if
        // the app's controls could make it.
        pendingSquelchMargin = NaN;
        pendingSquelch = levelOff ? 0 : Math.min(db, -0.001);
        squelchTtl.restart();
        var asked = commands.restoreSquelchLevel();
        if (asked)
            settingRequested("squelch", Object.assign({mode: "level", restore: true}, asked));
        else
            forgetSquelchRequest();
    }

    /** Drop an outstanding squelch request: the engine's reading is the truth again. */
    function forgetSquelchRequest() {
        pendingSquelch = NaN;
        pendingSquelchMargin = NaN;
        squelchTtl.stop();
    }

    /**
     * Issue #899 (B11): ask for the saved squelch to go. Once it has, the
     * note that replaces the button is read out, and a keyboard focus the
     * button held goes to the squelch choice, so it is not lost with it.
     */
    function clearSavedSquelch(hadFocus) {
        clearSavedSquelchRequested();
        Navigation.announce(sheet, savedSquelchCleared ? squelchClearedNote : squelchStoreErrorText,
            savedSquelchCleared ? squelchClearedNote.text : squelchStoreError);
        if (hadFocus && savedSquelchCleared)
            squelchModeControl.focusSegment();
    }

    Timer {
        id: gainTtl

        interval: sheet.requestTtlMs
        onTriggered: sheet.pendingGain = NaN
    }

    Timer {
        id: ppmTtl

        interval: sheet.requestTtlMs
        onTriggered: sheet.pendingPpm = NaN
    }

    Timer {
        id: squelchTtl

        interval: sheet.requestTtlMs
        onTriggered: {
            sheet.pendingSquelch = NaN;
            sheet.pendingSquelchMargin = NaN;
        }
    }

    Timer {
        id: analogWidthTtl

        interval: sheet.requestTtlMs
        onTriggered: sheet.pendingAnalogWidth = NaN
    }

    Timer {
        id: otherWidthTtl

        interval: sheet.requestTtlMs
        onTriggered: sheet.pendingOtherWidth = NaN
    }

    MicroLabel {
        text: qsTr("Radio")
    }

    // Issue #518: what the gain, squelch and width controls below edit while a
    // scan row is on air that takes "this channel" edits.
    SegmentedControl {
        objectName: "radioScope"
        visible: sheet.rowRadioFields !== 0
        width: parent.width
        model: [qsTr("All channels"), qsTr("This channel")]
        currentIndex: sheet.rowScope ? 1 : 0
        onSelected: function (index) {
            sheet.chooseScope(index === 1);
        }
    }
    ReadableText {
        objectName: "radioScopeNote"
        visible: sheet.rowScope
        width: parent.width
        wrapMode: Text.WordWrap
        text: qsTr("Gain, squelch and width changes apply to %1 for this session, not to the list or the defaults.").arg(
            sheet.rowContext.label || "")
        color: Theme.textSecondary
        font.pixelSize: Theme.fontSize(12)
    }

    AirspyControls {
        objectName: "radioAirspy"
        width: parent.width
        visible: sheet.airspyActive && !sheet.fixedInput
        // The device's own settings, gain stages included: held while "This
        // channel" is chosen, as the scope note leaves the defaults alone.
        enabled: !sheet.rowScope
        settings: metrics.airspy || ({})
        onEdited: function(key, value) {
            if (!sheet.rowScope)
                commands.setAirspy(key, value);
        }
    }
    // Where the gain and PPM rows would be, why there are none.
    ReadableText {
        objectName: "radioTunerNote"
        visible: sheet.fixedInput
        width: parent.width
        wrapMode: Text.WordWrap
        text: metrics.replayInput === true ? qsTr("An I/Q replay has no tuner controls: it plays what was recorded.")
                                           : qsTr("An I/Q stream has no tuner controls: adjust the radio in the sending program.")
        color: Theme.textSecondary
        font.pixelSize: Theme.fontSize(12)
    }
    Column {
        objectName: "radioGainRows"
        visible: !sheet.airspyActive && !sheet.fixedInput
        width: parent.width
        spacing: 8
        ReadableText {
            text: qsTr("Gain")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        Row {
            width: parent.width
            spacing: 10
            ReadableText {
                objectName: "radioGainValue"
                width: parent.width - 116
                anchors.verticalCenter: parent.verticalCenter
                text: (sheet.gainRowOverride && !sheet.rowGain) ? sheet.gainText(metrics.tunerGainDb)
                                                                 : sheet.gainText(sheet.gainDb)
                color: Theme.textPrimary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(14)
            }
            OutlineButton {
                objectName: "radioGainDown"
                width: 48
                text: "−"
                accessibleName: qsTr("Decrease Gain")
                enabled: sheet.gainSteppable
                onClicked: sheet.stepGain(-1)
            }
            OutlineButton {
                objectName: "radioGainUp"
                width: 48
                text: "+"
                accessibleName: qsTr("Increase Gain")
                enabled: sheet.gainSteppable
                onClicked: sheet.stepGain(1)
            }
        }
        // The steps above are this session's only (the saved system keeps its
        // gain); "This channel" says what it edits in its own note.
        ReadableText {
            objectName: "radioGainSessionNote"
            visible: !sheet.rowScope
            width: parent.width
            wrapMode: Text.WordWrap
            text: qsTr("Gain changes here last until you stop listening.")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
        // "This channel": follow the default, offered when the list sets the
        // gain, or go back to the list's value, offered while the row runs an edit.
        Row {
            objectName: "radioGainRowActions"
            visible: sheet.rowGain && ((metrics.scanRowListed | metrics.scanRowEdited)
                & commands.scanRowFieldGain) !== 0
            spacing: 8
            OutlineButton {
                objectName: "radioGainRowInherit"
                visible: (metrics.scanRowListed & commands.scanRowFieldGain) !== 0
                text: qsTr("Use default")
                accessibleName: qsTr("This Channel Uses the Default Gain")
                onClicked: sheet.rowAction(commands.scanRowFieldGain, commands.scanRowEditInherit)
            }
            OutlineButton {
                objectName: "radioGainRowReset"
                visible: (metrics.scanRowEdited & commands.scanRowFieldGain) !== 0
                text: qsTr("List value")
                accessibleName: qsTr("This Channel Back to Its List Gain")
                onClicked: sheet.rowAction(commands.scanRowFieldGain, commands.scanRowEditReset)
            }
        }
        // Shown only while the parked trunk-scan target runs its own gain: says the
        // target owns the reading above, and which default the buttons are changing.
        Row {
            objectName: "radioGainRowNote"
            visible: sheet.gainRowOverride && !sheet.rowGain
            spacing: 8
            Rectangle {
                objectName: "radioGainRowBadge"
                implicitWidth: gainRowBadge.implicitWidth + 14
                implicitHeight: Math.max(20, gainRowBadge.implicitHeight + 8)
                anchors.verticalCenter: parent.verticalCenter
                radius: 5
                color: "transparent"
                border.width: 1
                border.color: Theme.controlBorder

                ReadableText {
                    id: gainRowBadge
                    anchors.centerIn: parent
                    text: qsTr("target")
                    font.family: Theme.mono
                    font.pixelSize: Theme.fontSize(10)
                    font.letterSpacing: 1
                    color: Theme.cyan
                }
            }
            ReadableText {
                objectName: "radioGainDefault"
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("default %1").arg(sheet.gainText(sheet.gainDb))
                color: Theme.textSecondary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(12)
            }
        }
    }

    // Issue #936: the receiver's level, live (no hold), under whichever of the
    // gain controls or the "no tuner controls" note is shown, so stepping the
    // gain down shows CLIP clearing; with what to do about it while it needs
    // something. Named at the readings' pace.
    Column {
        objectName: "radioInputLevel"
        visible: metrics.radioInput === true && metrics.inputLevelSeen === true && metrics.inputLevelState !== "none"
        width: parent.width
        spacing: 4
        readonly property bool reading: metrics.inputLevelState === "reading"
        LiveText {
            objectName: "radioInputLevelText"
            width: parent.width
            wrapMode: Text.Wrap
            step: [metrics.inputLevelState, metrics.inputLevelStatus].join("|")
            text: parent.reading
                ? Util.fill(qsTr("%1 %2 · peak %3 dBFS · clip %4%"), [metrics.inputLevelLabel, metrics.inputLevelStatus, metrics.inputLevelPeak, metrics.inputLevelClip])
                : Util.fill(qsTr("%1 · no recent samples"), [metrics.inputLevelLabel])
            color: parent.reading && metrics.inputLevelAlert ? Theme.alert : Theme.textSecondary
            font.family: Theme.mono
            font.pixelSize: Theme.fontSize(12)
        }
        LiveText {
            objectName: "radioInputLevelAdvice"
            width: parent.width
            visible: parent.reading && metrics.inputLevelAdvice.length > 0
            wrapMode: Text.Wrap
            text: metrics.inputLevelAdvice
            color: metrics.inputLevelAlert ? Theme.alert : Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
    }

    Column {
        width: parent.width
        spacing: 8
        ReadableText {
            text: qsTr("Squelch")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        // A fixed threshold in dB, the auto squelch (a margin over each
        // channel's own noise floor) or the noise squelch (an FM channel's
        // quieting, as a radio's squelch): the same whatever the dongle,
        // antenna or gain.
        SegmentedControl {
            id: squelchModeControl
            objectName: "radioSquelchMode"
            visible: sheet.squelchAutoOffered
            width: parent.width
            enabled: sheet.squelchSteppable
            model: sheet.squelchNoiseOffered ? [qsTr("dB"), qsTr("Auto"), qsTr("Noise")] : [qsTr("dB"), qsTr("Auto")]
            currentIndex: sheet.squelchNoise ? 2 : (sheet.squelchAuto ? 1 : 0)
            onSelected: function (index) {
                sheet.chooseSquelchMode(index);
            }
        }
        Row {
            width: parent.width
            spacing: 10
            Text {
                id: squelchValueText
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: squelchValueText.Accessible.focusable
                objectName: "radioSquelchValue"
                width: parent.width - 116
                anchors.verticalCenter: parent.verticalCenter
                text: sheet.squelchReading
                // Read aloud as the terminal prints it, row note, default and floor included.
                Accessible.role: !Navigation.allows(squelchValueText) || !visible ? Accessible.Pane : Accessible.StaticText
                Accessible.name: squelchSpeech.spoken
                Accessible.focusable: Navigation.allows(squelchValueText) && visible
                Accessible.ignored: !Navigation.allows(squelchValueText) || !visible
                // The auto and noise squelch readings move every tick (issue #782): heard at
                // once when the gate opens or closes or the setting changes, else at their pace.
                SpeechPacer {
                    id: squelchSpeech
                    shown: Navigation.allows(squelchValueText) && squelchValueText.visible
                    step: sheet.squelchStep
                    read: function () {
                        return sheet.squelchRowOverride ? metrics.squelchReadout
                            : (sheet.squelchDetail !== "" ? sheet.squelchReading + " (" + sheet.squelchDetail + ")"
                                : sheet.squelchReading);
                    }
                }
                color: Theme.textPrimary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(14)
            }
            // In Auto and Noise the buttons step the margin, 1 dB at a time.
            OutlineButton {
                objectName: "radioSquelchDown"
                width: 48
                text: "−"
                accessibleName: sheet.squelchDynamic ? qsTr("Decrease Squelch Margin") : qsTr("Decrease Squelch")
                enabled: sheet.squelchSteppable
                onClicked: sheet.squelchDynamic ? sheet.stepSquelchMargin(-1) : sheet.stepSquelch(-5)
            }
            OutlineButton {
                objectName: "radioSquelchUp"
                width: 48
                text: "+"
                accessibleName: sheet.squelchDynamic ? qsTr("Increase Squelch Margin") : qsTr("Increase Squelch")
                enabled: sheet.squelchSteppable
                onClicked: sheet.squelchDynamic ? sheet.stepSquelchMargin(1) : sheet.stepSquelch(5)
            }
        }
        // The dynamic squelch in force: the floor it opens over ("learning"
        // until it has one), the quieting the noise squelch reads, or why it is
        // off here (no radio input, a digital channel); first "default" while
        // that is the app's default from Settings.
        LiveText {
            objectName: "radioSquelchAutoStatus"
            step: sheet.squelchStep
            visible: sheet.squelchDetail !== ""
            width: parent.width
            text: sheet.squelchDetail
            wrapMode: Text.Wrap
            color: Theme.textSecondary
            font.family: Theme.mono
            font.pixelSize: Theme.fontSize(12)
        }
        // "This channel": follow the default, offered when the list sets the
        // squelch, or go back to the list's value, offered while the row runs an edit.
        Row {
            objectName: "radioSquelchRowActions"
            visible: sheet.rowSquelch && ((metrics.scanRowListed | metrics.scanRowEdited)
                & commands.scanRowFieldSquelch) !== 0
            spacing: 8
            OutlineButton {
                objectName: "radioSquelchRowInherit"
                visible: (metrics.scanRowListed & commands.scanRowFieldSquelch) !== 0
                text: qsTr("Use default")
                accessibleName: qsTr("This Channel Uses the Default Squelch")
                onClicked: sheet.rowAction(commands.scanRowFieldSquelch, commands.scanRowEditInherit)
            }
            OutlineButton {
                objectName: "radioSquelchRowReset"
                visible: (metrics.scanRowEdited & commands.scanRowFieldSquelch) !== 0
                text: qsTr("List value")
                accessibleName: qsTr("This Channel Back to Its List Squelch")
                onClicked: sheet.rowAction(commands.scanRowFieldSquelch, commands.scanRowEditReset)
            }
        }
        // Shown only while the row on air overrides the squelch: says the row owns the
        // reading above, and which default the buttons are changing.
        Row {
            objectName: "radioSquelchRowNote"
            visible: sheet.squelchRowOverride && !sheet.rowSquelch
            spacing: 8
            Rectangle {
                objectName: "radioSquelchRowBadge"
                implicitWidth: rowBadge.implicitWidth + 14
                implicitHeight: Math.max(20, rowBadge.implicitHeight + 8)
                anchors.verticalCenter: parent.verticalCenter
                radius: 5
                color: "transparent"
                border.width: 1
                border.color: Theme.controlBorder

                ReadableText {
                    id: rowBadge
                    anchors.centerIn: parent
                    text: qsTr("row")
                    font.family: Theme.mono
                    font.pixelSize: Theme.fontSize(10)
                    font.letterSpacing: 1
                    color: Theme.cyan
                }
            }
            ReadableText {
                objectName: "radioSquelchDefault"
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("default %1").arg(sheet.squelchSettingText(sheet.squelchAuto, sheet.squelchNoise,
                    sheet.squelchMargin, sheet.squelchOff, sheet.squelchDb))
                color: Theme.textSecondary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(12)
            }
        }
        // Issue #899: what a squelch edit here lasts for, on a session that
        // saves nothing (Explore, a scan list), or what sets it in a search.
        ReadableText {
            objectName: "radioSquelchSessionNote"
            visible: !sheet.rowScope && (sheet.searchOwnsSquelch || !sheet.savesToSystem)
            width: parent.width
            wrapMode: Text.WordWrap
            text: sheet.searchOwnsSquelch ? qsTr("Squelch comes from the search range while it searches.")
                                          : qsTr("Squelch changes here last until you stop listening. Settings sets the default.")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
        // Issue #899 (B11): the saved system's own squelch out, from the next
        // start; this session keeps running what it runs. As "This channel"'s
        // Use default: a content-width button, with when it applies under it.
        Column {
            objectName: "radioSquelchClearRow"
            visible: sheet.savesToSystem && !sheet.rowScope && sheet.savedSquelch.length > 0
            width: parent.width
            spacing: 4
            OutlineButton {
                id: squelchClearButton
                objectName: "radioSquelchClearSaved"
                text: qsTr("Remove saved squelch")
                accessibleName: qsTr("Remove Saved Squelch From This System")
                onClicked: sheet.clearSavedSquelch(activeFocus)
            }
            ReadableText {
                width: parent.width
                wrapMode: Text.WordWrap
                text: qsTr("Applies from the next start.")
                color: Theme.textSecondary
                font.pixelSize: Theme.fontSize(12)
            }
        }
        // The saved squelch could not be cleared or saved: it still applies at
        // the next start, whatever the setting now.
        ReadableText {
            id: squelchStoreErrorText
            objectName: "radioSquelchStoreError"
            visible: sheet.savesToSystem && !sheet.rowScope && sheet.squelchStoreError.length > 0
            width: parent.width
            wrapMode: Text.WordWrap
            text: sheet.squelchStoreError
            color: Theme.alert
            font.pixelSize: Theme.fontSize(12)
        }
        // A level the app cannot save; shown while that level is the setting.
        ReadableText {
            id: squelchSaveErrorText
            objectName: "radioSquelchSaveError"
            visible: sheet.savesToSystem && !sheet.rowScope && sheet.squelchSaveError.length > 0
                && !sheet.squelchDynamic
            width: parent.width
            wrapMode: Text.WordWrap
            text: sheet.squelchSaveError
            color: Theme.alert
            font.pixelSize: Theme.fontSize(12)
        }
        ReadableText {
            id: squelchClearedNote
            objectName: "radioSquelchClearedNote"
            visible: sheet.savesToSystem && !sheet.rowScope && sheet.savedSquelchCleared
            width: parent.width
            wrapMode: Text.WordWrap
            text: qsTr("Saved squelch cleared for the next start.")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
    }

    Column {
        objectName: "radioPpmRows"
        visible: !sheet.airspyActive && !sheet.fixedInput
        width: parent.width
        spacing: 8
        ReadableText {
            text: qsTr("PPM")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        Row {
            width: parent.width
            spacing: 10
            ReadableText {
                objectName: "radioPpmValue"
                width: parent.width - 116
                anchors.verticalCenter: parent.verticalCenter
                text: String(sheet.ppm)
                color: Theme.textPrimary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(14)
            }
            OutlineButton {
                objectName: "radioPpmDown"
                width: 48
                text: "−"
                accessibleName: qsTr("Decrease PPM")
                onClicked: sheet.stepPpm(-1)
            }
            OutlineButton {
                objectName: "radioPpmUp"
                width: 48
                text: "+"
                accessibleName: qsTr("Increase PPM")
                onClicked: sheet.stepPpm(1)
            }
        }
    }

    Rectangle {
        width: parent.width
        height: 1
        color: Theme.divider
    }

    // ---- Modulation ----
    ReadableText {
        width: parent.width
        visible: sheet.savesToSystem || sheet.saveError.length > 0
        text: sheet.saveError.length > 0 ? sheet.saveError
            : qsTr("Squelch defaults, modulation and Listening for are saved to this system.")
        wrapMode: Text.WordWrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(12)
        color: Theme.textSecondary
    }

    // Its own control rather than a decode chip, because it answers a
    // different question: not what to look for, but how the site sends
    // it. A simulcast P25 system reads as noise on C4FM and never locks,
    // and that is the single most common reason a real signal decodes
    // nothing.
    ReadableText {
        text: qsTr("Modulation")
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.textSecondary
    }

    // GFSK is the third choice because it is a state the session can
    // already be in — the DMR and EDACS/ProVoice presets select it — and
    // a two-entry control could only show it as C4FM, then offer no way
    // back to it once the user tried something else.
    SegmentedControl {
        objectName: "radioModulation"
        width: parent.width
        model: [qsTr("C4FM"), qsTr("QPSK / simulcast"), qsTr("GFSK")]
        currentIndex: metrics.modulation
        onSelected: function (index) {
            if (commands.setModulation(index))
                sheet.settingRequested("modulation", index);
        }
    }

    // ---- Decode ----
    ReadableText {
        text: qsTr("Listening for")
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.textSecondary
    }

    Flow {
        width: parent.width
        spacing: 8

        Repeater {
            // The simulcast entry is a modulation choice wearing a decode
            // chip's clothes; it has its own control above, so it would
            // appear here as a duplicate that changes nothing.
            model: Util.DECODE_MODES.filter(function (m) {
                return m.flag !== "-mq";
            })

            DecodeChip {
                required property var modelData

                readonly property int mode: commands.decodeModeForFlag(modelData.flag)

                objectName: "radioDecode_" + modelData.short
                text: modelData.short
                // AM needs the radio's I/Q (issue #524): on audio that arrives
                // demodulated the engine would refuse it, so it is not offered.
                enabled: modelData.iqOnly !== true || metrics.radioInput === true
                selected: mode >= 0 && mode === metrics.decodeMode
                onClicked: {
                    if (mode >= 0 && commands.setDecodeMode(mode))
                        sheet.settingRequested("decodeFlag", modelData.flag);
                }
            }
        }
    }

    // Why the AM chip is greyed out, rather than leaving a dead control. The
    // sheet opens only on a radio input, but stays open across a live switch to
    // audio that arrives demodulated, where the chip goes grey under the reader.
    ReadableText {
        objectName: "radioDecodeIqNote"
        visible: metrics.radioInput !== true
        width: parent.width
        wrapMode: Text.WordWrap
        text: qsTr("AM needs a radio (I/Q) input; this audio arrives already demodulated.")
        color: Theme.textSecondary
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(12)
    }

    // ---- Analog ----
    // The analog channel filter's width (NFM, or AM under the AM preset): the
    // full RF passband the monitor keeps, not the tuner or the audio bandwidth.
    // It has to fit the DSP rate.
    Column {
        objectName: "radioAnalogSection"
        visible: sheet.analogWidthOffered
        width: parent.width
        spacing: 8
        ReadableText {
            objectName: "radioAnalogSectionTitle"
            text: sheet.sectionAm ? qsTr("AM channel width") : qsTr("NFM channel width")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        Row {
            objectName: "radioAnalogBandwidth"
            width: parent.width
            spacing: 10
            Text {
                id: analogBandwidthValueText
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: analogBandwidthValueText.Accessible.focusable
                objectName: "radioAnalogBandwidthValue"
                width: parent.width - 116
                anchors.verticalCenter: parent.verticalCenter
                // "6 kHz (default)" or "12.5 kHz (DSP-limited)" wraps at large text rather than being cut.
                wrapMode: Text.WordWrap
                text: sheet.analogWidthReading
                // Read aloud as the terminal prints it, row note and default included.
                Accessible.role: !Navigation.allows(analogBandwidthValueText) || !visible ? Accessible.Pane : Accessible.StaticText
                Accessible.name: !Navigation.allows(analogBandwidthValueText) || !visible ? "" : sheet.analogRowOverride ? metrics.analogBandwidthReading : sheet.analogWidthReading
                Accessible.focusable: Navigation.allows(analogBandwidthValueText) && visible
                Accessible.ignored: !Navigation.allows(analogBandwidthValueText) || !visible
                color: Theme.textPrimary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(14)
            }
            OutlineButton {
                objectName: "radioAnalogBandwidthDown"
                width: 48
                text: "−"
                accessibleName: qsTr("Narrower Channel")
                enabled: sheet.analogWidthCanNarrow
                onClicked: sheet.stepAnalogWidth(-1)
            }
            OutlineButton {
                objectName: "radioAnalogBandwidthUp"
                width: 48
                text: "+"
                accessibleName: qsTr("Wider Channel")
                enabled: sheet.analogWidthCanWiden
                onClicked: sheet.stepAnalogWidth(1)
            }
        }
        // "This channel": follow the default, offered when the list sets the
        // width, or go back to the list's value, offered while the row runs an edit.
        Row {
            objectName: "radioAnalogBandwidthRowActions"
            visible: sheet.rowWidth && ((metrics.scanRowListed | metrics.scanRowEdited)
                & commands.scanRowFieldWidth) !== 0
            spacing: 8
            OutlineButton {
                objectName: "radioAnalogBandwidthRowInherit"
                visible: (metrics.scanRowListed & commands.scanRowFieldWidth) !== 0
                text: qsTr("Use default")
                accessibleName: qsTr("This Channel Uses the Default Width")
                onClicked: sheet.rowAction(commands.scanRowFieldWidth, commands.scanRowEditInherit)
            }
            OutlineButton {
                objectName: "radioAnalogBandwidthRowReset"
                visible: (metrics.scanRowEdited & commands.scanRowFieldWidth) !== 0
                text: qsTr("List value")
                accessibleName: qsTr("This Channel Back to Its List Width")
                onClicked: sheet.rowAction(commands.scanRowFieldWidth, commands.scanRowEditReset)
            }
        }
        // Shown only while the row on air sets its own width: says the row owns
        // the reading above, and which default the stepper is changing.
        Row {
            objectName: "radioAnalogBandwidthRowNote"
            visible: sheet.analogRowOverride && !sheet.rowWidth
            spacing: 8
            Rectangle {
                objectName: "radioAnalogBandwidthRowBadge"
                implicitWidth: analogRowBadge.implicitWidth + 14
                implicitHeight: Math.max(20, analogRowBadge.implicitHeight + 8)
                anchors.verticalCenter: parent.verticalCenter
                radius: 5
                color: "transparent"
                border.width: 1
                border.color: Theme.controlBorder

                ReadableText {
                    id: analogRowBadge
                    anchors.centerIn: parent
                    text: qsTr("row")
                    font.family: Theme.mono
                    font.pixelSize: Theme.fontSize(10)
                    font.letterSpacing: 1
                    color: Theme.cyan
                }
            }
            ReadableText {
                objectName: "radioAnalogBandwidthRowDefault"
                anchors.verticalCenter: parent.verticalCenter
                text: sheet.analogWidthDefaultText
                color: Theme.textSecondary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(12)
            }
        }
        // Back to the unset default, offered while an explicit width is set.
        OutlineButton {
            objectName: "radioAnalogBandwidthDefault"
            visible: sheet.analogWidthConfigured > 0 && !sheet.rowScope
            width: parent.width
            text: qsTr("Use the default width")
            accessibleName: qsTr("Default Channel Width")
            enabled: sheet.analogWidthEditable
            onClicked: sheet.resetAnalogWidth()
        }
        // Outside the preset, with no analog row on air: what the setting is for.
        ReadableText {
            objectName: "radioAnalogBandwidthIdleNote"
            visible: !sheet.analogWidthInForce && sheet.analogWidthEditable
            width: parent.width
            wrapMode: Text.WordWrap
            text: qsTr("Used when NFM is chosen, which needs a width the DSP rate can filter.")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
        // Why the stepper is greyed out, rather than leaving a dead control. On
        // audio input with a rigctl peer (a live switch to it while the sheet is
        // open, issue #621) the width is the peer's passband, which the
        // monitor's Passband row sets.
        ReadableText {
            objectName: "radioAnalogBandwidthNote"
            visible: !sheet.analogWidthEditable
            width: parent.width
            wrapMode: Text.WordWrap
            text: metrics.peerPassband === true
                ? qsTr("On this input the rigctl peer demodulates; set its passband from the Monitor's Passband row.")
                : qsTr("The channel width filters a radio input; this audio arrives already demodulated.")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
    }

    // The explicit width of the other analog kind (AM, or NFM under the AM
    // preset): a setting for the next switch to it, with no reading in force.
    Column {
        objectName: "radioAnalogOtherSection"
        visible: sheet.otherWidthOffered
        width: parent.width
        spacing: 8
        ReadableText {
            objectName: "radioAnalogOtherSectionTitle"
            text: sheet.otherKindAm ? qsTr("AM channel width") : qsTr("NFM channel width")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        Row {
            objectName: "radioAnalogOtherBandwidth"
            width: parent.width
            spacing: 10
            ReadableText {
                objectName: "radioAnalogOtherBandwidthValue"
                width: parent.width - 116
                anchors.verticalCenter: parent.verticalCenter
                text: sheet.otherWidthConfigured > 0 ? Util.widthKhzText(sheet.otherWidthConfigured) : qsTr("default")
                color: Theme.textPrimary
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(14)
            }
            OutlineButton {
                objectName: "radioAnalogOtherBandwidthDown"
                width: 48
                text: "−"
                accessibleName: sheet.otherKindAm ? qsTr("Narrower AM Channel") : qsTr("Narrower NFM Channel")
                enabled: sheet.otherWidthCanNarrow
                onClicked: sheet.stepOtherWidth(-1)
            }
            OutlineButton {
                objectName: "radioAnalogOtherBandwidthUp"
                width: 48
                text: "+"
                accessibleName: sheet.otherKindAm ? qsTr("Wider AM Channel") : qsTr("Wider NFM Channel")
                enabled: sheet.otherWidthCanWiden
                onClicked: sheet.stepOtherWidth(1)
            }
        }
        OutlineButton {
            objectName: "radioAnalogOtherBandwidthDefault"
            visible: sheet.otherWidthConfigured > 0 && !sheet.rowScope
            width: parent.width
            text: qsTr("Use the default width")
            accessibleName: sheet.otherKindAm ? qsTr("Default AM Channel Width") : qsTr("Default NFM Channel Width")
            enabled: sheet.analogWidthEditable
            onClicked: sheet.resetOtherWidth()
        }
        ReadableText {
            objectName: "radioAnalogOtherBandwidthIdleNote"
            width: parent.width
            wrapMode: Text.WordWrap
            text: sheet.otherKindAm
                ? qsTr("Used when AM is chosen, which needs a width the DSP rate can filter.")
                : qsTr("Used when NFM is chosen, which needs a width the DSP rate can filter.")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
    }

    // ---- Record I/Q (issue #940) ----
    Rectangle {
        visible: sheet.iqRecorder !== null
        width: parent.width
        height: 1
        color: Theme.divider
    }
    Column {
        objectName: "radioIqSection"
        visible: sheet.iqRecorder !== null
        width: parent.width
        spacing: 8
        ReadableText {
            objectName: "radioIqTitle"
            text: qsTr("Record I/Q")
            color: Theme.textSecondary
            font.pixelSize: Theme.fontSize(14)
        }
        LiveText {
            objectName: "radioIqStatus"
            width: parent.width
            wrapMode: Text.Wrap
            // The size and time move every second; a new phase, the limit or a stall is heard at once.
            step: !sheet.iqRecorder ? "" : [sheet.iqRecorder.phase, sheet.iqLimitReached,
                                            !!sheet.iqStore && sheet.iqStore.liveStalled === true].join("|")
            text: sheet.iqStatus
            color: Theme.textPrimary
            font.pixelSize: Theme.fontSize(14)
        }
        ReadableText {
            objectName: "radioIqNote"
            visible: text.length > 0
            width: parent.width
            wrapMode: Text.Wrap
            text: sheet.iqNote
            color: sheet.iqLimitReached || (!!sheet.iqRecorder && sheet.iqRecorder.recording && !!sheet.iqStore
                                            && sheet.iqStore.liveStalled) || (!!sheet.iqRecorder && sheet.iqRecorder.phase === "idle")
                   ? Theme.alert : Theme.textSecondary
            font.pixelSize: Theme.fontSize(12)
        }
        OutlineButton {
            objectName: "radioIqCaptures"
            width: parent.width
            text: qsTr("View captures")
            onClicked: sheet.capturesRequested()
        }
    }

    OutlineButton {
        objectName: "radioSheetDone"
        width: parent.width
        text: qsTr("Done")
        onClicked: sheet.visible = false
    }
}
