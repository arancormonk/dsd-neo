// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Window
import "ReceiverText.js" as ReceiverText
import "Util.js" as Util

Rectangle {
    id: screen

    property int editRow: -1
    property string editUid: ""
    property var draft: ({})
    property var entries: []
    property string validationText: ""
    property Item validationField: null
    property bool validationRevealPending: false
    // Why the last target CSV import was refused (issues #829, #832), on a
    // line of its own under the Entries choice, so Validate and Save, which
    // rewrite the validation line, never hide it. A screen reader hears it
    // once per failure, as an alert. It stays through a retry, a cancel and
    // an answer that came too late, and goes with a chosen target CSV, a
    // change of target source or another draft.
    property string targetImportProblem: ""
    property bool importRevealPending: false
    property string announced: ""
    property int announcements: 0
    // Bumped by every choice of target CSV or of target source, so a pick
    // that comes back after a newer choice is dropped (issue #829).
    property int targetsGeneration: 0
    readonly property bool csvMode: draft.targetSource === "csv"
    property var targetRows: []
    // Whether targetRows are what the file has. Not when it could not be read, nor while nobody knows the files.
    property bool targetsRead: false
    // The files that were picked here, by field, each with the mark of what was shown: Save takes no other one for it.
    property var pickedFiles: ({})
    // Shared files: which version of the target file the preview is of. Another one while the targets are not a file's,
    // before the files were listed, and when the file or its record can be read again.
    readonly property string targetsVersion: {
        void importedFiles.revision;
        return importedFiles.shared && csvMode ? [importedFiles.listed, importedFiles.markOf(draft.targetsCsvPath || ""), importedFiles.countedRows(draft.targetsCsvPath || "")].join(" ") : "";
    }
    onTargetsVersionChanged: {
        if (visible && csvMode && draft.targetsCsvPath)
            readTargets();
    }
    // Whether validationText is about the target file as it was read.
    property bool validationOfTargets: false
    property bool advancedOpen: false
    property int gainMode: 0
    property bool ppmSet: false
    property bool bandwidthSet: false
    property string gainText: ""
    property string ppmText: ""
    property string bandwidthText: ""
    property string portText: ""
    property var timingText: ({})
    property var entryInputText: ({})
    // The scan-list protocols in picker order (issue #890), from the one C++ catalog the target
    // generator, the known-frequency names and the entry editor read too.
    readonly property var protocolIds: scanLists.protocols.map(function (p) {
        return p.id;
    })
    readonly property var protocolLabels: scanLists.protocols.map(function (p) {
        return p.label;
    })
    // Bumped by every entry edit made in place (setEntry()), so what reads the entries' protocols
    // and switches sees it.
    property int entriesRevision: 0
    // Issue #890 (D3): whether a target this list scans is TETRA DMO, which runs the whole session
    // at 72 kHz: App default is 72 kHz, and another bandwidth is refused at start.
    // Issue #924: the receiver the list starts on now, the app receiver's
    // while one is set (sessionArgs.withAppReceiver(), the start's own rule),
    // bound to prefs.appReceiver so a change shows at once.
    readonly property var appReceiver: prefs.appReceiver || ({})
    readonly property bool appReceiverSet: ReceiverText.isSet(appReceiver)
    readonly property string effectiveSourceType: {
        var receiver = appReceiver; // dependency: follow a change of receiver
        var kind = draft.sourceType || "usb";
        return sessionArgs.withAppReceiver({sourceType: kind}).sourceType || kind;
    }
    // One predicate for the RTL gain's display, validation and Save (the
    // list's and each entry's): the list's own tuner or the app receiver it
    // starts on is an RTL tuner.
    readonly property bool gainShown: draft.sourceType !== "airspy" || effectiveSourceType !== "airspy"
    readonly property bool tetraTargets: {
        void entriesRevision;
        void entries;
        void draft;
        // Of shared files what is shown: the file can be another one by now.
        if (importedFiles.shared && csvMode)
            return targetRows.some(function (row) {
                return scanLists.protocolForType(row.type).id === "tetra_dmo";
            });
        return scanListStarter.hasTetraTargets(selectedDraft());
    }

    // Match the wizard's ASCII checks and explicit fallback values. Locale-aware
    // validators accept digits/grouping that JavaScript's Number cannot parse.
    function parseIntStrict(text, bottom, top) {
        if (!/^-?[0-9]+$/.test(text))
            return NaN;
        var value = Number(text);
        return isFinite(value) && value >= bottom && value <= top ? value : NaN;
    }

    function frequencyValid(text) {
        return /^[0-9]{1,5}(\.[0-9]{0,6})?$/.test(text) && sessionArgs.freqValid(text);
    }

    function setDraft(field, value) {
        var copy = Object.assign({}, draft);
        copy[field] = value;
        draft = copy;
    }

    function revealFocus() {
        if (validationRevealPending || importRevealPending) {
            revealValidation();
            return;
        }
        var window = screen.Window.window;
        if (window)
            Theme.revealFocus(scroll, content, window.activeFocusItem);
    }
    // Reveals the one message waiting to be seen: the validation line's or
    // the import problem's, whichever came last (each takes the reveal from
    // the other).
    function revealValidation() {
        if (!visible || advancedAnimation.running)
            return;
        // PlexTextField includes its error in its height. Reveal the whole field
        // after layout; scroll.height already excludes the keyboard rectangle.
        if (validationRevealPending && validationText.length)
            Theme.revealFocus(scroll, content, validationField || validationMessage);
        else if (importRevealPending && targetImportProblem.length)
            Theme.revealFocus(scroll, content, targetImportProblemLine);
    }
    function showValidation(text, field, ofTargets) {
        validationOfTargets = ofTargets === true;
        validationField = field || null;
        validationText = text;
        validationRevealPending = text.length > 0;
        if (validationRevealPending)
            importRevealPending = false;
        // Also handle repeated failures whose text and geometry do not change.
        validationRevealTimer.restart();
    }
    // The import problem's reveal runs after layout, from a timer the screen
    // owns: openFor() and a close stop it with the screen's other state.
    Timer {
        id: importRevealTimer
        interval: 0
        onTriggered: screen.revealValidation()
    }
    // The other reveals wait for layout the same way, on timers the screen
    // owns rather than Qt.callLater(): a call still queued when the screen
    // goes (Main torn down) would otherwise run on it after its context ended.
    Timer {
        id: validationRevealTimer
        interval: 0
        onTriggered: screen.revealValidation()
    }
    Timer {
        id: focusRevealTimer
        interval: 0
        onTriggered: screen.revealFocus()
    }
    Connections {
        target: screen.Window.window
        function onActiveFocusItemChanged() {
            if (Navigation.contains(content, screen.Window.window.activeFocusItem)) {
                screen.validationRevealPending = false;
                screen.importRevealPending = false;
            }
            if (screen.visible)
                focusRevealTimer.restart();
        }
    }

    function showImportProblem(text) {
        targetImportProblem = text;
        validationRevealPending = false;
        importRevealPending = true;
        // Also handle a repeated failure whose text and geometry do not change.
        importRevealTimer.restart();
        Navigation.announce(screen, targetImportProblemLine, text);
    }
    function clearImportProblem() {
        targetImportProblem = "";
        importRevealPending = false;
        importRevealTimer.stop();
    }

    // Everything here that says something of the target file, as that is now: its rows, how many, what they need of the
    // bandwidth (tetraTargets), and whether they can be used. What a check of the version before said goes with it. Of
    // shared files that were not listed yet nothing is said but that.
    function readTargets() {
        var known = importedFiles.listed;
        var preview = known ? importedFiles.targetPreview(draft.targetsCsvPath) : {ok: true};
        targetsRead = known && preview.ok;
        targetRows = preview.rows || [];
        if (!preview.ok || validationOfTargets)
            showValidation(preview.ok ? "" : preview.error, null, true);
    }

    // Takes @p file, a picker's entry or an import's result, for the field @p field. False when it is another one by
    // now: that is said, and the picker shows again what the list has.
    function takePicked(field, file) {
        if (!file.path || importedFiles.isStill(file.path, file.mark || "")) {
            pickedFiles = Util.withPick(pickedFiles, field, file);
            return true;
        }
        showValidation(importedFiles.changedText);
        draft = Object.assign({}, draft);
        return false;
    }

    // Whether each picked file is still the one that was shown.
    function pickedStay() {
        if (importedFiles.arePicked(csvMode ? pickedFiles : Util.withPick(pickedFiles, "targetsCsvPath", null)))
            return true;
        showValidation(importedFiles.changedText);
        return false;
    }

    function selectTargets(path) {
        clearImportProblem();
        targetsGeneration++;
        draft = Object.assign({}, draft, {
            "targetSource": "csv",
            "targetsCsvPath": path
        });
        showValidation("");
        readTargets();
    }

    // #832: which draft an import belongs to. Every openFor() and every close
    // takes the next, so a copy that answers late never lands in another list.
    // The targets generation (issue #829) also drops a pick that comes back
    // after a newer choice of target CSV or target source.
    property int importGeneration: 0
    function importContext() {
        return {
            generation: importGeneration,
            targets: targetsGeneration
        };
    }
    function importWanted(context) {
        return context.generation === importGeneration && context.targets === targetsGeneration;
    }
    function stopImport() {
        importGeneration++;
        targetImport.cancel();
    }
    // Closing the editor, by any route, ends a pick still out.
    onVisibleChanged: {
        importedFiles.watch(screen, visible);
        if (!visible) {
            stopImport();
            importRevealTimer.stop();
        }
    }

    function importTargets() {
        targetImport.pick("trunkTargets", importContext());
    }
    // A target CSV already chosen (#831: opened from another app), for the
    // draft openFor() just started: called after it, since openFor() ends any
    // import. False while another import of this editor runs.
    function importTargetsFrom(ref, name) {
        if (targetImport.active)
            return false;
        return targetImport.begin(ref, name, "trunkTargets", importContext());
    }

    CsvImportFlow {
        id: targetImport
        objectName: "targetCsvImport"

        overlayParent: screen
        wanted: function (context) {
            return screen.importWanted(context);
        }
        onFinished: function (result, context) {
            if (!screen.importWanted(context))
                return;
            if (result.ok) {
                if (screen.takePicked("targetsCsvPath", result))
                    screen.selectTargets(result.path);
            } else if (result.error !== "cancelled")
                screen.showImportProblem(Util.importMessage(result, "csv"));
        }
    }

    signal closed
    // Issue #646 D6: a list (or draft) persisted by save() or saveDraft(),
    // said just before closed. A cancel and a removal only close; a failed
    // save says neither.
    signal saved
    property string initialDraft: ""
    function fingerprint() {
        return JSON.stringify({
            draft: draft,
            entries: entries,
            overrides: [gainMode, ppmSet, bandwidthSet, gainText, ppmText, bandwidthText, portText, timingText],
            entryInputText: entryInputText,
            // The add-a-frequency fields hold typing that is not an entry yet.
            unadded: [freqName.text, frequency.text],
            // So do the Airspy fields until they commit (on editingFinished; an
            // emptied gain index never does).
            airspyText: scanAirspy.pendingText()
        });
    }
    // Whether closing now would lose changes (requestClose() asks first then;
    // Main tells the file browser's restart confirmation, issue #830).
    function hasUnsavedDraft() {
        return initialDraft !== fingerprint();
    }
    function requestClose() {
        Navigation.clearInput(screen.Window.window);
        if (hasUnsavedDraft())
            discardDialog.ask(function () {
                screen.closed();
            });
        else
            closed();
    }
    DiscardDialog {
        id: discardDialog
        objectName: "scanListDiscardDialog"
    }
    ClashDialog {
        id: clashDialog
        objectName: "scanListClashDialog"
    }
    // Asks what becomes of the form, when its save was refused for what another program did to the list. @p again is the
    // save that it was.
    function askAboutClash(again) {
        clashDialog.askAbout(scanLists.lastSave(), {
            mine: again,
            theirs: function () {
                discardDialog.askWith(function () {
                    var there = sessionArgs.lookFor("scan", screen.draft.opened);
                    if (there.ok)
                        screen.openFor(scanLists.rowForUid(screen.editUid));
                    else
                        screen.showValidation(there.text);
                }, qsTr("Open what the other program saved? What you changed here is lost."), qsTr("Open theirs"));
            }
        });
    }
    ConfirmDialog {
        id: removeDialog
        objectName: "scanListRemoveDialog"
        // The list that the question is about, as the library had it; undefined on the window's own lists.
        property var openedRecord: undefined
        destructive: true
        confirmText: qsTr("Remove list")
        message: qsTr("This deletes the scan list and its settings. Imported files stay in the library.")
        function ask(record, name) {
            openedRecord = record;
            title = qsTr("Remove %1?").arg(name);
        }
        onConfirmed: {
            if (scanLists.remove(scanLists.rowForUid(screen.editUid), openedRecord)) {
                screen.closed();
                return;
            }
            var said = scanLists.lastSave();
            var list = scanLists.getByUid(screen.editUid);
            if (said.reason === "clash" && list.uid !== undefined) {
                ask(list.opened, list.name);
                askAgain(said.text);
                return;
            }
            screen.showValidation(Util.saveText(said, qsTr("Could not remove the scan list.")));
        }
    }
    // The list's name as it is saved, which a removal asks with: what is typed may never be.
    property string storedName: ""

    function openFor(row) {
        // A pick or copy from the list this editor showed before is not this one's.
        stopImport();
        editRow = row;
        draft = row >= 0 ? scanLists.get(row) : prefillFromAppReceiver(freshDraft());
        editUid = row >= 0 ? draft.uid || "" : "";
        storedName = draft.name || "";
        entries = draft.entries || [];
        clearImportProblem();
        showValidation("");
        advancedOpen = false;
        // Earlier releases persisted numeric fields as TextInput strings.
        var gain = Number(draft.gainDb);
        var bandwidth = Number(draft.bandwidthKhz);
        gainMode = gain > 0 ? 2 : gain === 0 ? 1 : 0;
        ppmSet = draft.ppm !== undefined && String(draft.ppm).length > 0;
        bandwidthSet = bandwidth > 0;
        gainText = gainMode === 2 ? String(gain) : "";
        ppmText = ppmSet ? String(draft.ppm) : "";
        bandwidthText = bandwidthSet ? String(bandwidth) : "";
        bandwidthChoice.reload();
        portText = draft.port === undefined ? "" : String(draft.port);
        timingText = {
            defaultDwellMs: Number(draft.defaultDwellMs) > 0 ? String(Number(draft.defaultDwellMs)) : "",
            defaultHoldMs: Number(draft.defaultHoldMs) > 0 ? String(Number(draft.defaultHoldMs)) : ""
        };
        entryInputText = {};
        freqName.text = "";
        frequency.text = "";
        protocol.currentIndex = 0;
        scroll.contentY = 0;
        targetRows = [];
        pickedFiles = {};
        if (csvMode && draft.targetsCsvPath)
            readTargets();
        scanAirspy.resetText();
        initialDraft = fingerprint();
    }

    // Issue #924: a new list starts out on the app receiver while one is set,
    // so saving it as it opens stores what it runs on today. An edit keeps
    // its own tuner.
    // On a receiver this build opens.
    function freshDraft() {
        var fresh = scanLists.newDraft();
        var kind = Desktop.firstKind(fresh.sourceType);
        if (kind === fresh.sourceType)
            return fresh;
        return Object.assign({}, fresh, {sourceType: kind}, kind === "rtltcp" && !fresh.host ? {host: "192.168.1.10"} : {});
    }

    function prefillFromAppReceiver(fresh) {
        var receiver = prefs.appReceiver || ({});
        if (!ReceiverText.isSet(receiver) || receiver.damaged === true || !Desktop.opens(receiver.kind))
            return fresh;
        var next = Object.assign({}, fresh, {sourceType: receiver.kind});
        if (receiver.kind === "usb")
            next.rtlSerial = receiver.rtlSerial || "";
        else if (receiver.kind === "rtltcp") {
            next.host = receiver.host || "";
            next.port = receiver.port > 0 ? receiver.port : 1234;
        } else if (receiver.kind === "airspy")
            next.airspy = Object.assign({}, receiver.airspy || {});
        return next;
    }

    function setEntry(row, field, value) {
        var updated = Object.assign({}, entries[row]);
        updated[field] = value;
        entries[row] = updated;
        entriesRevision++;
        entryRows.setProperty(row, "entryData", updated);
    }

    // Entry IDs preserve an edit and its error across add/remove/reorder.
    function recordEntryInput(row, fields) {
        var uid = entries[row].uid;
        var copy = Object.assign({}, entryInputText);
        copy[uid] = Object.assign({}, entryInputText[uid] || ({}), fields);
        entryInputText = copy;
    }

    function setEntryInput(row, field, text, value) {
        // Keep rejected text visible while the draft carries a safe sentinel.
        var fields = {};
        fields[field] = text;
        recordEntryInput(row, fields);
        setEntry(row, field, value);
    }

    // The gain choice (0 Inherit, 1 Automatic, 2 Set) and the Set text stay in
    // the entry's draft. The entry stores -1, 0 or a valid 1-49 dB; a refused
    // Set keeps the last valid value and its error holds Save.
    function setEntryGain(row, mode, text) {
        recordEntryInput(row, {
            gainMode: mode,
            gainDb: text
        });
        var typed = parseIntStrict(text, 1, 49);
        if (mode !== 2 || !isNaN(typed))
            setEntry(row, "gainDb", mode === 0 ? -1 : mode === 1 ? 0 : typed);
    }

    function addFrequency(name, protocol, freq) {
        entries = entries.concat([
            {
                "uid": scanLists.newEntryId(),
                "kind": "freq",
                "name": name,
                "protocol": protocol,
                "freqMhz": freq,
                "enabled": true,
                "dwellMs": 0,
                "holdMs": 0,
                "modulation": "",
                "gainDb": -1
            }
        ]);
    }

    function addSystem(uid) {
        entries = entries.concat([
            {
                "uid": scanLists.newEntryId(),
                "kind": "system",
                "systemUid": uid,
                "enabled": true,
                "dwellMs": 0,
                "holdMs": 0,
                "modulation": "",
                "gainDb": -1
            }
        ]);
    }

    function removeEntry(row) {
        var inputCopy = Object.assign({}, entryInputText);
        delete inputCopy[entries[row].uid];
        entryInputText = inputCopy;
        var copy = entries.slice();
        copy.splice(row, 1);
        entries = copy;
    }

    function moveEntry(row, delta) {
        var dest = row + delta;
        if (dest < 0 || dest >= entries.length)
            return;

        var copy = entries.slice();
        var value = copy.splice(row, 1)[0];
        copy.splice(dest, 0, value);
        entries = copy;
    }

    // Keep both modes in the editor. The store receives only the selected mode.
    function selectedDraft() {
        return Object.assign({}, draft, {
            entries: csvMode ? [] : entries,
            targetsCsvPath: csvMode ? draft.targetsCsvPath || "" : "",
            // A USB dongle's serial only, as the wizard saves it.
            rtlSerial: draft.sourceType === "usb" ? draft.rtlSerial || "" : "",
            // An Airspy's settings as its fields would commit them, each gain
            // in the ASCII digits the decoder reads (gate r5t: an untouched
            // stored gain in another locale's digits too).
            airspy: draft.sourceType === "airspy" ? scanAirspy.pendingSettings() : draft.airspy
        });
    }

    // The place in a picker's @p model of the file that the list names, which can be written otherwise than the library
    // has it; -1 for none.
    function pickedIndex(model, path) {
        var row = path ? importedFiles.rowForPath(path) : -1;
        var listed = row >= 0 ? importedFiles.get(row).path : path || "";
        for (var i = 0; i < model.length; ++i) {
            if (model[i].path === listed)
                return i;
        }
        return -1;
    }

    // @p theirs: the record of another program that this is to go over (ClashDialog), if any. @p again: who saves.
    function persist(theirs, again) {
        if (!draft.name || !draft.name.trim().length) {
            showValidation(qsTr("Name this scan list."), nameField);
            return false;
        }
        // "opened" is among what scanLists.get() gave the draft, and "form" among what newDraft() did.
        var value = Object.assign({}, selectedDraft(), {pickedFiles: pickedFiles});
        var row = editUid.length ? scanLists.rowForUid(editUid) : -1;
        // On the library the model knows why it is not there: removed, another library, or not read.
        if (editUid.length && row < 0 && draft.opened === undefined) {
            showValidation(qsTr("This scan list was removed."));
            return false;
        }
        if (theirs)
            value.over = theirs;
        if (editUid.length) {
            if (!scanLists.update(row, value)) {
                showValidation(Util.saveText(scanLists.lastSave(), qsTr("Could not save the scan list.")));
                askAboutClash(again);
                return false;
            }
            row = scanLists.rowForUid(editUid);
        } else {
            if (!scanLists.add(value)) {
                showValidation(Util.saveText(scanLists.lastSave(), qsTr("Could not save the scan list.")));
                return false;
            }
            var uid = scanLists.lastSave().uid;
            row = uid ? scanLists.rowForUid(uid) : scanLists.count - 1;
        }
        editRow = row;
        draft = scanLists.get(row);
        editUid = draft.uid;
        storedName = draft.name;
        entries = draft.entries;
        return true;
    }

    function validateTunerSettings() {
        var field = null;
        if (gainShown && gainMode === 2 && gainEditor.field.error.length)
            field = gainEditor.field;
        else if (draft.sourceType !== "airspy" && ppmSet && ppmField.error.length)
            field = ppmField;
        for (var i = 0; !field && i < timingFields.count; ++i) {
            var timing = timingFields.itemAt(i) as TimingRow;
            if (timing.field.error.length)
                field = timing.field;
        }
        if (field)
            advancedOpen = true;
        else if (draft.sourceType === "rtltcp")
            field = hostField.error.length ? hostField : portField.error.length ? portField : null;
        else if (draft.sourceType === "usb" && rtlSerialField.error.length)
            field = rtlSerialField;
        if (field) {
            showValidation(field.error, field);
            return false;
        }
        // A-B4, A-B6: the Airspy's serial and the gain text its fields show.
        if (draft.sourceType === "airspy" && !scanAirspy.valid) {
            showValidation(scanAirspy.invalidText(), scanAirspy.invalidInput());
            return false;
        }
        return true;
    }

    function validateEntrySettings() {
        if (!csvMode) {
            for (var i = 0; i < entryEditors.count; ++i) {
                if ((entryEditors.itemAt(i) as ScanEntryRow).inputError) {
                    showValidation(qsTr("Check the highlighted entry settings."));
                    return false;
                }
            }
        }
        return true;
    }

    function validate() {
        Navigation.clearInput(screen.Window.window);
        if (!draft.name || !draft.name.trim().length) {
            showValidation(qsTr("Name this scan list."), nameField);
            return false;
        }
        if (!draft.sourceType && !Desktop.hasReceiver) {
            showValidation(Desktop.noReceiverText); // a new list has nothing to scan with here
            return false;
        }
        if (!validateTunerSettings() || !validateEntrySettings())
            return false;
        // Shared files: the check is of the file as it is now, so what is shown has to be that too.
        if (importedFiles.shared && csvMode) {
            readTargets();
            if (!targetsRead)
                return false;
        }
        // Gate r1 F7: Save holds the list to its own tuner, as it is stored; what
        // its next start on the app receiver would say is shown beside it.
        var candidate = Object.assign({}, selectedDraft(), {
            isDraft: false
        });
        var result = scanListStarter.validateSaved(candidate);
        if (!result.ok) {
            showValidation(result.error, null, csvMode);
            return false;
        }
        // Its next start, as it will run: on the app receiver while one is
        // set; without one, the check just made, and (issue #1044) the
        // decoder's own check of its arguments, which Save leaves to the start.
        var next = sessionArgs.appReceiverApplies(candidate) ? scanListStarter.validate(candidate) : result;
        var structure = next.ok ? scanListStarter.startStructureRefusal(candidate) : ({});
        var notes = structure.message ? [structure.shortText || structure.message]
                  : next.ok ? next.warnings : [next.shortText || next.error];
        showValidation(qsTr("%1 targets ready.").arg(result.targetCount) + "\n" + notes.join("\n"), null, csvMode);
        return true;
    }
    function save(theirs) {
        if (!validate() || !pickedStay())
            return;
        draft.isDraft = false;
        if (persist(theirs, save)) {
            saved();
            closed();
        }
    }
    function saveDraft(theirs) {
        Navigation.clearInput(screen.Window.window);
        if (!validateTunerSettings() || !validateEntrySettings() || !pickedStay())
            return;
        draft.isDraft = true;
        if (persist(theirs, saveDraft)) {
            saved();
            closed();
        }
    }

    function entryLabel(entry) {
        if (entry.kind === "freq")
            return (entry.name || protocolLabels[protocolIds.indexOf(entry.protocol)] || entry.protocol) + " · " + entry.freqMhz + " MHz";

        var sys = savedSystems.getByUid(entry.systemUid);
        return sys.name || qsTr("Missing saved system");
    }

    function rebuildEntryRows() {
        entryRows.clear();
        for (var i = 0; i < entries.length; ++i)
            entryRows.append({
                "entryData": entries[i]
            });
    }

    // A stable model updates fields without destroying the focused editor.
    onEntriesChanged: {
        if (entryRows)
            rebuildEntryRows();
    }
    Component.onCompleted: {
        importedFiles.watch(screen, visible);
        rebuildEntryRows();
    }
    color: Theme.bg

    ListModel {
        id: entryRows

        dynamicRoles: true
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
            objectName: "scanListBack"
            icon: "back"
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            onClicked: screen.requestClose()
        }

        ReadableText {
            heading: true
            anchors.left: back.right
            anchors.leftMargin: 14
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            text: screen.editRow >= 0 ? qsTr("Edit scan list") : qsTr("New scan list")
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
        objectName: "scanListScroll"
        anchors.top: header.bottom
        anchors.topMargin: 14
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Math.max(0, screen.height - Theme.keyboardTop(screen))
        onHeightChanged: focusRevealTimer.restart()
        onContentHeightChanged: focusRevealTimer.restart()
        // The user's own scroll ends any reveal still waiting, of either line.
        onMovementStarted: {
            screen.validationRevealPending = false;
            screen.importRevealPending = false;
            importRevealTimer.stop();
        }
        clip: true
        contentHeight: content.implicitHeight + Theme.screenPadding

        Column {
            id: content

            x: (parent.width - width) / 2
            width: Math.min(Theme.formWidth, parent.width - 2 * Theme.screenPadding)
            spacing: Theme.gap
            onPositioningComplete: validationRevealTimer.restart()

            MicroLabel {
                text: qsTr("Name")
            }

            PlexTextField {
                id: nameField
                objectName: "scanListName"
                width: parent.width
                label: qsTr("List name")
                text: screen.draft.name || ""
                error: screen.validationField === nameField ? screen.validationText : ""
                input.onTextEdited: {
                    screen.draft.name = text;
                    if (screen.validationField === nameField)
                        screen.showValidation("");
                }
            }

            MicroLabel {
                text: qsTr("Entries")
            }

            SegmentedControl {
                objectName: "scanTargetMode"
                width: parent.width
                accessibleName: qsTr("Scan targets")
                model: [qsTr("Saved systems & frequencies"), qsTr("Target CSV")]
                currentIndex: screen.csvMode ? 1 : 0
                onSelected: function (index) {
                    screen.targetsGeneration++;
                    var source = index ? "csv" : "entries";
                    if (source === (screen.draft.targetSource || "entries"))
                        return;
                    // What was said about the other source's targets no longer applies.
                    screen.clearImportProblem();
                    screen.showValidation("");
                    screen.setDraft("targetSource", source);
                }
            }

            // Why the last target CSV import was refused. Here, above both
            // sources, it shows whichever the draft is on: a refused Open with
            // leaves a new draft on saved systems & frequencies.
            ReadableText {
                id: targetImportProblemLine
                objectName: "scanTargetImportProblem"
                width: parent.width
                text: screen.targetImportProblem
                textFormat: Text.PlainText
                visible: text.length > 0
                wrapMode: Text.Wrap
                color: Theme.magenta
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
                Accessible.role: Accessible.AlertMessage
                onYChanged: {
                    if (screen.importRevealPending)
                        importRevealTimer.restart();
                }
                onHeightChanged: {
                    if (screen.importRevealPending)
                        importRevealTimer.restart();
                }
            }

            Column {
                visible: !screen.csvMode
                width: parent.width
                spacing: 10

                Repeater {
                    id: entryEditors
                    model: entryRows

                    ScanEntryRow {
                        required property int index
                        required property var entryData

                        overlayParent: screen
                        width: content.width
                        entry: entryData
                        inputText: screen.entryInputText[entryData.uid] || ({})
                        parseInteger: screen.parseIntStrict
                        frequencyValid: screen.frequencyValid
                        label: screen.entryLabel(entryData)
                        canMoveUp: index > 0
                        canMoveDown: index < screen.entries.length - 1
                        gainOffered: screen.gainShown
                        onChanged: function (field, value) {
                            screen.setEntry(index, field, value);
                        }
                        onInputEdited: function (field, text, value) {
                            screen.setEntryInput(index, field, text, value);
                        }
                        onGainEdited: function (mode, text) {
                            screen.setEntryGain(index, mode, text);
                        }
                        onMove: function (delta) {
                            screen.moveEntry(index, delta);
                        }
                        onRemove: screen.removeEntry(index)
                    }
                }

                MicroLabel {
                    text: qsTr("Add a saved system")
                }
                PlexComboBox {
                    id: systemPicker
                    objectName: "scanSystemPicker"
                    width: parent.width
                    accessibleName: qsTr("Saved system to add")
                    model: savedSystems
                    textRole: "name"
                }
                OutlineButton {
                    objectName: "scanAddSystem"
                    width: parent.width
                    text: qsTr("Add saved system")
                    enabled: systemPicker.currentIndex >= 0
                    onClicked: screen.addSystem(savedSystems.get(systemPicker.currentIndex).uid)
                }

                MicroLabel {
                    text: qsTr("Add a frequency")
                }
                PlexTextField {
                    id: freqName
                    objectName: "scanAddFrequencyName"
                    width: parent.width
                    label: qsTr("Frequency name")
                    nextField: frequency
                }
                MicroLabel {
                    text: qsTr("Protocol")
                }
                PlexComboBox {
                    id: protocol
                    objectName: "scanAddProtocol"
                    width: parent.width
                    accessibleName: qsTr("Frequency protocol")
                    model: screen.protocolLabels
                }
                PlexTextField {
                    id: frequency
                    objectName: "scanAddFrequency"
                    width: parent.width
                    label: qsTr("Frequency")
                    unit: qsTr("MHz")
                    mono: true
                    inputMethodHints: Qt.ImhFormattedNumbersOnly
                    input.validator: RegularExpressionValidator {
                        regularExpression: /^[0-9]{1,5}(\.[0-9]{0,6})?$/
                    }
                    error: text.length && !screen.frequencyValid(text) ? qsTr("Enter a valid frequency.") : ""
                }
                OutlineButton {
                    objectName: "scanAddFrequencyButton"
                    width: parent.width
                    text: qsTr("Add frequency")
                    inputValid: screen.frequencyValid(frequency.text)
                    onClicked: {
                        screen.addFrequency(freqName.text, screen.protocolIds[protocol.currentIndex], frequency.text);
                        freqName.text = "";
                        frequency.text = "";
                    }
                }
            }

            Column {
                visible: screen.csvMode
                width: parent.width
                spacing: 10

                UiPanel {
                    width: parent.width
                    visible: (screen.draft.targetsCsvPath || "").length > 0
                    height: csvSummary.implicitHeight + 24

                    Column {
                        id: csvSummary
                        x: 12
                        y: 12
                        width: parent.width - 24
                        spacing: 6

                        ReadableText {
                            width: parent.width
                            text: targetCsvPicker.currentIndex > 0 ? targetCsvPicker.currentText : (screen.draft.targetsCsvPath || "").split("/").pop()
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            color: Theme.textPrimary
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(15)
                            font.weight: Font.DemiBold
                        }
                        Row {
                            width: parent.width
                            spacing: 10
                            ReadableText {
                                objectName: "scanTargetCount"
                                visible: !importedFiles.shared || screen.targetsRead
                                text: qsTr("%1 targets").arg(screen.targetRows.length)
                                color: Theme.textSecondary
                                font.family: Theme.sans
                                font.pixelSize: Theme.fontSize(13)
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            CsvTypeBadge {
                                objectName: "scanTargetCsvBadge"
                                type: "trunkTargets"
                            }
                        }
                    }
                }

                PlexComboBox {
                    id: targetCsvPicker
                    property var files: {
                        void importedFiles.revision;
                        return importedFiles.entriesForType("trunkTargets");
                    }

                    objectName: "scanTargetCsvPicker"
                    width: parent.width
                    accessibleName: qsTr("Target CSV")
                    model: [{"name": qsTr("Select target CSV"), "path": ""}].concat(files)
                    textRole: "name"
                    currentIndex: Math.max(0, screen.pickedIndex(model, screen.draft.targetsCsvPath))
                    onActivated: {
                        var file = model[currentIndex];
                        if (screen.takePicked("targetsCsvPath", file))
                            screen.selectTargets(file.path);
                    }
                }
                ReadableText {
                    objectName: "scanTargetReadError"
                    width: parent.width
                    readonly property bool problem: importedFiles.readError.length > 0
                    text: importedFiles.listNote
                    visible: text.length > 0
                    wrapMode: Text.Wrap
                    color: problem ? Theme.magenta : Theme.textSecondary
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(13)
                    Accessible.role: problem ? Accessible.AlertMessage : Accessible.StaticText
                }
                OutlineButton {
                    objectName: "scanImportTargets"
                    width: parent.width
                    text: qsTr("Import target CSV")
                    onClicked: screen.importTargets()
                }
                ReadableText {
                    width: parent.width
                    wrapMode: Text.Wrap
                    text: qsTr("Saving uses the CSV targets. Target settings override list defaults; blank fields inherit. Replace the imported file to change its targets.")
                    color: Theme.textSecondary
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(13)
                }
                ListView {
                    id: targetPreview
                    Component.onCompleted: Desktop.scrollBar(targetPreview)
                    objectName: "scanTargetPreview"
                    width: parent.width
                    height: Math.min(320, contentHeight)
                    clip: true
                    model: screen.targetRows

                    delegate: ReadableText {
                        required property var modelData
                        // An nfm- or am-conventional target (issue #526) takes no modulation: the parser
                        // refuses one there, and so does one of a class with its own (issue #890: dPMR,
                        // D-STAR, YSF, M17, TETRA DMO). The catalog names the protocol; a type it does not
                        // have is shown as written.
                        readonly property var protocol: scanLists.protocolForType(modelData.type)
                        readonly property bool analog: modelData.type === "nfm-conventional" || modelData.type === "am-conventional"
                        readonly property bool modulationShown: protocol.id === undefined ? !analog : protocol.modulation === true
                        readonly property string typeText: protocol.id === undefined ? String(modelData.type || "")
                            : /-trunk$/.test(modelData.type) ? qsTr("%1 trunked").arg(protocol.label) : protocol.label

                        width: ListView.view.width - Desktop.barRoom
                        padding: 6
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: Theme.textPrimary
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                        text: modelData.id + " · " + typeText + " · " + modelData.frequency + " MHz\n" + Util.fill(qsTr("Dwell: %1 · Hold: %2"), [modelData.dwellMs < 0 ? qsTr("inherit") : modelData.dwellMs + " ms", modelData.holdMs < 0 ? qsTr("inherit") : modelData.holdMs + " ms"]) + (!modulationShown ? "" : " · " + qsTr("Modulation: %1").arg(modelData.modulation || qsTr("inherit"))) + " · " + qsTr("Gain: %1").arg(modelData.gainDb < 0 ? qsTr("inherit") : modelData.gainDb === 0 ? qsTr("auto") : modelData.gainDb + " dB") + " · " + Util.squelchSummary(modelData.squelchDb, modelData.squelchMarginDb, modelData.squelchNoise) + (analog || modelData.bandwidthHz !== undefined ? " · " + Util.analogBandwidthSummary(modelData.type === "am-conventional", modelData.bandwidthHz) : "") + (modelData.type === "nfm-conventional" || modelData.toneFilter !== undefined ? " · " + Util.toneFilterSummary(modelData.toneFilter, modelData.toneList) : "") + (modelData.receiveSummary ? "\n" + modelData.receiveSummary : "")
                    }
                }
            }

            MicroLabel {
                text: qsTr("Tuner")
            }
            ReadableText {
                objectName: "scanNoReceiver"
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
                spacing: 8

                Repeater {
                    model: [
                        {"value": "usb", "label": qsTr("USB dongle")},
                        {"value": "airspy", "label": qsTr("Airspy R2 / Mini")},
                        {"value": "rtltcp", "label": qsTr("RTL-TCP")}
                    ]
                    DecodeChip {
                        required property var modelData
                        objectName: "scanSource_" + modelData.value
                        visible: Desktop.opens(modelData.value) || selected
                        text: modelData.label
                        selected: screen.draft.sourceType === modelData.value
                        onClicked: {
                            if (modelData.value === "rtltcp" && !screen.draft.host)
                                screen.setDraft("host", "192.168.1.10");
                            screen.setDraft("sourceType", modelData.value);
                        }
                    }
                }
            }
            // Issue #924: the list starts on the app receiver while one is set;
            // the tuner fields below are what it runs As saved.
            ReadableText {
                objectName: "scanReceiverNotice"
                width: parent.width
                visible: screen.appReceiverSet
                wrapMode: Text.Wrap
                text: ReceiverText.editorNotice(screen.appReceiver)
                color: Theme.textSecondary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
            }
            Column {
                width: parent.width
                spacing: 6
                visible: screen.draft.sourceType === "rtltcp"
                PlexTextField {
                    id: hostField
                    objectName: "scanHost"
                    width: parent.width
                    label: qsTr("Host")
                    nextField: portField
                    mono: true
                    text: screen.draft.host || ""
                    // The host's half of the endpoint rule (A-B1).
                    error: sessionArgs.endpointError(text, "1")
                    inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoAutoUppercase
                    input.onTextEdited: screen.draft.host = text
                }
            }
            Column {
                width: parent.width
                spacing: 6
                visible: screen.draft.sourceType === "rtltcp"
                PlexTextField {
                    id: portField
                    function parsedValue() {
                        return screen.parseIntStrict(text, 1, 65535);
                    }
                    objectName: "scanPort"
                    width: parent.width
                    label: qsTr("Port")
                    mono: true
                    text: screen.portText
                    error: isNaN(parsedValue()) ? qsTr("Enter a port from 1 to 65535.") : ""
                    inputMethodHints: Qt.ImhDigitsOnly
                    input.validator: RegularExpressionValidator {
                        regularExpression: /^-?[0-9]*$/
                    }
                    input.onTextEdited: {
                        screen.portText = text;
                        screen.draft.port = isNaN(parsedValue()) ? 1234 : parsedValue();
                    }
                }
            }
            Column {
                width: parent.width
                spacing: 6
                visible: screen.draft.sourceType === "usb"
                // The dongle by USB serial, as the system editor's field
                // (Util.rtlSerialValid()): kept exactly, never capitalized.
                PlexTextField {
                    id: rtlSerialField
                    objectName: "scanRtlSerial"
                    width: parent.width
                    label: qsTr("Serial (empty selects any available dongle)")
                    mono: true
                    text: screen.draft.rtlSerial || ""
                    error: Util.rtlSerialError(text)
                    inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText | Qt.ImhPreferLatin
                    input.onTextEdited: screen.draft.rtlSerial = text
                }
            }
            AirspyControls {
                id: scanAirspy
                objectName: "scanAirspyControls"
                width: parent.width
                visible: screen.draft.sourceType === "airspy"
                settings: screen.draft.airspy || ({})
                onEdited: function (key, value) {
                    var settings = Object.assign({}, screen.draft.airspy || ({}));
                    settings[key] = value;
                    screen.setDraft("airspy", settings);
                }
            }
            ReadableText {
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("This list's tuner settings replace each system's own source, serial, host, port, PPM, bandwidth and bias tee.")
                color: Theme.textSecondary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
            }

            UiPanel {
                width: parent.width
                height: advHeader.height + (screen.advancedOpen ? advBody.height + Theme.cardPadding : 0)
                clip: true

                Behavior on height {
                    NumberAnimation {
                        id: advancedAnimation
                        duration: 150
                        easing.type: Easing.OutCubic
                        onRunningChanged: {
                            if (!running)
                                validationRevealTimer.restart();
                        }
                    }
                }

                Item {
                    id: advHeader
                    // Issue #902: its reach for the keyboard (PressGate).
                    readonly property bool inReach: Navigation.allows(advHeader) && advHeader.visible
                    objectName: "scanAdvancedToggle"
                    width: parent.width
                    height: Math.max(66, advHeading.implicitHeight + 24)
                    // Held while it has the focus (see OutlineButton).
                    activeFocusOnTab: (Navigation.allows(advHeader) && visible && enabled) || activeFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: !Navigation.allows(advHeader) || !visible ? "" : qsTr("Advanced")
                    Accessible.focusable: Navigation.allows(advHeader) && visible
                    // What it holds, as its second line says, then its state.
                    Accessible.description: !Navigation.allows(advHeader) || !visible ? "" : advSubtitle.text + ". " + (screen.advancedOpen ? qsTr("Expanded") : qsTr("Collapsed"))
                    Accessible.ignored: !Navigation.allows(advHeader) || !visible
                    Accessible.onPressAction: toggle()
                    Keys.onPressed: function (event) {
                        if (Navigation.activationPress(event, Window.activeFocusItem))
                            toggle();
                    }
                    Keys.onReleased: function (event) {
                        Navigation.activationRelease(event);
                    }
                    function toggle() {
                        if (!enabled || !Navigation.allows(advHeader) || !advHeader.visible)
                            return;
                        // Issue #718: folding hides the field being typed in,
                        // which would drop its composing word; the word is
                        // committed and the edit finished first, as a button does.
                        Navigation.commitComposing(true);
                        screen.advancedOpen = !screen.advancedOpen;
                    }
                    FocusFrame {}

                    Column {
                        id: advHeading
                        anchors.left: parent.left
                        anchors.right: chevron.left
                        anchors.leftMargin: Theme.cardPadding
                        anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 3
                        Text {
                            width: parent.width
                            text: qsTr("Advanced")
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(15)
                            font.weight: Font.DemiBold
                            color: Theme.textSecondary
                        }
                        Text {
                            id: advSubtitle
                            width: parent.width
                            text: qsTr("Tuner overrides, timing and aliases")
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(13)
                            color: Theme.textSubdued
                            wrapMode: Text.Wrap
                        }
                    }
                    Caret {
                        id: chevron
                        anchors.right: parent.right
                        anchors.rightMargin: Theme.cardPadding
                        anchors.verticalCenter: parent.verticalCenter
                        rotation: screen.advancedOpen ? 0 : -90
                        color: Theme.textSubdued
                        Behavior on rotation {
                            NumberAnimation {
                                duration: 150
                            }
                        }
                    }
                    GatedTapHandler {
                        objectName: "scanAdvancedTap"
                        onAllowedTap: advHeader.toggle()
                    }
                }

                Column {
                    id: advBody
                    objectName: "scanAdvancedBody"
                    anchors.top: advHeader.bottom
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: Theme.cardPadding
                    anchors.rightMargin: Theme.cardPadding
                    spacing: 10
                    visible: screen.advancedOpen
                    onPositioningComplete: validationRevealTimer.restart()

                    ReadableText {
                        width: parent.width
                        text: qsTr("System groups and keys stay isolated. Voice hang time uses the app default, including when a system has an override.")
                        color: Theme.textSecondary
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                        wrapMode: Text.Wrap
                    }

                    GainEditor {
                        id: gainEditor
                        width: parent.width
                        visible: screen.gainShown
                        title: qsTr("Gain")
                        inheritable: true
                        inheritNote: Util.gainDefaultNote(prefs.gainDb)
                        mode: screen.gainMode
                        manualText: screen.gainText
                        modeObjectName: "scanGainMode"
                        fieldObjectName: "scanTuner_gainDb"
                        onModeSelected: function (mode) {
                            var typed = gainEditor.parseGain(gainEditor.field.text);
                            screen.gainMode = mode;
                            screen.setDraft("gainDb", mode === 0 ? -1 : mode === 1 ? 0 : isNaN(typed) ? -1 : typed);
                        }
                        onDraftEdited: function (text) {
                            var typed = gainEditor.parseGain(text);
                            screen.gainText = text;
                            screen.draft.gainDb = isNaN(typed) ? -1 : typed;
                        }
                    }

                    Column {
                        width: parent.width
                        spacing: 6
                        visible: screen.draft.sourceType !== "airspy"
                        MicroLabel {
                            text: qsTr("Frequency correction")
                        }
                        SegmentedControl {
                            objectName: "scanPpmMode"
                            accessibleName: qsTr("Frequency correction")
                            width: parent.width
                            model: [qsTr("App default"), qsTr("Set")]
                            currentIndex: screen.ppmSet ? 1 : 0
                            onSelected: function (index) {
                                screen.ppmSet = index === 1;
                                screen.setDraft("ppm", index && !isNaN(ppmField.parsedValue()) ? screen.ppmText : "");
                            }
                        }
                        ReadableText {
                            width: parent.width
                            visible: !screen.ppmSet
                            text: qsTr("App default · %1 ppm").arg(prefs.ppm)
                            wrapMode: Text.Wrap
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(12)
                            color: Theme.textSecondary
                        }
                        PlexTextField {
                            id: ppmField
                            // What the engine runs: it holds the correction to
                            // +-200. A leading plus is the number too (an older
                            // build took one); the text is kept as typed.
                            function parsedValue() {
                                return screen.parseIntStrict(/^\+[0-9]/.test(text) ? text.substring(1) : text, -200, 200);
                            }
                            objectName: "scanTuner_ppm"
                            width: parent.width
                            visible: screen.ppmSet
                            label: qsTr("Frequency correction")
                            unit: qsTr("ppm")
                            mono: true
                            text: screen.ppmText
                            inputMethodHints: Qt.ImhFormattedNumbersOnly
                            input.validator: RegularExpressionValidator {
                                regularExpression: /^[-+]?[0-9]*$/
                            }
                            error: isNaN(parsedValue()) ? qsTr("Enter a correction from -200 to 200 ppm.") : ""
                            input.onTextEdited: {
                                screen.ppmText = text;
                                screen.draft.ppm = isNaN(parsedValue()) ? "" : text;
                            }
                        }
                    }

                    // The widths every radio runs; App default (-1) runs
                    // the app default as this list's radio takes it.
                    BandwidthChoice {
                        id: bandwidthChoice
                        width: parent.width
                        inheritable: true
                        comboObjectName: "scanTuner_bandwidthKhz"
                        noteObjectName: "scanBandwidthNote"
                        value: screen.bandwidthSet ? Number(screen.bandwidthText) : -1
                        // With a TETRA DMO target, App default runs the list at the 72 kHz TETRA decodes at.
                        // On the receiver the list starts on (issue #924).
                        inheritNote: {
                            if (!screen.tetraTargets)
                                return qsTr("App default · %1 kHz").arg(sessionArgs.effectiveBandwidthKhz("", screen.effectiveSourceType, prefs.bandwidthKhz));
                            void screen.appReceiver;
                            return qsTr("App default · %1 kHz, which the TETRA DMO targets need").arg(scanListStarter.bandwidthKhz(Object.assign({}, screen.selectedDraft(), {bandwidthKhz: -1})));
                        }
                        onChosen: function (khz) {
                            screen.bandwidthSet = khz > 0;
                            screen.bandwidthText = khz > 0 ? String(khz) : "";
                            screen.setDraft("bandwidthKhz", khz > 0 ? khz : -1);
                        }
                    }
                    // Issue #890 (D3): a bandwidth TETRA cannot decode at, with a TETRA DMO target in
                    // the list. The start refuses it, so the editor says so beside the choice, in the
                    // start's own words, as the wizard does for a TETRA system.
                    ReadableText {
                        objectName: "scanTetraRateNote"
                        width: parent.width
                        visible: text.length > 0
                        text: {
                            if (!screen.tetraTargets)
                                return "";
                            void screen.appReceiver;
                            return scanListStarter.rateError(screen.selectedDraft());
                        }
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                        color: Theme.magenta
                    }

                    MicroLabel {
                        visible: screen.draft.sourceType !== "airspy"
                        text: qsTr("Bias tee")
                    }
                    SegmentedControl {
                        objectName: "scanBiasTee"
                        accessibleName: qsTr("Bias tee")
                        width: parent.width
                        visible: screen.draft.sourceType !== "airspy"
                        model: [qsTr("App default"), qsTr("On"), qsTr("Off")]
                        currentIndex: Number(screen.draft.biasTee) === 1 ? 1 : Number(screen.draft.biasTee) === 0 ? 2 : 0
                        onSelected: function (index) {
                            screen.setDraft("biasTee", index === 1 ? 1 : index === 2 ? 0 : -1);
                        }
                    }
                    ReadableText {
                        width: parent.width
                        visible: screen.draft.sourceType !== "airspy" && Number(screen.draft.biasTee) === -1
                        text: qsTr("App default · %1").arg(prefs.biasTee ? qsTr("On") : qsTr("Off"))
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSecondary
                    }
                    PlexCheckBox {
                        objectName: "scanVoiceOnly"
                        width: parent.width
                        text: qsTr("Voice only")
                        checked: screen.draft.voiceOnly || false
                        onToggled: screen.draft.voiceOnly = checked
                    }
                    // The switch and its help as one group: the help hangs under the label, closer to it than to the
                    // next field.
                    Column {
                        width: parent.width
                        PlexCheckBox {
                            id: skipSilentBox
                            objectName: "scanSkipSilent"
                            width: parent.width
                            text: qsTr("Skip silent channels")
                            checked: screen.draft.skipSilent || false
                            onToggled: screen.draft.skipSilent = checked
                            Accessible.description: !navigationAllowed || !visible ? "" : skipSilentHelp.text
                        }
                        // Read through the checkbox's Accessible.description, so the help is not a second stop for a
                        // screen reader.
                        Text {
                            id: skipSilentHelp
                            width: parent.width
                            leftPadding: skipSilentBox.leftPadding + skipSilentBox.indicator.width + skipSilentBox.spacing
                            bottomPadding: 6
                            Accessible.ignored: true
                            text: qsTr("Moves on early when a quick signal check finds a conventional channel quiet. Weak or very short transmissions can be missed. Trunked systems, open squelch and holds keep normal timing, and so do receivers that can't measure the channel.")
                            wrapMode: Text.Wrap
                            textFormat: Text.PlainText
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(12)
                            color: Theme.textSecondary
                        }
                    }
                    Repeater {
                        id: timingFields
                        model: [
                            {"key": "defaultDwellMs", "label": qsTr("Default dwell")},
                            {"key": "defaultHoldMs", "label": qsTr("Default hold")}
                        ]
                        component TimingRow: Column {
                            required property var modelData
                            property alias field: timingField
                            width: advBody.width
                            spacing: 6
                            PlexTextField {
                                id: timingField
                                function parsedValue() {
                                    return screen.parseIntStrict(text, 0, 600000);
                                }
                                objectName: "scanTuner_" + modelData.key
                                width: parent.width
                                label: modelData.label
                                unit: qsTr("ms")
                                hint: qsTr("Scan default when empty")
                                mono: true
                                text: screen.timingText[modelData.key] || ""
                                error: text.length && isNaN(parsedValue()) ? qsTr("Enter a time from 0 to 600000 ms.") : ""
                                inputMethodHints: Qt.ImhDigitsOnly
                                input.validator: RegularExpressionValidator {
                                    regularExpression: /^-?[0-9]*$/
                                }
                                input.onTextEdited: {
                                    var copy = Object.assign({}, screen.timingText);
                                    copy[modelData.key] = text;
                                    screen.timingText = copy;
                                    screen.draft[modelData.key] = isNaN(parsedValue()) ? 0 : parsedValue();
                                }
                            }
                        }
                        TimingRow {}
                    }
                    Repeater {
                        model: [
                            {"key": "groupCsvPath", "type": "group", "label": qsTr("Fallback talkgroups")},
                            {"key": "srcCsvPath", "type": "src", "label": qsTr("Radio IDs / source aliases")}
                        ]
                        Column {
                            required property var modelData
                            width: advBody.width
                            spacing: 6
                            MicroLabel {
                                width: parent.width
                                text: modelData.label
                                wrapMode: Text.Wrap
                            }
                            PlexComboBox {
                                property var files: {
                                    void importedFiles.revision;
                                    return importedFiles.entriesForType(modelData.type);
                                }
                                objectName: "scanFile_" + modelData.key
                                width: parent.width
                                accessibleName: modelData.label
                                model: [{"name": qsTr("None"), "path": ""}].concat(files)
                                textRole: "name"
                                currentIndex: screen.pickedIndex(model, screen.draft[modelData.key])
                                onActivated: {
                                    var file = model[currentIndex];
                                    if (screen.takePicked(modelData.key, file))
                                        screen.draft[modelData.key] = file.path;
                                }
                            }
                            ReadableText {
                                width: parent.width
                                readonly property bool problem: importedFiles.readError.length > 0
                                text: importedFiles.listNote
                                visible: text.length > 0
                                wrapMode: Text.Wrap
                                color: problem ? Theme.magenta : Theme.textSecondary
                                font.family: Theme.sans
                                font.pixelSize: Theme.fontSize(13)
                                Accessible.role: problem ? Accessible.AlertMessage : Accessible.StaticText
                            }
                        }
                    }
                }
            }

            ReadableText {
                id: validationMessage
                objectName: "scanValidation"
                width: parent.width
                text: screen.validationText
                textFormat: Text.PlainText
                visible: !screen.validationField && text.length > 0
                wrapMode: Text.Wrap
                color: Theme.textPrimary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
                onYChanged: validationRevealTimer.restart()
                onHeightChanged: validationRevealTimer.restart()
            }
            Row {
                width: parent.width
                spacing: 10
                OutlineButton {
                    objectName: "scanSaveDraft"
                    width: (parent.width - parent.spacing) / 2
                    text: qsTr("Save draft")
                    onClicked: screen.saveDraft()
                }
                OutlineButton {
                    objectName: "validateScanDraft"
                    width: (parent.width - parent.spacing) / 2
                    text: qsTr("Validate")
                    onClicked: screen.validate()
                }
            }
            GradientButton {
                objectName: "scanSave"
                width: parent.width
                text: qsTr("Save")
                onClicked: screen.save()
            }
            OutlineButton {
                objectName: "scanRemoveList"
                width: parent.width
                text: qsTr("Remove list")
                textColor: Theme.magenta
                border.color: Theme.magenta
                visible: screen.editUid.length > 0
                onClicked: {
                    removeDialog.ask(screen.draft.opened, screen.storedName);
                    removeDialog.open();
                }
            }
        }
    }
}
