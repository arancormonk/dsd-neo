// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #782: every word a screen shows reaches a screen reader.
//
// A plain Text has no accessible interface, so Qt's Android bridge makes no node for it and TalkBack never reads it.
// Its words reach TalkBack only through an accessible node on its own ancestor chain: itself named (ReadableText), or
// a button, row or group whose name, description or value carries them. testContext.unreachedTexts() walks the visible
// items and reports each Text whose words no such node carries; this file fails on any it reports that the allowlist
// below does not explain.
//
// Each screen and sheet is checked twice: as it opens, and with every branch shown at once (every item's `visible`
// forced on), so a line that only some state shows is checked too. With every branch shown, each sheet nested inside
// is checked on its own as the top layer, the way a user reaches it.
Item {
    id: root
    width: 420
    height: 900

    Item {
        id: host
        anchors.fill: parent
    }

    // The receive policy sheet's decoder side, as tst_receive_policy_sheet.qml fakes it.
    QtObject {
        id: receiveBridge
        property int scanRowEditSet: 1
        property int scanRowEditInherit: 2
        property int scanRowEditReset: 3
        function receiveContext() {
            return {filters: [{enabled: true, allow: "1", block: "2"}], names: [{name: "Dispatch", value: "1"}]};
        }
        function scanRowContext() {
            return {active: true, editable: 0x130, label: "Hospital", row: 4, session: 7,
                receive: {filters: [{enabled: false, allow: "", block: ""}], names: []}};
        }
        function receiveError(kind, enabled, allow, block, names) {
            return "";
        }
        function setReceive(kind, enabled, allow, block, names, destination, action) {
            return true;
        }
    }

    // Issue #828: the search model a running Signal search reads, as tst_a11y_paced_names.qml fakes it.
    QtObject {
        id: searchFake
        property var ranges: [{name: "Local UHF", startMHz: "450.000000", endMHz: "460.000000", enabled: true,
            stepNum: 12500, stepDen: 1, bandwidth: 16000, am: false, digital: 1, gainSet: false, gainAuto: true,
            gain: 0, sensitivity: 15, minimumSet: false, minimum: -60, squelchMode: 2, squelchMargin: 10,
            squelchLevel: -60, probe: 3, visit: 30}]
        property var history: []
        property int historyWindow: 0
        readonly property int historyWindowMax: 1000
        property bool historyLoading: false
        readonly property int historyCount: history.length
        property var avoids: []
        property var sessionAvoids: []
        property var status: ({phase: 0})
        property string error: ""
        property string storeMessage: ""
        function control(action, session, hit) { return true; }
        function avoidFrequency(session, frequency) { return true; }
        function avoidPermanently(frequency) { return true; }
        function removeSessionAvoid(frequency) { return true; }
        function removeAvoid(frequency) {}
        function arm() { return ""; }
        function saveRange(row, range) { return ""; }
        function defaultRange() { return Object.assign({}, ranges[0]); }
    }

    // The positive controls' fixture: each way a text is or is not reached.
    Item {
        id: controls
        visible: false
        anchors.fill: parent
        Column {
            Text {
                objectName: "plainText"
                text: "Plain words nobody reads"
            }
            Text {
                objectName: "namedText"
                text: "Words read as static text"
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }
            Text {
                objectName: "ignoredText"
                text: "Words a screen reader skips"
                Accessible.ignored: true
            }
            Text {
                objectName: "glyphText"
                text: "›  ·  —"
            }
            Text {
                objectName: "hiddenText"
                visible: false
                text: "Words never on screen"
            }
            Rectangle {
                width: 100
                height: 40
                Accessible.role: Accessible.Button
                Accessible.name: "Apply the change"
                Text {
                    objectName: "buttonLabel"
                    text: "Apply"
                }
            }
            Rectangle {
                width: 100
                height: 40
                Accessible.role: Accessible.Button
                Accessible.name: "Close"
                Text {
                    objectName: "mislabelled"
                    text: "Apply"
                }
            }
        }
    }

    TestCase {
        name: "A11yTextReach"
        when: windowShown

        // Every screen and sheet this harness can build on its own, with how it opens. The pieces they are built from
        // (buttons, tags, rows) are checked inside them, where the node that reads them is.
        readonly property var components: [
            // The session's unit activity: empty, so the empty state's lines are walked.
            {file: "ActivityScreen"},
            {file: "ActionMenu", open: function (menu) {
                menu.title = "Talkgroup 100";
                menu.actions = [{text: "Hold", description: "Only this talkgroup is heard"}, {text: "Avoid"}];
                menu.visible = true;
            }},
            {file: "AirspyControls"},
            {file: "BackupFlow"},
            // A stored width no radio runs, with its note of what it runs at, and the line saying what the bandwidth is.
            {file: "BandwidthChoice", properties: {inheritable: true, inheritNote: "App default · 48 kHz", value: 25, meaningShown: true}},
            {file: "BackupResultCard", open: function (card) {
                card.outcome = {kind: "restored", detail: "Settings and saved systems were restored."};
                card.actionError = "The backup file couldn't be removed.";
            }},
            {file: "BandRail"},
            {file: "BottomNav"},
            // Each line that reports a problem shown as one (an alert), so the walk asks whether a swipe reaches it.
            {file: "CallRecordingPlayer", open: function (player) {
                player.notice = "The recording couldn't be saved.";
                player.noticeProblem = true;
            }},
            {file: "CallRecordingsScreen", open: function (screen) {
                screen.notice = "The export couldn't be written.";
                screen.noticeProblem = true;
            }},
            {file: "ChoiceSheet", open: function (sheet) {
                sheet.open("Pick one", ["First", "Second"], function () {});
            }},
            {file: "ConfirmDialog", open: function (sheet) {
                sheet.title = "Remove the list?";
                sheet.message = "This deletes the list and its settings.";
                sheet.visible = true;
            }},
            {file: "CsvImportFlow"},
            {file: "DecryptionApplyFlow"},
            {file: "DecryptionProfileEditor", open: function (sheet) {
                sheet.open("", "dmr");
            }},
            {file: "DecryptionProfileSelector"},
            // Issue #809: a detection's recordings, one rowless and one on storage that went away.
            {file: "DetectionRecordingsSheet", open: function (sheet) {
                recordings.setDetectionRecordings("17:40", [{id: "b", path: "/rec/Explore/b.wav", start: 1767225600, durationMs: 4000,
                    target: "Fire Dispatch", source: "2001", system: "NFM"}, {id: "a", path: "/rec/Explore/a.wav", start: 1767225500,
                    durationMs: 2000, available: false}]);
                sheet.openFor({recordingKey: "17:40"}, "462.5750");
            }},
            {file: "DiagnosticsScreen"},
            {file: "DiscardDialog"},
            {file: "EncryptionEditor"},
            {file: "ExploreSetupScreen"},
            {file: "FailureCard", open: function (card) {
                card.message = "The dongle stopped sending samples.";
                card.source = "RTL-SDR";
            }},
            {file: "FrequencyField"},
            // Its hint, its App default note and the field's error under Set, all shown in the every-branch pass.
            {file: "GainEditor", properties: {title: "Gain", inheritable: true, inheritNote: "App default · Automatic",
                hint: "Automatic adjusts the receiver gain for you.", mode: 2, manualText: "50"}},
            {file: "HistoryDetailSheet", open: function (sheet) {
                sheet.open({uid: "call-1", name: "Fire dispatch", when: 1767225600, systemName: "County P25", systemUid: "",
                    channel: "", tg: "100", src: "2001", sourceName: "", enc: false, emergency: false, detail: "",
                    durationSecs: 12, freqHz: 851012500, accessCode: -1, accessCodeText: ""});
            }},
            // History's warning that its saves are failing, and an export's result line (ExportMessage).
            {file: "HistoryScreen", open: function (screen) {
                callHistory.setSaveFailing(true);
                screen.exportMessage = {text: "Exported 2 entries.", error: false, heard: false};
            }},
            {file: "HomeScreen"},
            {file: "ImportsScreen", open: function (screen) {
                screen.notice = "The file couldn't be imported.";
                screen.noticeIsProblem = true;
            }},
            {file: "KeySheet"},
            // Open on a file, so its text is checked; every branch shown adds the list.
            {file: "LicensesScreen", open: function (screen) {
                screen.openNotice("LICENSE", null);
            }},
            // Issue #646: the Listen tabs as Listen fills them.
            {file: "ListenTabs", properties: {model: [{id: "systems", label: "Systems"}, {id: "scanLists", label: "Scan lists"},
                {id: "explore", label: "Explore"}], currentId: "systems"}},
            {file: "MonitorScreen"},
            {file: "NetworkSheet"},
            {file: "OnboardingScreen"},
            {file: "PassbandSheet"},
            // Issue #801: a pin, and the sheet with a row (Signal search is always found).
            {file: "PinButton", properties: {text: "Fire dispatch", accessibleName: "Start Fire dispatch"}},
            {file: "PinnedSheet", open: function (sheet) {
                listenPins.pin("search", "");
                sheet.open();
            }},
            {file: "RadioReferenceAccountEditor"},
            {file: "RadioReferenceAccountScreen"},
            {file: "RadioReferenceScreen"},
            {file: "RadioSheet"},
            {file: "ReceivePolicySheet", properties: {bridge: receiveBridge}},
            // Issue #672: open on one avoided channel, so a row is made.
            {file: "ScanAvoidSheet", open: function (sheet) {
                testContext.setScanAvoids([{key: "k0", label: "Row 1  851.012500 MHz  Fire Dispatch"}]);
                testContext.setMetric("scanAvoidCount", 1);
                sheet.open();
            }},
            {file: "ScanEntryRow", properties: {parseInteger: function (text) { return parseInt(text, 10); },
                frequencyValid: function () { return true; }}},
            {file: "ScanListCard", properties: {listName: "County scan", entryCount: 3}},
            {file: "ScanListScreen", open: function (screen) {
                // The import problem through the real path: Navigation.announce speaks through the problem line.
                screen.showImportProblem("The target CSV couldn't be read.");
            }},
            // Settings' notices as problems, and a restore waiting for the next start.
            {file: "SettingsScreen", open: function (screen) {
                screen.backupNotice = "The backup couldn't be written.";
                screen.backupNoticeProblem = true;
                findChild(screen, "recordingStoreNotices").notices = [{text: "The recordings list couldn't be read.", problem: true}];
                testContext.setBackup("restorePending", true);
            }},
            {file: "SignalSearchRangeEditor", open: function (sheet) {
                sheet.visible = true;
                sheet.errorText = "Start must be below end.";
            }},
            // With both export result lines under their buttons (ExportMessage).
            {file: "SignalSearchScreen", open: function (screen) {
                screen.localFailure = "The radio is in use by a session.";
                screen.avoidsExportMessage = {text: "Exported 2 avoids.", error: true, heard: false};
                screen.detectionsExportMessage = {text: "Exported 3 detections.", error: false, heard: false};
            }},
            {file: "SiteChooserSheet"},
            {file: "SiteSheet"},
            // As opened it still waits for its first frame; with every branch shown it has one, or the scale has no labels.
            {file: "SpectrumScreen", ready: function () { return spectrum.hasData; }},
            {file: "SquelchSheet"},
            // Issue #828: one notice of each kind, through the production list.
            {file: "StoreNoticeCard", open: function (card) {
                testContext.setSignalSearchStoreFiles([
                    {file: "signal-search-history.v2", state: "kept", kept: "signal-search-history.v2.unreadable-1"},
                    {file: "signal-search-history.v1.avoids.json", state: "unreadable", kept: ""},
                    {file: "signal-search-history.v1", state: "leftInPlace", kept: ""}]);
            }},
            {file: "TalkgroupCard", properties: {idText: "100", name: "Fire dispatch", tags: "Fire", listening: true,
                listed: true, priority: 2, preempt: true, temporaryAvoidCount: 1, lastHeard: 0, remembered: false}},
            {file: "TalkgroupEditSheet"},
            {file: "TalkgroupSaveFlow"},
            {file: "TalkgroupsScreen"},
            {file: "ToneFilterSheet"},
            {file: "WizardScreen", open: function (wizard) {
                wizard.csvNotice = "The CSV couldn't be copied.";
                wizard.csvNoticeIsProblem = true;
            }}
        ]

        // Visible text that no node on its own chain reads, each with why. An entry with readBy names the item that
        // reads its words instead (a field reads its label as its name), and the walk checks that that item really
        // does; an entry without one is text with nothing to read. Keyed by the declaring file and the item's id or
        // objectName, and, where only some of an item's texts are meant, by those texts.
        readonly property var allowlist: [
            {file: "PlexTextField.qml", name: "placeholder", textPattern: /^\s*[-+]?[0-9]+([.,][0-9]+)?\s*$/,
                reason: "A bare number as a placeholder is the default the field falls back to; read with the field it would sound like the value typed in, so the field leaves it out."},
            {file: "PlexTextField.qml", name: /^(fieldLabel|helper|placeholder)$/,
                readBy: function (text) { return text.parent.input; },
                reason: "The field reads its label as its name and its unit, example and helper line as its description; on its own each would read twice."},
            {file: "AirspyControls.qml", name: /^(textLabel|gainLabel)$/, readBy: function (text) { return text.parent.input; },
                reason: "The field below reads its label as its name."},
            {file: "FrequencyField.qml", name: "frequencyUnit", readBy: function (text) { return text.parent.children[0]; },
                reason: "The field's name, \"Frequency in MHz\", reads the unit."},
            {file: "ActionMenu.qml", name: /^actionMenuDescription\d+$/, readBy: function (text) { return text.parent.children[0]; },
                reason: "The action above it reads its description in its own name."},
            {file: "HomeScreen.qml", name: "dongleStatusText", readBy: function (text) { return findNear(text, "dongleStatusPill"); },
                reason: "The receiver status pill reads the same detail as its description."},
            {file: "WizardScreen.qml", name: /^(trunkTitle|trunkRule)$/, readBy: function (text) { return findNear(text, "wizardTrunkSwitch"); },
                reason: "The trunking switch reads its title as its name and the rule under it as its description."},
            {file: "ScanListScreen.qml", name: "skipSilentHelp", readBy: function (text) { return findNear(text, "scanSkipSilent"); },
                reason: "The Skip silent channels checkbox reads the help under it as its description."},
            {file: "EncTag.qml", name: "tag", when: idleStripTag,
                reason: "A tag on the idle second-slot strip, shown only by the every-branch pass: the strip draws its tags only with a call, when its node names each flag the call has from the call's state (issue #901 r5 H1, r6 J3)."},
            {file: "EmergencyTag.qml", name: "tag", when: idleStripTag,
                reason: "A tag on the idle second-slot strip, shown only by the every-branch pass: the strip draws its tags only with a call, when its node names each flag the call has from the call's state (issue #901 r5 H1, r6 J3)."},
            {file: "PrivateTag.qml", name: "tag", when: idleStripTag,
                reason: "A tag on the idle second-slot strip, shown only by the every-branch pass: the strip draws its tags only with a call, when its node names each flag the call has from the call's state (issue #901 r5 H1, r6 J3)."},
            {file: "OutlineButton.qml", name: "label", texts: ["Skip"], when: idleStripSkip,
                reason: "The idle second-slot strip's Skip, shown only by the every-branch pass: the strip offers Skip only with an active call, and names it from that call's own state, so a strip going away names no refusal for a slot it no longer shows (issue #1036)."},
            {file: "EncTag.qml", name: "tag", when: function (text) {
                    // The call row the tag is in, however deep (its text sits inside the row's node).
                    var row = text.parent;
                    while (row && row.metaText === undefined)
                        row = row.parent;
                    return !!row && /\bencrypted\b/.test(row.metaText);
                },
                reason: "In a call row whose meta line already says \"encrypted\", which the row's description reads; reading ENC as well would say it twice."},
            {file: "TalkgroupCard.qml", name: /^(talkgroupBadge|talkgroupCardName|talkgroupCardTags|temporaryTgAvoidBadge)$/,
                readBy: function (text) { return findNear(text, "talkgroupListeningSwitch"); },
                reason: "The card's listening switch reads the talkgroup in its name and the rest of the card as its description; a card is rebuilt with its table, so it adds no node of its own."},
            {file: "TalkgroupCard.qml", name: "talkgroupCardListening", when: function (text) {
                    var listen = findNear(text, "talkgroupListeningSwitch");
                    return listen !== null && testContext.accessibleNode(listen).inTree
                        && listen.checked === (text.text === "Listening");
                },
                reason: "\"Listening\" or \"Not tuned\" beside the listening switch, whose on or off state says it; reading the words as well would say it twice."},
            {file: "WizardScreen.qml", name: "wizardFrequencyCaption", readBy: fieldBelow,
                reason: "The field below carries the same words in its name (\"Frequency in MHz\")."},
            {file: "ChannelEditSheet.qml", name: "channelEditFrequencyCaption",
                readBy: function (text) { return findNear(text, "channelEditFrequency"); },
                reason: "The frequency field below it carries the same words in its name (\"Frequency in MHz\")."},
            {file: "MonitorScreen.qml", name: "noFreqLabel", texts: ["NO FREQ"],
                reason: "The NO FREQ reading's short label: the row's name spells it out with the count (\"3 channels without a frequency\")."},
            {file: "OutlineButton.qml", name: "label", texts: ["Hold TG", "Prev", "Use default", "List value", "Use the default width"],
                reason: "A short label for a button whose name spells the action out (\"Hold this talkgroup\", \"Previous scan channel\", \"This Channel Uses the Default Squelch\")."},
            {file: "SpectrumScreen.qml", name: "spectrumScaleLabel",
                reason: "The Spectrum's scale ticks: they move and rename with every retune, and the readout says where the receiver is."},
            {file: "SpectrumScreen.qml", name: "spectrumGoToCaption", readBy: function (text) { return findNear(text, "spectrumGoToField"); },
                reason: "The Go to field's name, \"Go to frequency in MHz\", reads its caption."},
            {file: "BandRail.qml", name: /^rail(Low|High)$/,
                reason: "The band's ends drawn under the coarse tuning rail, a scale; the rail reads its own frequency and steps by its actions."},
            {file: "SignalSearchScreen.qml", name: "savedMore",
                reason: "\"+N\", how many saved names the line leaves out; the saved line's name reads every one of them."},
            {file: "ScanAvoidSheet.qml", name: "entryLabel", readBy: function (text) { return findNear(text, "scanAvoidPutBack"); },
                reason: "Its Put back reads the entry in its name (\"Put back Row 1  851.012500 MHz  Fire Dispatch\"), the row's one node."},
            {file: "MonitorScreen.qml", name: /^(liveLabelProbe|titleLineProbe|titleLatinProbe)$/,
                reason: "Sizing probes, never shown (visible: false); only the every-branch pass shows them."},
            {file: "SignalSearchScreen.qml", name: "lineMeasure",
                reason: "wrappedLines()'s layout, never shown (visible: false); only the every-branch pass shows it."}
        ]
        property var used: ({})
        // Set while test_3_every_branch_shown walks what reveal() forced visible (r7 K5).
        property bool everyBranchShown: false

        function isSheet(item) {
            return item !== null && item.closesOnOutsideTap !== undefined && typeof item.requestDismiss === "function";
        }
        function sheetsWithin(item, out) {
            var kids = item.children || [];
            for (var i = 0; i < kids.length; ++i) {
                if (isSheet(kids[i]))
                    out.push(kids[i]);
                sheetsWithin(kids[i], out);
            }
            return out;
        }
        // The item named @p name nearest to @p item: in its parent, else its parent's parent, and so on up.
        function findNear(item, name) {
            for (var at = item.parent; at; at = at.parent) {
                var found = findChild(at, name);
                if (found !== null)
                    return found;
            }
            return null;
        }
        // Whether @p text is a tag's word on the second-slot strip while the strip is idle (MonitorScreen's
        // stripIdle), in the every-branch pass, the only walk that shows a tag there (r7 K5: any other walk that
        // finds one has found a tag the idle strip left on screen).
        function idleStripTag(text) {
            if (!everyBranchShown)
                return false;
            var node = text.parent ? text.parent.parent : null;
            if (node === null || node.objectName !== "otherSlotNode")
                return false;
            for (var at = node; at; at = at.parent) {
                if (at.stripIdle !== undefined)
                    return at.stripIdle === true;
            }
            return false;
        }
        // Whether @p text is the label of the second-slot strip's Skip while the strip is idle, in the every-branch pass,
        // the only walk that shows that Skip with no call on the strip.
        function idleStripSkip(text) {
            if (!everyBranchShown)
                return false;
            var button = text.parent;
            if (button === null || button.objectName !== "otherSlotSkip")
                return false;
            for (var at = button; at; at = at.parent) {
                if (at.stripIdle !== undefined)
                    return at.stripIdle === true;
            }
            return false;
        }
        // The field after a caption in its column: a PlexTextField's input or a FrequencyField's.
        function fieldBelow(text) {
            var kids = text.parent.children;
            for (var k = 0; k < kids.length; ++k) {
                if (kids[k] === text)
                    continue;
                if (kids[k].input !== undefined)
                    return kids[k].input;
                if (kids[k].acceptableInput !== undefined)
                    return kids[k].children[0].children[0];
            }
            return null;
        }
        function matches(pattern, value) {
            return pattern instanceof RegExp ? pattern.test(value) : pattern === value;
        }
        function describe(entry) {
            return entry.file + "#" + (entry.id || entry.objectName || "?") + " " + JSON.stringify(entry.text);
        }
        // Whether the allowlist explains @p entry. An entry whose reader does not read it is explained as a problem.
        function explained(entry, problems) {
            for (var i = 0; i < allowlist.length; ++i) {
                var allowed = allowlist[i];
                if (allowed.file !== entry.file || !(matches(allowed.name, entry.id) || matches(allowed.name, entry.objectName)))
                    continue;
                if (allowed.texts !== undefined && allowed.texts.indexOf(entry.text) < 0)
                    continue;
                if (allowed.textPattern !== undefined && !allowed.textPattern.test(entry.text))
                    continue;
                if (allowed.when !== undefined && !allowed.when(entry.item))
                    continue;
                if (allowed.readBy !== undefined) {
                    var reader = allowed.readBy(entry.item);
                    // An entry whose reader is not there (a tag outside the panel it names) does not apply.
                    if (reader === null || reader === undefined)
                        continue;
                    if (!testContext.nodeCarries(reader, entry.text)) {
                        problems.push(describe(entry) + " is allowlisted as read by another item, which does not read it");
                        return true;
                    }
                }
                used[i] = true;
                return true;
            }
            return false;
        }
        // The unexplained unreached texts under @p scope, the subtrees of @p skipped left out, as failure lines.
        // A heading or an alert line TalkBack's swipes skip (not focusable) is unreached too: a heading's section
        // would be heard without it, the "(none announced)" lines of the Network sheet among them, and an alert
        // (History's save warning, a failed export) not at all.
        function unexplained(scope, skipped, where) {
            var problems = [];
            var found = testContext.unreachedTexts(scope, skipped);
            for (var i = 0; i < found.length; ++i) {
                if (!explained(found[i], problems))
                    problems.push(where + ": " + describe(found[i]));
            }
            var stops = testContext.unfocusableTextNodes(scope);
            for (var h = 0; h < stops.length; ++h) {
                if (!within(stops[h].item, skipped))
                    problems.push(where + ": " + (stops[h].role === Accessible.Heading ? "heading" : "text node (role "
                                  + stops[h].role + ")") + " a swipe cannot reach: " + stops[h].file + "#"
                                  + stops[h].objectName + " " + JSON.stringify(stops[h].name));
            }
            return problems;
        }
        function within(item, scopes) {
            for (var at = item; at; at = at.parent) {
                if (scopes.indexOf(at) >= 0)
                    return true;
            }
            return false;
        }
        function build(spec) {
            var component = Qt.createComponent(uiDir + "/" + spec.file + ".qml");
            compare(component.status, Component.Ready, spec.file + ": " + component.errorString());
            var properties = Object.assign({width: root.width, height: root.height}, spec.properties || {});
            var item = component.createObject(host, properties);
            verify(item !== null, spec.file + " must build");
            return item;
        }
        function open(item, spec) {
            if (spec.open !== undefined)
                spec.open(item);
            else if (typeof item.openEditor === "function")
                item.openEditor();
            else if (typeof item.open === "function")
                item.open();
            item.visible = true;
        }
        // Until no name has changed for ten ticks of the clock the names follow: SpeechPacer needs a few of its timers'
        // ticks, one after the other, and a stalled machine lets 100 ms pass without them. One look follows: what is
        // unread then is reported, not tried again.
        Timer {
            id: quietTicks
            property int left: 0
            interval: 10
            repeat: true
            onTriggered: --left
        }
        function waitForQuietNames() {
            for (var i = 0; i < 50; ++i) {
                testContext.startAccessibilityCount();
                quietTicks.left = 10;
                quietTicks.restart();
                tryVerify(function () { return quietTicks.left <= 0; }, 20000, "the timers run");
                quietTicks.stop();
                var said = testContext.accessibilityCount().types["NameChanged"] || 0;
                testContext.stopAccessibilityCount();
                if (!said)
                    return;
            }
            fail("the names never come to rest");
        }
        function reveal(item) {
            var kids = item.children || [];
            for (var i = 0; i < kids.length; ++i) {
                kids[i].visible = true;
                reveal(kids[i]);
            }
        }
        function dispose(item) {
            item.visible = false;
            Ui.Navigation.modals = [];
            Ui.Navigation.layers = [];
            item.destroy();
            wait(0);
        }
        // A failure message that lists the first problems and counts the rest.
        function report(problems) {
            var shown = problems.slice(0, 25);
            if (problems.length > shown.length)
                shown.push("... and " + (problems.length - shown.length) + " more");
            return "text no screen reader reaches:\n" + shown.join("\n");
        }
        function components_data() {
            return components.map(function (spec) {
                return {tag: spec.file, spec: spec};
            });
        }

        function initTestCase() {
            verify(testContext.accessibilityActive(), "run with DSD_QML_TEST_ACCESSIBILITY=1, or there is no tree");
        }
        // A screen built here that calls what the fixture lacks would only warn
        // (the Monitor's receive policy sheets once read commands.receiveError(),
        // which CommandRecorder did not have): every such warning fails the case.
        function init() {
            failOnWarning(/TypeError/);
        }
        function cleanup() {
            Ui.Navigation.speechPeriodMs = 5000;
            Ui.Navigation.modals = [];
            Ui.Navigation.layers = [];
            testContext.resetPins();
            callHistory.setSaveFailing(false);
            testContext.resetBackup();
            // Issue #828: the store notice case's files would otherwise put a card on every later Home.
            testContext.setSignalSearchStoreFiles([]);
        }

        // The walk sees what TalkBack sees: a plain or ignored Text is unreached, a named one or a button's own label
        // is reached, and a hidden or wordless one is not asked about. A label whose words its button does not say
        // is unreached too.
        function test_1_walk_finds_plain_text() {
            controls.visible = true;
            waitForRendering(controls);
            var found = testContext.unreachedTexts(controls).map(function (entry) {
                return entry.objectName;
            }).sort();
            compare(JSON.stringify(found), JSON.stringify(["ignoredText", "mislabelled", "plainText"]));
            var named = findChild(controls, "namedText");
            verify(testContext.nodeCarries(named, "read as static text"));
            verify(!testContext.nodeCarries(named, "words nobody reads"));
            verify(!testContext.nodeCarries(findChild(controls, "plainText"), "Plain words nobody reads"));
            controls.visible = false;
        }

        // Each screen and sheet as it opens.
        function test_2_screens_as_opened_data() {
            return components_data();
        }
        function test_2_screens_as_opened(data) {
            var item = build(data.spec);
            open(item, data.spec);
            waitForRendering(host);
            var problems = unexplained(item, [], data.spec.file);
            dispose(item);
            compare(problems.length, 0, report(problems));
        }

        // Issue #646: Home on each Listen tab, as a tap there shows it: every text of the section shown is reached,
        // the empty Scan lists line among them.
        function test_2b_home_on_each_tab_data() {
            return [{tag: "systems"}, {tag: "scanLists"}, {tag: "explore"}];
        }
        function test_2b_home_on_each_tab(data) {
            var item = build({file: "HomeScreen"});
            open(item, {});
            item.showSection(data.tag);
            waitForRendering(host);
            wait(20);
            var shown = findChild(item, {systems: "listenSystemsSection", scanLists: "listenScanListsSection",
                explore: "listenExploreSection"}[data.tag]);
            verify(shown !== null && shown.visible, data.tag + " shown");
            if (data.tag === "scanLists" && scanLists.count === 0)
                verify(findChild(item, "scanListsEmptyHint").visible, "the empty line is part of the walk");
            var problems = unexplained(item, [], "HomeScreen on " + data.tag);
            dispose(item);
            compare(problems.length, 0, report(problems));
        }

        // Listen's saved systems in each state their search and sort put above the cards: the count line, the
        // no-match card, Nearest's location line, the place notice and an update's progress. Every line is reached.
        function test_2c_home_systems_states_data() {
            return [{tag: "a search", query: "county", sort: "added"},
                {tag: "no match", query: "zzz", sort: "added"},
                {tag: "Nearest without a fix", query: "", sort: "nearest"},
                {tag: "Place with unplaced systems", query: "", sort: "place", unplaced: 3},
                {tag: "an update running", query: "", sort: "place", unplaced: 3, update: true},
                {tag: "an update's summary", query: "", sort: "place", unplaced: 3, update: true, finish: true}];
        }
        function test_2c_home_systems_states(data) {
            testContext.useAppPrefs(true);
            testContext.setLocationSupported(true);
            var item = null;
            try {
                verify(savedSystems.add({name: "County P25", sourceType: "rtltcp", freqMhz: "851.0125", rrSid: 9,
                    rrSiteId: 90, siteName: "North"}));
                verify(savedSystems.add({name: "City DMR", sourceType: "rtltcp", freqMhz: "452.5"}));
                prefs.systemsSort = data.sort;
                testContext.setRrPlacesUnplaced(data.unplaced || 0);
                item = build({file: "HomeScreen"});
                open(item, {});
                item.showSection("systems");
                savedSystemCards.query = data.query;
                if (data.update)
                    findChild(item, "savedSystemsControls").updateUnplacedFromRadioReference();
                if (data.finish)
                    testContext.finishRrPlacesUpdate(1, 1);
                waitForRendering(host);
                wait(20);
                var shown = {"a search": "systemsSearchCount", "no match": "systemsNoMatch",
                    "Nearest without a fix": "systemsLocation", "Place with unplaced systems": "systemsPlaceNotice",
                    "an update running": "systemsRrStatus", "an update's summary": "systemsRrSummary"}[data.tag];
                verify(findChild(item, shown).visible, shown + " is part of the walk");
                var problems = unexplained(item, [], "HomeScreen, " + data.tag);
                compare(problems.length, 0, report(problems));
            } finally {
                if (item !== null)
                    dispose(item);
                testContext.resetSavedSystemCards();
                testContext.resetSystemsSort();
                testContext.resetRrPlaces();
                testContext.setLocationSupported(false);
                testContext.useAppPrefs(false);
                while (savedSystems.count)
                    savedSystems.remove(0);
            }
        }

        // Each screen and sheet with every branch shown at once; each sheet inside it on its own, as the top layer.
        function test_3_every_branch_shown_data() {
            return components_data();
        }
        function test_3_every_branch_shown(data) {
            var item = build(data.spec);
            open(item, data.spec);
            if (data.spec.ready !== undefined)
                tryVerify(data.spec.ready, 5000, data.spec.file + " has what it shows");
            // Every branch shown at once changes what moving readings show without a step; a short period lets
            // their names catch up before the walk.
            Ui.Navigation.speechPeriodMs = 10;
            reveal(item);
            var nested = sheetsWithin(item, []);
            Ui.Navigation.layers = [];
            Ui.Navigation.modals = isSheet(item) ? [item] : [];
            waitForRendering(host);
            // A group whose rows the reveal rebuilt names them once the rebuild is over (SpeechPacer), later where timers
            // are late.
            waitForQuietNames();
            Ui.Navigation.speechPeriodMs = 5000;
            everyBranchShown = true;
            try {
                var problems = unexplained(item, nested, data.spec.file);
                for (var i = 0; i < nested.length; ++i) {
                    Ui.Navigation.modals = [nested[i]];
                    problems = problems.concat(unexplained(nested[i], sheetsWithin(nested[i], []),
                                                           data.spec.file + " > " + (nested[i].objectName || nested[i].accessibleName)));
                }
            } finally {
                everyBranchShown = false;
            }
            dispose(item);
            compare(problems.length, 0, report(problems));
        }

        // Issue #782: each sheet, open with every branch shown, then covered by another sheet: nothing of it is in the
        // tree. A part with no gate of its own (Accessible.ignored on the navigation gate) would stay in the tree under
        // the top sheet, its covered panel skipped, and a swipe would reach it.
        function test_3b_covered_sheet_leaves_the_tree_data() {
            return components_data().filter(function (row) {
                return /Sheet$|Dialog$|Menu$|Flow$|Editor$|Selector$/.test(row.spec.file);
            });
        }
        function test_3b_covered_sheet_leaves_the_tree(data) {
            var item = build(data.spec);
            open(item, data.spec);
            reveal(item);
            var cover = Qt.createQmlObject("import QtQuick; Item { visible: true }", host);
            Ui.Navigation.layers = [];
            Ui.Navigation.modals = isSheet(item) ? [item, cover] : [cover];
            waitForRendering(host);
            wait(20);
            var left = testContext.accessibleNodesUnder(item).filter(function (node) {
                return node.inTree;
            }).map(function (node) {
                return node.file + "#" + node.objectName + " " + JSON.stringify(node.name);
            });
            cover.destroy();
            dispose(item);
            compare(left.length, 0, data.spec.file + " covered still has in the tree: " + JSON.stringify(left));
        }

        // Issue #828 (emulator): a running search's Now panel. Android reads a node as its name, then its description
        // (descriptionForInterface), so a description that repeats the name reads the words twice ("Tuning…,
        // Tuning…"). And with a detection's menu open from its history row, nothing of the screen under it is in the
        // tree: each part has its own navigation gate, so none is lifted over the covered panel.
        // Issue #902: a Diagnostics row is read only while Pause holds the log. Streaming again (Resume), Qt's own
        // interface for it is no stop and offers no SetFocus, not only nameless and out of the tree.
        function test_diagnostics_rows_streaming_are_no_stop() {
            diagnosticsLog.paused = false;
            testContext.pushDiagnostic("reach stream line");
            diagnosticsLog.refresh();
            var screen = build({file: "DiagnosticsScreen"});
            open(screen, {});
            diagnosticsLog.paused = true;
            waitForRendering(host);
            var rows = [];
            (function walk(item) {
                for (var child of item.children) {
                    if (typeof child.line === "string" && child.line.indexOf("reach stream line") >= 0)
                        rows.push(child);
                    walk(child);
                }
            })(screen);
            verify(rows.length > 0, "the line is a row");
            var row = rows[0];
            var paused = testContext.accessibleNode(row);
            verify(paused.inTree && paused.focusable, "paused: a stop in the tree");
            diagnosticsLog.paused = false;
            var streaming = testContext.accessibleNode(row);
            var stop = streaming.focusable || streaming.actions.indexOf(testContext.setFocusAction) >= 0;
            dispose(screen);
            verify(!streaming.inTree && streaming.name === "", "streaming: out of the tree, nameless");
            verify(!stop, "streaming: no stop, " + JSON.stringify(streaming.actions));
        }
        function test_3c_signal_search_now_panel_data() {
            var hit = {id: "41", freqMHz: "451.012500", frequency: 451012500, power: -32.1, range: "Local UHF"};
            return [
                {tag: "tuning", heard: "Tuning…", status: {phase: 2, owned: true, session: "17", pass: 1,
                    rangeName: "Local UHF", hit: {}}},
                {tag: "confirmed", heard: "P25 · confirmed", status: {phase: 4, owned: true, session: "17", pass: 1,
                    rangeName: "Local UHF", livePowerValid: true, livePower: -47.2,
                    hit: Object.assign({}, hit, {confirmed: true, protocol: "P25", site: "WACN BEE00 · SYS 1A3",
                        access: "NAC 293", targetText: "TG 100", sourceText: "SRC 2001",
                        knownNames: ["Warehouse", "Dock security", "Yard"]})}},
                {tag: "unresolved", heard: "NFM monitoring · digital identification unresolved",
                    status: {phase: 4, owned: true, session: "17", pass: 1, rangeName: "Local UHF",
                        hit: Object.assign({}, hit, {unresolved: true})}}
            ];
        }
        function test_3c_signal_search_now_panel(data) {
            searchFake.history = [{id: "40", session: "17", freqMHz: "462.575000", frequency: 462575000, power: -40,
                confirmed: false, ended: true, matches: [], recordingKey: "17:40"}];
            searchFake.status = data.status;
            var screen = build({file: "SignalSearchScreen", properties: {searchModel: searchFake, sessionActive: true}});
            waitForRendering(host);
            // The paced names catch up with a new state at once (a step).
            wait(50);
            var nodes = testContext.accessibleNodesUnder(screen).filter(function (node) {
                return node.inTree;
            }).map(function (node) {
                var full = testContext.accessibleNode(node.item);
                return {what: node.file + "#" + node.objectName, name: full.name, description: full.description};
            });
            var twice = nodes.filter(function (node) {
                return node.name.length > 0 && node.description.length > 0
                    && (node.description.indexOf(node.name) >= 0 || node.name.indexOf(node.description) >= 0);
            });
            compare(twice.length, 0, data.tag + ": named twice: " + JSON.stringify(twice));
            verify(nodes.some(function (node) { return node.name === data.heard; }),
                   data.tag + ": \"" + data.heard + "\" is heard: " + JSON.stringify(nodes.map(function (n) { return n.name; })));

            // Each reading's node made while it is a stop (a screen reader holds it from before the menu opened).
            var readings = ["searchStrength", "searchIdentification", "searchDetail", "searchSaved"];
            for (var shown of readings)
                testContext.accessibleNode(findChild(screen, shown));
            // Issue #902: a reading a screen reader's SetFocus gave the keyboard gives it back once it is covered.
            var focused = null;
            for (var candidate of readings) {
                var reading = findChild(screen, candidate);
                if (reading.text.length > 0 && testContext.accessibleNode(reading).focusable) {
                    focused = reading;
                    break;
                }
            }
            if (focused !== null) {
                testContext.accessibleDoAction(focused, testContext.setFocusAction);
                verify(focused.activeFocus, data.tag + ": SetFocus gives the reading the keyboard");
            }
            findChild(screen, "searchHistoryActions").activate();
            var menu = findChild(screen, "searchDetectionMenu");
            verify(menu.visible, "the row's menu is open");
            if (focused !== null)
                tryVerify(function () { return !focused.activeFocus && !focused.focus; }, 1000,
                          data.tag + ": covered, the reading gives the keyboard back");
            waitForRendering(host);
            wait(20);
            var left = testContext.accessibleNodesUnder(screen).filter(function (node) {
                return node.inTree && !within(node.item, [menu]);
            }).map(function (node) {
                return node.file + "#" + node.objectName + " " + JSON.stringify(node.name);
            });
            menu.cancel();
            // Issue #902: Qt's own interface for each Now reading, not only its role. Qt makes a text a stop each time
            // its role turns StaticText (the menu closing) and keeps that as the role turns Pane again, so under a
            // sheet that leaves the panel enabled (unlike this menu) none may be a stop or offer SetFocus, and a
            // cached node's SetFocus takes no keyboard.
            tryVerify(function () { return !menu.visible; });
            var sheet = Qt.createQmlObject("import QtQuick; Item {}", host);
            var modals = Ui.Navigation.modals;
            Ui.Navigation.modals = modals.concat([sheet]);
            // The menu handed the keyboard back to the reading that had it; covered again, the reading lets it go.
            tryVerify(function () {
                return readings.every(function (name) { return !findChild(screen, name).activeFocus; });
            }, 1000, data.tag + ": covered, no reading keeps the keyboard");
            var stops = [];
            for (var reading of readings) {
                var line = findChild(screen, reading);
                var readingNode = testContext.accessibleNode(line);
                testContext.accessibleDoAction(line, testContext.setFocusAction);
                if (readingNode.focusable || readingNode.actions.indexOf(testContext.setFocusAction) >= 0 || line.activeFocus)
                    stops.push(reading + " " + JSON.stringify(readingNode.actions));
            }
            Ui.Navigation.modals = modals;
            sheet.destroy();
            dispose(screen);
            searchFake.status = {phase: 0};
            searchFake.history = [];
            compare(left.length, 0, data.tag + ": under the menu, still in the tree: " + JSON.stringify(left));
            compare(stops.length, 0, data.tag + ": under a sheet, a reading is still a stop: " + JSON.stringify(stops));
        }

        // Each screen and card (every component test_3b leaves out), open with every branch shown, then covered by a
        // sheet: nothing of it is in the tree, and each node that was comes back once the sheet closes. A part with no
        // gate of its own stayed reachable under the sheet, its name included: History's save warning under the detail
        // sheet, the Call recordings notices and export progress, Settings' notices, the Scan list's named choices,
        // the Spectrum's tune buttons, the wizard's copy progress and Home's backup error.
        function test_3d_covered_screen_leaves_the_tree_data() {
            return components_data().filter(function (row) {
                return !/Sheet$|Dialog$|Menu$|Flow$|Editor$|Selector$/.test(row.spec.file);
            });
        }
        function test_3d_covered_screen_leaves_the_tree(data) {
            var item = build(data.spec);
            open(item, data.spec);
            reveal(item);
            Ui.Navigation.layers = [];
            Ui.Navigation.modals = [];
            waitForRendering(host);
            wait(20);
            var before = testContext.accessibleNodesUnder(item).filter(function (node) {
                return node.inTree;
            });
            var cover = Qt.createQmlObject("import QtQuick; Item { visible: true }", host);
            Ui.Navigation.modals = [cover];
            waitForRendering(host);
            wait(20);
            var left = testContext.accessibleNodesUnder(item).filter(function (node) {
                return node.inTree;
            }).map(function (node) {
                return node.file + "#" + node.objectName + " " + JSON.stringify(node.name);
            });
            Ui.Navigation.modals = [];
            cover.destroy();
            waitForRendering(host);
            wait(20);
            var lost = before.filter(function (node) {
                return !testContext.accessibleNode(node.item).inTree;
            }).map(function (node) {
                return node.file + "#" + node.objectName + " " + JSON.stringify(node.name);
            });
            dispose(item);
            verify(before.length > 0, data.spec.file + " has nodes in the tree before the sheet");
            compare(left.length, 0, data.spec.file + " covered still has in the tree: " + JSON.stringify(left));
            compare(lost.length, 0, data.spec.file + " uncovered lost from the tree: " + JSON.stringify(lost));
        }

        // The monitor in a two-slot call with its details open: the hero, the other slot and every reading group.
        function test_4_monitor_in_a_call() {
            testContext.setHostRunning(true);
            var calls = {leadSlot: 1, twoSlotCarrier: true, slot1CallState: 2, slot2CallState: 2, slot1CallName: "Dispatch",
                slot2CallName: "Fireground", slot1TgId: 456, slot2TgId: 789, slot1TgText: "456", slot2TgText: "789",
                slot1SrcText: "2001", slot1CallEnc: true, slot1EncText: "AES-256 · key 1", slot2CallEnc: true,
                slot2CallEmergency: true, slot1Channel: "Main", radioInput: true, carrierLock: true, snrValid: true,
                snrDb: 12.5, centerFreqHz: 851012500, qualityValid: true, ccFecValid: true, ccFecOkPct: 98,
                encLockoutCount: 1, tetraVisible: true, tetraModeText: "Trunked", tetraSecurityText: "Class 1",
                tetraCodecText: "OK"};
            var restore = {};
            for (var key in calls) {
                restore[key] = metrics[key];
                testContext.setMetric(key, calls[key]);
            }
            // Built on the call: names follow moving readings at their pace (SpeechPacer), so the readings are set
            // first and the walk sees names that have caught up.
            var monitor = build({file: "MonitorScreen"});
            testContext.setPrefs("monitorDetailsExpanded", true);
            waitForRendering(host);
            wait(20);
            var problems = unexplained(monitor, [], "MonitorScreen in a call");
            testContext.setPrefs("monitorDetailsExpanded", false);
            for (var name in restore)
                testContext.setMetric(name, restore[name]);
            testContext.setHostRunning(false);
            dispose(monitor);
            compare(problems.length, 0, report(problems));
        }

        // Rows that come from a model the bare fixture leaves empty: saved-system cards on Home, imported files,
        // RadioReference sites, the wizard's CSV choices, the Diagnostics log while paused and the key sheet's slots.
        function test_5_model_rows() {
            var groups = testContext.writeFixtureCsv("reach-groups.csv", "id,mode,name\n1001,A,Dispatch\n1002,A,Fireground\n");
            var imported = testContext.importNow(groups, "group");
            verify(imported.ok, "the fixture CSV must import");
            savedSystems.add({name: "County P25", sourceType: "rtltcp", freqMhz: "851.0125"});
            var systemUid = savedSystems.get(savedSystems.count - 1).uid;
            var systemRow = savedSystems.rowForUid(systemUid);
            // Issue #801: Home's Pinned strip and sheet, with a pin of each.
            compare(listenPins.pin("system", systemUid), "");
            compare(listenPins.pin("search", ""), "");
            var rrBefore = {credentialsReady: radioReference.credentialsReady, systemDetails: radioReference.systemDetails,
                sites: radioReference.sites};
            testContext.setRadioReference("credentialsReady", true);
            testContext.setRadioReference("systemDetails", {sid: 6673, name: "Test System", typeDescr: "Project 25",
                flavorDescr: "Phase II"});
            testContext.setRadioReference("sites", [
                {siteNumber: 1, descr: "Alpha", freqCount: 11, controlFreqMhz: "851.0125", simulcast: false,
                    freqMhz: "851.0125", colorCode: ""},
                {siteNumber: 2, descr: "Bravo", freqCount: 13, controlFreqMhz: "852.5", simulcast: false,
                    freqMhz: "852.5", colorCode: ""}]);
            var slotsBefore = metrics.decryptionSlots;
            testContext.setMetric("decryptionSlots", [{slot: 1, status: "Encrypted", protocol: "dmr", lastObserved: false,
                algorithm: "21", keyId: "1A", effectiveId: "", source: "Call 1", availability: "No matching key",
                fallback: "", blockReason: "", materialKind: "", targetId: "100", group: true, privateCall: false,
                dmr: true, profileRef: ""}]);
            callHistory.pushEncrypted("TODAY");
            callHistory.pushEmergency();
            diagnosticsLog.paused = false;
            testContext.pushDiagnostic("reach fixture line");
            diagnosticsLog.refresh();
            var problems = [];
            // How each screen shows that its rows are on screen, so the walk is known to cover them.
            var rowsShown = {
                HomeScreen: function (screen) {
                    var title = findChild(screen, "savedSystemTitle");
                    return title !== null && title.visible && title.text === "County P25";
                },
                ImportsScreen: function (screen) {
                    return findChild(screen, "importedFilesList").count > 0 && !findChild(screen, "importsEmptyMessage").visible;
                },
                RadioReferenceScreen: function (screen) {
                    return screen.systemLoaded && screen.siteList.length === 2;
                },
                KeySheet: function (sheet) {
                    return findChild(sheet, "keySheetSlots").count === 1;
                },
                DiagnosticsScreen: function (screen) {
                    return diagnosticsLog.paused && diagnosticsLog.rowCount() > 0;
                },
                // A named row, a deny, a kill command heard twice and the gap row.
                ActivityScreen: function (screen) {
                    var view = findChild(screen, "activityList");
                    return view.count === unitActivity.count + 1 && view.itemAtIndex(0) !== null;
                },
                HistoryScreen: function (screen) {
                    var shown = false;
                    (function look(item) {
                        for (var k = 0; k < item.children.length; ++k) {
                            if (item.children[k].objectName === "rowEncTag" && item.children[k].visible)
                                shown = true;
                            look(item.children[k]);
                        }
                    })(screen);
                    return shown;
                }
            };
            testContext.clearUnitActivity();
            verify(testContext.pushUnitActivity({kind: "registration", subject: 10}));
            for (var k = 0; k < 1029; ++k)
                verify(testContext.pushUnitActivity({kind: "registration", subject: 100000 + k}, false));
            verify(testContext.pushUnitActivity({kind: "affiliation", subject: 1234567, group: 100, name: "Engine 7"}, false));
            verify(testContext.pushUnitActivity({kind: "deny", subject: 1234568, reason: 0x20}, false));
            verify(testContext.pushUnitActivity({kind: "kill", subject: 1234569}, false));
            verify(testContext.pushUnitActivity({kind: "kill", subject: 1234569}));
            for (var file of ["HomeScreen", "ImportsScreen", "RadioReferenceScreen", "KeySheet", "DiagnosticsScreen",
                    "HistoryScreen", "ActivityScreen"]) {
                var item = build({file: file});
                open(item, {});
                if (file === "DiagnosticsScreen")
                    diagnosticsLog.paused = true;
                waitForRendering(host);
                wait(20);
                verify(rowsShown[file](item), file + " shows its model's rows");
                problems = problems.concat(unexplained(item, sheetsWithin(item, []), file + " with rows"));
                if (file === "HomeScreen")
                    problems = problems.concat(pinnedReach(item));
                dispose(item);
            }
            diagnosticsLog.paused = false;
            // The Activity screen's gap row, at the bottom of its list.
            var activity = build({file: "ActivityScreen"});
            open(activity, {});
            var activityRows = findChild(activity, "activityList");
            activityRows.positionViewAtEnd();
            waitForRendering(host);
            wait(20);
            verify(activityRows.itemAtIndex(activityView.rowForSeq(0)) !== null, "the gap row is on screen");
            problems = problems.concat(unexplained(activity, [], "ActivityScreen gap row"));
            dispose(activity);
            testContext.clearUnitActivity();
            // The wizard's CSV choices, its picker open on talkgroup lists.
            var wizard = build({file: "WizardScreen"});
            open(wizard, {});
            var sheet = findChild(wizard, "wizardCsvSheet");
            wizard.pickerTarget = "group";
            sheet.visible = true;
            Ui.Navigation.modals = [sheet];
            waitForRendering(host);
            wait(20);
            verify(sheet.entries.length > 0, "the picker lists the imported file");
            problems = problems.concat(unexplained(sheet, [], "WizardScreen CSV choices"));
            dispose(wizard);
            // Leave the fixture as it was.
            savedSystems.remove(systemRow);
            importedFiles.remove(importedFiles.rowForPath(imported.path));
            for (var key in rrBefore)
                testContext.setRadioReference(key, rrBefore[key]);
            testContext.setMetric("decryptionSlots", slotsBefore);
            diagnosticsLog.clear();
            callHistory.clearAll();
            compare(problems.length, 0, report(problems));
        }

        // Issue #801: every pin on Home's strip and More are named nodes in the tree, the title once, and so is each row
        // of the Pinned sheet once it is open on top; the sheet's words are all reached.
        function pinnedReach(home) {
            var problems = [];
            var strip = findChild(home, "pinnedStrip");
            var named = [];
            for (var child of strip.children) {
                if (child.objectName === "pinnedStripPin" && child.opacity > 0)
                    named.push(child);
            }
            named.push(findChild(home, "pinnedStripMore"));
            var expected = ["Start County P25", "Open Signal search", "All pinned shortcuts"];
            if (named.length !== expected.length)
                problems.push("Home strip: " + named.length + " controls, expected " + expected.length);
            for (var i = 0; i < named.length && i < expected.length; ++i) {
                var node = testContext.accessibleNode(named[i]);
                if (!node.exists || !node.inTree || node.name !== expected[i] || node.role !== Accessible.Button)
                    problems.push("Home strip: " + expected[i] + " not reached: " + JSON.stringify(node));
            }
            // On the desktop with pins the title is fixed above the strip, and read once (controller ruling on D2).
            if (home.pinnedHeader)
                problems.push("Home: expected the desktop host here");
            var titles = testContext.accessibleNodesUnder(home).filter(function (node) {
                return node.inTree && node.role === Accessible.Heading && node.name === "Listen";
            });
            if (titles.length !== 1 || titles[0].objectName !== "listenHeaderTitle")
                problems.push("Home: the Listen title read " + titles.length + " times: " + JSON.stringify(titles.map(function (node) {
                    return node.objectName;
                })));
            var sheet = findChild(home, "pinnedSheet");
            sheet.open();
            waitForRendering(host);
            wait(20);
            problems = problems.concat(unexplained(sheet, [], "HomeScreen > Pinned sheet with rows"));
            var rows = ["Start County P25", "Unpin County P25", "Open Signal search", "Unpin Signal search"];
            var found = testContext.accessibleNodesUnder(sheet).filter(function (node) {
                return node.inTree && node.role === Accessible.Button;
            }).map(function (node) {
                return node.name;
            });
            for (var name of rows) {
                if (found.indexOf(name) < 0)
                    problems.push("Pinned sheet: " + name + " not reached: " + JSON.stringify(found));
            }
            sheet.visible = false;
            return problems;
        }

        // The wizard's Advanced header is a button TalkBack can press, saying whether it is open.
        function test_6_wizard_advanced_header_is_a_button() {
            var wizard = build({file: "WizardScreen"});
            open(wizard, {});
            var header = findChild(wizard, "wizardAdvancedHeader");
            verify(header !== null);
            wizard.step = 1;
            waitForRendering(host);
            verify(header.visible, "the header is on the decode step");
            var node = testContext.accessibleNode(header);
            verify(node.exists && node.inTree, JSON.stringify(node));
            compare(node.role, Accessible.Button);
            compare(node.name, "Advanced");
            verify(/Collapsed$/.test(node.description), node.description);
            verify(!wizard.advancedOpen);
            verify(testContext.pressAccessible(header), "the header offers a press action");
            verify(wizard.advancedOpen, "pressing it opens the section");
            verify(/Expanded$/.test(testContext.accessibleNode(header).description));
            verify(testContext.pressAccessible(header));
            verify(!wizard.advancedOpen, "pressing it again closes the section");
            dispose(wizard);
        }

        // The application-key request is one link node TalkBack can open: read without its markup, with no second
        // hyperlink node for its anchor (an accessible StyledText gets one per anchor, which has no action), and a
        // touch on the link's words lands on that node, whose press opens the link.
        function test_6_radio_reference_link_opens() {
            var editor = build({file: "RadioReferenceAccountEditor"});
            open(editor, {});
            waitForRendering(host);
            var link = findChild(editor, "radioReferenceAppKeyLink");
            verify(link !== null && link.visible);
            var node = testContext.accessibleNode(link);
            verify(node.exists && node.inTree, JSON.stringify(node));
            compare(node.role, Accessible.Link);
            compare(node.childCount, 0, "no hyperlink node beside it");
            verify(node.name.indexOf("<") < 0 && node.name.indexOf("radioreference.com/account/api/apply") >= 0, node.name);
            compare(testContext.accessibleNode(link.children[0]).exists, false, "the line itself has no node");
            // Where the link's words are drawn: the end of the line's last line.
            var line = link.children[0];
            var touched = testContext.accessibleNodeAt(link, line.width / 2, line.height - 4);
            verify(touched.exists, "a touch on the link lands on a node");
            compare(touched.object, link, "and on the link node: " + JSON.stringify({role: touched.role, name: touched.name}));
            testContext.captureOpenedUrls();
            var pressed = testContext.pressAccessible(touched.object);
            var opened = testContext.openedUrls();
            testContext.releaseOpenedUrls();
            dispose(editor);
            verify(pressed, "the link offers a press action");
            compare(JSON.stringify(opened), JSON.stringify(["https://www.radioreference.com/account/api/apply"]));
        }

        // The monitor's LOCK reading says its state, which the dot shows by colour only.
        function test_6_monitor_lock_reading_says_its_state() {
            var restore = {radioInput: metrics.radioInput, carrierLock: metrics.carrierLock};
            testContext.setMetric("radioInput", true);
            testContext.setMetric("carrierLock", true);
            var monitor = build({file: "MonitorScreen"});
            testContext.setPrefs("monitorDetailsExpanded", true);
            waitForRendering(host);
            wait(20);
            var strip = findChild(monitor, "signalStrip");
            verify(/(^|, )Carrier lock(,|$)/.test(testContext.accessibleNode(strip).name), testContext.accessibleNode(strip).name);
            // A change of lock is a step: the strip says it at once.
            testContext.setMetric("carrierLock", false);
            tryVerify(function () {
                return /(^|, )No carrier lock(,|$)/.test(testContext.accessibleNode(strip).name);
            }, 500, "the strip says the lock is lost");
            testContext.setPrefs("monitorDetailsExpanded", false);
            dispose(monitor);
            for (var key in restore)
                testContext.setMetric(key, restore[key]);
        }

        // Every allowlist entry explains a text some case met: an entry nothing needs any more must go.
        function test_9_allowlist_entries_are_all_needed() {
            var unused = [];
            for (var i = 0; i < allowlist.length; ++i) {
                if (!used[i])
                    unused.push(allowlist[i].file + " " + allowlist[i].name);
            }
            compare(unused.length, 0, "allowlist entries no case needed: " + JSON.stringify(unused));
        }
    }
}
