import "../../../src/ui/qt/qml" as Ui
// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Window
import QtTest

Item {
    width: 360
    height: 900

    Ui.ScanListScreen {
        id: screen

        anchors.fill: parent
    }

    SignalSpy {
        id: closedSpy
        target: screen
        signalName: "closed"
    }

    Component {
        id: numericEditor
        Ui.ScanListScreen {
            width: 360
            height: 900
        }
    }

    Component {
        id: numericClosedSpy
        SignalSpy {
            signalName: "closed"
        }
    }

    // #832: a draft opened again after a commit ran, before its answer is in.
    Connections {
        id: reopenOnCommit
        target: importedFiles
        enabled: false
        function onEntriesChanged() {
            reopenOnCommit.enabled = false;
            screen.openFor(-1);
        }
    }

    TestCase {
        function init() {
            testContext.setDocumentPickerSupported(true);
            testContext.resetHostPlayback();
            screen.visible = true;
            while (scanLists.count)
                scanLists.remove(0);
            screen.openFor(-1);
            closedSpy.clear();
        }

        function cleanup() {
            wait(0);
            screen.Window.window.requestActivate();
            while (scanLists.count)
                scanLists.remove(0);
            decoderHost.keyboardTop = -1;
            testContext.setPrefs("appearance", 0);
        }

        function test_cancel_target_import_preserves_draft_data() {
            return [{tag: "manual-primary"}, {tag: "csv-primary"}, {tag: "manual-sheet"}, {tag: "csv-sheet"}];
        }

        function test_cancel_target_import_preserves_draft(data) {
            screen.addFrequency("Keep unsaved entry", "p25", "851.5");
            if (data.tag.indexOf("csv") === 0) {
                screen.draft = Object.assign({}, screen.draft, {targetSource: "csv", targetsCsvPath: "keep.csv"});
                screen.targetRows = [{id: "Keep preview"}];
            }
            var before = screen.fingerprint();
            var initial = screen.initialDraft;
            var preview = JSON.stringify(screen.targetRows);
            if (data.tag.indexOf("primary") >= 0) {
                screen.importTargets();
                testContext.answerDocumentCancelled(testContext.lastDocumentRequest().id);
            } else {
                var source = testContext.writeFixtureCsv("cancel-targets.csv",
                    "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-trunk,851012500,missing-map.csv,,,\n");
                // The scan list drops a pick that is not for its current
                // targets, so the import carries the context importTargets() gives.
                var flow = findChild(screen, "targetCsvImport");
                flow.begin(source, "Targets.csv", "trunkTargets", screen.importContext());
                tryVerify(function () { return flow.requiredFiles.length > 0; }, 5000, "the companions are asked for");
                findChild(screen, "csvCompanionSheet").requestDismiss();
                tryCompare(flow, "active", false);
            }
            compare(screen.fingerprint(), before);
            compare(screen.initialDraft, initial);
            compare(JSON.stringify(screen.targetRows), preview);
        }

        // #832: a target import answers later. Its failures say why, and a
        // draft opened again since it began ignores even a successful answer.
        function test_target_import_failures_say_why() {
            var flow = findChild(screen, "targetCsvImport");
            flow.begin(testContext.storePath("fixtures/scan-gone.csv"), "scan-gone.csv", "trunkTargets", screen.importContext());
            tryCompare(flow, "active", false);
            compare(screen.targetImportProblem, "Could not read scan-gone.csv. Check that it is still available, then try again.");
            var bad = testContext.writeFixtureCsv("scan-bad-targets.csv", "not,a,target,header\n1,2,3,4\n");
            flow.begin(bad, "scan-bad-targets.csv", "trunkTargets", screen.importContext());
            tryCompare(flow, "active", false);
            verify(screen.targetImportProblem.length > 0, "a format failure is explained");
            verify(screen.targetImportProblem.indexOf("Could not read") < 0, "and reads apart from a read failure: " + screen.targetImportProblem);
            // The parser's reason, said with the file it is about.
            verify(screen.targetImportProblem.indexOf("Could not import scan-bad-targets.csv: ") === 0, screen.targetImportProblem);
            verify(!screen.csvMode);
        }

        function test_reopened_draft_ignores_a_late_target_import() {
            var flow = findChild(screen, "targetCsvImport");
            var source = testContext.writeFixtureCsv("scan-late-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-conventional,851500000,,,,\n");
            reopenOnCommit.enabled = true;
            flow.begin(source, "Targets.csv", "trunkTargets", screen.importContext());
            tryCompare(flow, "active", false);
            verify(!reopenOnCommit.enabled, "the draft was opened again before the answer");
            verify(!screen.csvMode, "the draft opened since keeps its own targets");
            compare(screen.validationText, "");
            while (importedFiles.count)
                importedFiles.remove(0);
        }

        function test_closing_cancels_a_target_import() {
            var flow = findChild(screen, "targetCsvImport");
            var source = testContext.writeFixtureCsv("scan-closed-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-conventional,851500000,,,,\n");
            var count = importedFiles.count;
            testContext.holdImports(true);
            flow.begin(source, "Targets.csv", "trunkTargets", screen.importContext());
            verify(flow.copying);
            screen.visible = false;
            tryCompare(flow, "active", false);
            testContext.holdImports(false);
            screen.visible = true;
            compare(importedFiles.count, count, "the cancelled copy added nothing");
            verify(!screen.csvMode);
        }

        // #831: a target CSV opened from another app starts the new draft's
        // targets, as a picked one does; a second while one runs is refused
        // and leaves the first alone.
        function test_import_targets_from_a_reference() {
            var header = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n";
            var first = testContext.writeFixtureCsv("incoming-targets.csv", header + "one,p25-conventional,851500000,,,,\ntwo,p25-conventional,852500000,,,,\n");
            var second = testContext.writeFixtureCsv("incoming-other.csv", header + "three,p25-conventional,853500000,,,,\n");
            var flow = findChild(screen, "targetCsvImport");
            try {
                screen.openFor(-1);
                testContext.holdImports(true);
                verify(screen.importTargetsFrom(first, "incoming-targets.csv"));
                verify(flow.copying);
                compare(flow.type, "trunkTargets");
                verify(!screen.importTargetsFrom(second, "incoming-other.csv"), "refused while an import runs");
                verify(flow.copying);
                compare(flow.fileName, "incoming-targets.csv");
                testContext.holdImports(false);
                tryCompare(flow, "active", false);
                verify(screen.csvMode, "the draft takes the imported targets");
                compare(screen.targetRows.length, 2);
                compare(screen.targetRows[0].id, "one");
                compare(screen.validationText, "");
                verify(screen.fingerprint() !== screen.initialDraft, "closing asks before the imported targets are lost");
            } finally {
                testContext.holdImports(false);
                while (importedFiles.count)
                    importedFiles.remove(0);
            }
        }

        // ---- issue #829: the target CSV pick belongs to the list it was asked for ----

        function targetsPath(name) {
            var path = testContext.writeFixtureCsv(name,
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-conventional,851500000,,,,\n");
            verify(path.length > 0);
            return path;
        }
        function targetsFile(name) {
            return testContext.fileUrl(targetsPath(name));
        }
        function clearLibrary() {
            while (importedFiles.count)
                importedFiles.remove(0);
        }
        function test_picked_targets_are_selected() {
            try {
                screen.importTargets();
                testContext.answerDocumentPicked(testContext.lastDocumentRequest().id, targetsFile("picked-targets.csv"), "Picked targets.csv", false);
                // #832: the copy answers later, from the import worker.
                tryVerify(function () { return screen.csvMode; }, 5000, "the picked targets are selected");
                // The provider's own name for the document: a local file's name.
                compare(importedFiles.get(importedFiles.rowForPath(screen.draft.targetsCsvPath)).name, "picked-targets.csv");
                compare(screen.targetRows.length, 1);
            } finally {
                clearLibrary();
            }
        }
        // B4: reusing the editor (openFor) or closing it, by any route, ends a
        // pick still out; its late answer imports and selects nothing.
        function test_a_pick_ends_with_its_editor_data() {
            return [{tag: "openFor"}, {tag: "hidden"}];
        }
        function test_a_pick_ends_with_its_editor(data) {
            try {
                var flow = findChild(screen, "targetCsvImport");
                screen.importTargets();
                var id = testContext.lastDocumentRequest().id;
                if (data.tag === "openFor")
                    screen.openFor(-1);
                else
                    screen.visible = false;
                verify(!flow.active, "the pick ended with the editor");
                verify(testContext.documentCalls().some(function (call) {
                    return call.name === "cancelDocumentRequest" && call.id === id;
                }), "the host request was cancelled");
                testContext.answerDocumentPicked(id, targetsFile("late-targets.csv"), "late.csv", false);
                compare(screen.draft.targetSource, "entries");
                compare(importedFiles.count, 0, "nothing was imported");
                compare(screen.validationText, "");
            } finally {
                clearLibrary();
            }
        }
        // A target CSV chosen from the library, or a switch back to entries,
        // while the picker is out wins over the pick that answers after it.
        function test_newer_choice_survives_a_late_pick_data() {
            return [{tag: "library"}, {tag: "clear"}, {tag: "entries"}];
        }
        function test_newer_choice_survives_a_late_pick(data) {
            try {
                var library = testContext.importNamed(targetsPath("library-targets.csv"), "Library.csv", "trunkTargets");
                verify(library.ok);
                screen.importTargets();
                var id = testContext.lastDocumentRequest().id;
                if (data.tag === "library") {
                    screen.selectTargets(library.path);
                } else if (data.tag === "clear") {
                    screen.selectTargets("");
                } else {
                    var mode = control("scanTargetMode");
                    mode.selected(1);
                    mode.selected(0);
                }
                var draft = JSON.stringify(screen.draft);
                testContext.answerDocumentPicked(id, targetsFile("late-targets.csv"), "late.csv", false);
                tryCompare(findChild(screen, "targetCsvImport"), "active", false);
                compare(JSON.stringify(screen.draft), draft, "the newer choice stays");
                compare(importedFiles.count, 1, "the dropped pick imported nothing");
            } finally {
                clearLibrary();
            }
        }
        // A picker failure shows its reason on the import problem line, as an
        // alert read out once; the same failure again is read out again.
        function test_picker_failure_is_shown_and_read_out() {
            var said = screen.announcements;
            screen.importTargets();
            testContext.answerDocumentUnavailable(testContext.lastDocumentRequest().id, "unreadable");
            var message = "That app gave DSD-neo a file it can't open. Pick the file from another app.";
            compare(screen.targetImportProblem, message);
            var line = control("scanTargetImportProblem");
            verify(line.visible, "shown on saved systems & frequencies too");
            compare(line.text, message);
            compare(line.Accessible.role, Accessible.AlertMessage);
            compare(screen.announcements, said + 1);
            compare(screen.announced, message);
            compare(screen.draft.targetSource, "entries");
            screen.importTargets();
            testContext.answerDocumentUnavailable(testContext.lastDocumentRequest().id, "unreadable");
            compare(screen.announcements, said + 2);
            screen.showValidation("Name this scan list.");
            var validation = control("scanValidation");
            compare(validation.Accessible.role, Accessible.StaticText, "an ordinary message is not an alert");
            verify(line.visible, "and does not hide the import's reason");
            compare(line.Accessible.role, Accessible.AlertMessage);
        }

        // ---- A refused target CSV keeps its reason; a list without one is told so ----

        readonly property string targetsHeader: "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
        readonly property string noTargetText: "Choose a target CSV for this list: import one, or select one you imported before."
        function chooseTargetCsvMode() {
            control("scanTargetMode").selected(1);
            verify(screen.csvMode);
        }
        function pickTargets(name, content) {
            screen.importTargets();
            var path = testContext.writeFixtureCsv(name, content);
            testContext.answerDocumentPicked(testContext.lastDocumentRequest().id, testContext.fileUrl(path), name, false);
            tryCompare(findChild(screen, "targetCsvImport"), "active", false, 5000);
        }
        function refuseTargets() {
            pickTargets("scan-refused.csv", "name,frequency\nA,851.0125\n");
            verify(screen.targetImportProblem.indexOf("Could not import scan-refused.csv: ") === 0, screen.targetImportProblem);
            return screen.targetImportProblem;
        }

        // The report: Target CSV, a CSV the import refuses, then Validate and
        // Save. The reason stays on screen, and the list is told it has no
        // target CSV, not that one went missing.
        function test_refused_target_csv_keeps_its_reason_through_validate() {
            try {
                edit("scanListName", "Refused");
                chooseTargetCsvMode();
                var said = screen.announcements;
                var reason = refuseTargets();
                verify(reason.indexOf("header must start with") > 0, reason);
                var line = control("scanTargetImportProblem");
                verify(line.visible);
                compare(screen.announcements, said + 1);
                compare(screen.draft.targetsCsvPath || "", "");
                verify(!screen.validate());
                compare(screen.validationText, noTargetText);
                verify(control("scanValidation").visible);
                compare(line.text, reason, "Validate keeps the import's reason");
                screen.save();
                compare(scanLists.count, 0);
                compare(line.text, reason, "so does Save");
                // The same failure again is said again.
                refuseTargets();
                compare(screen.announcements, said + 2);
                // A target CSV the import takes ends it.
                pickTargets("scan-taken.csv", targetsHeader + "one,p25-conventional,851500000,,,,\n");
                compare(screen.targetImportProblem, "");
                verify(!line.visible);
                verify(screen.validate(), screen.validationText);
            } finally {
                clearLibrary();
            }
        }

        // Nothing picked at all says the same: there is no target CSV yet.
        function test_target_csv_list_without_a_file_is_told_to_choose_one() {
            edit("scanListName", "Empty");
            chooseTargetCsvMode();
            verify(!screen.validate());
            compare(screen.validationText, noTargetText);
        }

        // What keeps the reason and what ends it.
        function test_import_problem_lifecycle_data() {
            return [{tag: "picker cancel", keeps: true}, {tag: "companion cancel", keeps: true},
                    {tag: "late answer dropped", keeps: true}, {tag: "same source again", keeps: true},
                    {tag: "other source", keeps: false}, {tag: "another draft", keeps: false},
                    {tag: "dropdown choice", keeps: false}];
        }
        function test_import_problem_lifecycle(data) {
            var flow = findChild(screen, "targetCsvImport");
            try {
                chooseTargetCsvMode();
                var reason = refuseTargets();
                if (data.tag === "picker cancel") {
                    screen.importTargets();
                    compare(screen.targetImportProblem, reason, "asking again keeps it until there is an answer");
                    testContext.answerDocumentCancelled(testContext.lastDocumentRequest().id);
                } else if (data.tag === "companion cancel") {
                    var source = testContext.writeFixtureCsv("lifecycle-companion.csv",
                        targetsHeader + "one,p25-trunk,851012500,missing-map.csv,,,\n");
                    flow.begin(source, "Targets.csv", "trunkTargets", screen.importContext());
                    tryVerify(function () { return flow.requiredFiles.length > 0; }, 5000, "the companions are asked for");
                    findChild(screen, "csvCompanionSheet").requestDismiss();
                    tryCompare(flow, "active", false);
                } else if (data.tag === "late answer dropped") {
                    var late = testContext.writeFixtureCsv("lifecycle-late.csv", targetsHeader + "one,p25-conventional,851500000,,,,\n");
                    testContext.holdImports(true);
                    flow.begin(late, "Late.csv", "trunkTargets", screen.importContext());
                    // A newer choice of source (the same one again) makes the copy's answer late.
                    control("scanTargetMode").selected(1);
                    testContext.holdImports(false);
                    tryCompare(flow, "active", false, 5000);
                    compare(screen.draft.targetsCsvPath || "", "", "the late answer is not taken");
                } else if (data.tag === "same source again") {
                    control("scanTargetMode").selected(1);
                } else if (data.tag === "other source") {
                    control("scanTargetMode").selected(0);
                } else if (data.tag === "another draft") {
                    screen.openFor(-1);
                } else {
                    var taken = testContext.writeFixtureCsv("lifecycle-library.csv", targetsHeader + "one,p25-conventional,851500000,,,,\n");
                    verify(testContext.importNow(taken, "trunkTargets").ok);
                    choose("scanTargetCsvPicker", 1);
                }
                compare(screen.targetImportProblem, data.keeps ? reason : "");
            } finally {
                testContext.holdImports(false);
                clearLibrary();
            }
        }

        // Open with: a refused target CSV leaves the new draft on saved
        // systems & frequencies, where the reason shows all the same.
        function test_refused_open_with_shows_its_reason() {
            var bad = testContext.writeFixtureCsv("incoming-refused.csv", "name,frequency\nA,851.0125\n");
            verify(screen.importTargetsFrom(bad, "incoming-refused.csv"));
            tryCompare(findChild(screen, "targetCsvImport"), "active", false, 5000);
            verify(!screen.csvMode);
            verify(control("scanTargetImportProblem").visible);
            verify(screen.targetImportProblem.indexOf("Could not import incoming-refused.csv: ") === 0, screen.targetImportProblem);
        }

        // A change of target source clears what Validate said about the other one.
        function test_source_change_clears_the_validation_line() {
            edit("scanListName", "Switch");
            chooseTargetCsvMode();
            verify(!screen.validate());
            compare(screen.validationText, noTargetText);
            control("scanTargetMode").selected(1);
            compare(screen.validationText, noTargetText, "choosing the same source again changes nothing");
            control("scanTargetMode").selected(0);
            compare(screen.validationText, "");
        }

        // The user's own scroll ends a reveal still waiting: opening Advanced
        // afterwards does not jump back to the import's reason.
        function test_scroll_cancels_the_import_reveal() {
            chooseTargetCsvMode();
            screen.advancedOpen = true;
            var scroll = findChild(screen, "scanListScroll");
            // Once Advanced has finished opening: a height still changing reveals the focused control. The same height for
            // twice the opening's 150 ms: two looks alike can both come before it begins, on the page as it was.
            var settled = -1;
            var since = 0;
            tryVerify(function () {
                if (scroll.contentHeight !== settled) {
                    settled = scroll.contentHeight;
                    since = testContext.monotonicMs();
                }
                return testContext.monotonicMs() - since >= 300 && settled > scroll.height + 400;
            }, 5000, "a page long enough to scroll, at rest");
            screen.showImportProblem("Could not import scroll.csv: bad header");
            verify(screen.importRevealPending);
            scroll.movementStarted();
            verify(!screen.importRevealPending);
            // Down past the import line, as the user's own scroll leaves it.
            scroll.contentY = scroll.contentHeight - scroll.height;
            var at = scroll.contentY;
            verify(at > 400, "scrolled " + at + " of " + scroll.contentHeight + " in " + scroll.height);
            screen.revealValidation();
            wait(100);
            fuzzyCompare(scroll.contentY, at, 1, "the scroll stays where the user put it");
        }

        // The reveal of a refused import waits for layout on a timer the screen
        // owns; closing and opening another draft before it runs drops it.
        function test_close_before_the_import_reveal_runs() {
            chooseTargetCsvMode();
            screen.showImportProblem("Could not import late.csv: bad header");
            screen.visible = false;
            screen.visible = true;
            screen.openFor(-1);
            wait(50);
            compare(screen.targetImportProblem, "");
            verify(!screen.importRevealPending);
        }

        function test_edit_entries_and_persist() {
            screen.draft.name = "Local";
            screen.addFrequency("Simplex", "p25", "851.5");
            compare(screen.entries.length, 1);
            screen.save();
            compare(scanLists.count, 1);
            var uid = scanLists.get(0).uid;
            screen.openFor(0);
            compare(screen.entries[0].freqMhz, "851.5");
            screen.setEntry(0, "enabled", false);
            screen.saveDraft();
            compare(scanLists.getByUid(uid).entries[0].enabled, false);
            verify(scanLists.getByUid(uid).isDraft);
        }

        function test_imported_target_preview_and_save() {
            var source = testContext.writeFixtureCsv("scan-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\nCSV ID,p25-conventional,851500000,,,,,--scan-max-visit-ms 20000\n");
            var result = testContext.importNow(source, "trunkTargets");
            verify(result.ok, result.detail || "Import failed");
            try {
                screen.draft.name = "Imported";
                screen.selectTargets(result.path);
                verify(screen.csvMode);
                compare(screen.entries.length, 0);
                compare(screen.targetRows.length, 1);
                compare(screen.targetRows[0].id, "CSV ID");
                compare(screen.targetRows[0].dwellMs, -1);
                verify(visualChild(control("scanTargetCsvBadge"), function (item) {
                    return item.visible && item.text === "TARGET CSV";
                }) !== null);
                verify(screen.validate(), screen.validationText);
                screen.save();
                compare(scanLists.get(0).targetSource, "csv");
                compare(scanLists.get(0).targetsCsvPath, result.path);
                screen.openFor(0);
                compare(screen.targetRows.length, 1);
                var preview = visualChild(screen, "scanTargetPreview");
                verify(preview !== null);
                tryVerify(function() { return preview.height > 0; });
            } finally {
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        // Issue #521: each target's own --squelch-db shows in the preview, and a target
        // without one says it inherits.
        function test_imported_target_preview_shows_squelch() {
            var source = testContext.writeFixtureCsv("squelch-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                + "thr,p25-conventional,851500000,,,,,--squelch-db -60\n"
                + "off,dmr-conventional,461000000,,,,,--squelch-db 0\n"
                + "inh,nxdn48-conventional,461556250,,,,,\n");
            var result = testContext.importNow(source, "trunkTargets");
            verify(result.ok, result.detail || "Import failed");
            try {
                screen.selectTargets(result.path);
                compare(screen.targetRows.length, 3);
                var preview = visualChild(screen, "scanTargetPreview");
                verify(preview !== null);
                tryVerify(function() { return preview.count === 3 && preview.itemAtIndex(2) !== null; });
                verify(preview.itemAtIndex(0).text.indexOf("Squelch: -60 dB") >= 0, preview.itemAtIndex(0).text);
                verify(preview.itemAtIndex(1).text.indexOf("Squelch: off") >= 0, preview.itemAtIndex(1).text);
                verify(preview.itemAtIndex(2).text.indexOf("Squelch: inherit") >= 0, preview.itemAtIndex(2).text);
                // The rows read in the editor's own type, not the platform's
                // larger default.
                compare(preview.itemAtIndex(0).font.family, Ui.Theme.sans);
                compare(preview.itemAtIndex(0).font.pixelSize, Math.round(Ui.Theme.fontSize(13)));
            } finally {
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        // Issue #526: an nfm-conventional target's own --nfm-bandwidth-hz shows in the preview,
        // one without it says it inherits, and a digital target says nothing about it.
        function test_imported_target_preview_shows_bandwidth() {
            var source = testContext.writeFixtureCsv("bandwidth-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                + "own,nfm-conventional,154430000,,,,,--nfm-bandwidth-hz 11250\n"
                + "inh,nfm-conventional,155100000,,,,,\n"
                + "dig,dmr-conventional,461000000,,,,,\n"
                + "tower,am-conventional,118300000,,,,,--am-bandwidth-hz 8333\n"
                + "guard,am-conventional,121500000,,,,,\n");
            var result = testContext.importNow(source, "trunkTargets");
            verify(result.ok, result.detail || "Import failed");
            try {
                screen.selectTargets(result.path);
                compare(screen.targetRows.length, 5);
                var preview = visualChild(screen, "scanTargetPreview");
                verify(preview !== null);
                tryVerify(function() { return preview.count === 5 && preview.itemAtIndex(4) !== null; });
                verify(preview.itemAtIndex(0).text.indexOf("NFM bandwidth: 11.25 kHz") >= 0, preview.itemAtIndex(0).text);
                verify(preview.itemAtIndex(1).text.indexOf("NFM bandwidth: inherit") >= 0, preview.itemAtIndex(1).text);
                verify(preview.itemAtIndex(2).text.indexOf("bandwidth") < 0, preview.itemAtIndex(2).text);
                // Issue #526: an am-conventional target's width is the AM one.
                verify(preview.itemAtIndex(3).text.indexOf("AM bandwidth: 8.333 kHz") >= 0, preview.itemAtIndex(3).text);
                verify(preview.itemAtIndex(4).text.indexOf("AM bandwidth: inherit") >= 0, preview.itemAtIndex(4).text);
                verify(preview.itemAtIndex(3).text.indexOf("NFM") < 0, preview.itemAtIndex(3).text);
                // An analog target takes no modulation, so the preview names none; a digital one's
                // inherits.
                for (var i = 0; i < 5; ++i) {
                    var text = preview.itemAtIndex(i).text;
                    verify((text.indexOf("Modulation:") >= 0) === (i === 2), text);
                    verify(text.indexOf("Dwell: inherit · Hold: inherit") >= 0 && text.indexOf("Gain: inherit") >= 0,
                           text);
                }
            } finally {
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        // Issue #527: an nfm-conventional target's own tone policy shows in the preview with its
        // list, one without it says it runs the configured policy, and an am or digital target,
        // which cannot set one, says nothing about it.
        function test_imported_target_preview_shows_tone_filter() {
            var source = testContext.writeFixtureCsv("tone-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                + "allow,nfm-conventional,154430000,,,,,--tone-allow 100.0/D023N\n"
                + "block,nfm-conventional,155475000,,,,,--tone-block 67.0\n"
                + "off,nfm-conventional,155520000,,,,,--no-tone-filter\n"
                + "inh,nfm-conventional,155535000,,,,,\n"
                + "tower,am-conventional,118300000,,,,,\n"
                + "dig,dmr-conventional,461000000,,,,,\n");
            var result = testContext.importNow(source, "trunkTargets");
            verify(result.ok, result.detail || "Import failed");
            try {
                screen.selectTargets(result.path);
                compare(screen.targetRows.length, 6);
                var preview = visualChild(screen, "scanTargetPreview");
                verify(preview !== null);
                tryVerify(function() { return preview.count === 6 && preview.itemAtIndex(5) !== null; });
                var want = ["Tone filter: allow 100.0 Hz/D023N", "Tone filter: block 67.0 Hz", "Tone filter: off",
                            "Tone filter: inherit"];
                for (var i = 0; i < 4; ++i)
                    verify(preview.itemAtIndex(i).text.indexOf(want[i]) >= 0, preview.itemAtIndex(i).text);
                verify(preview.itemAtIndex(4).text.indexOf("Tone filter") < 0, preview.itemAtIndex(4).text);
                verify(preview.itemAtIndex(5).text.indexOf("Tone filter") < 0, preview.itemAtIndex(5).text);
            } finally {
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        // Issue #890: the preview names each target's protocol as the editor does, read whole from its
        // type, and gives a modulation only where the type takes one. The import reads the file through
        // the engine's parser, which takes the simplex types.
        function test_imported_target_preview_names_simplex_types() {
            var source = testContext.writeFixtureCsv("simplex-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                + "pmr,dpmr-conventional,446106250,,,,,\n"
                + "dmo,tetra-dmo-conventional,430500000,,,,,\n"
                + "fusion,ysf-conventional,145500000,,,,,\n"
                + "dig,dmr-conventional,461000000,,,,,\n");
            // The engine's target parser takes the types: a one-entry YSF list validates.
            var probe = scanListStarter.validate({uid: "simplex-probe", name: "Probe", sourceType: "usb",
                entries: [{uid: "probe", kind: "freq", protocol: "ysf", freqMhz: "430", enabled: true}]});
            verify(probe.ok, probe.error);
            var result = testContext.importNow(source, "trunkTargets");
            verify(result.ok, result.detail || "Import failed");
            try {
                screen.selectTargets(result.path);
                compare(screen.targetRows.length, 4);
                var preview = visualChild(screen, "scanTargetPreview");
                verify(preview !== null);
                tryVerify(function() { return preview.count === 4 && preview.itemAtIndex(3) !== null; });
                var want = ["pmr · dPMR · 446.106250 MHz", "dmo · TETRA DMO · 430.500000 MHz",
                            "fusion · YSF (C4FM) · 145.500000 MHz", "dig · DMR · 461.000000 MHz"];
                for (var i = 0; i < 4; ++i) {
                    var text = preview.itemAtIndex(i).text;
                    verify(text.indexOf(want[i]) === 0, text);
                    verify((text.indexOf("Modulation:") >= 0) === (i === 3), text);
                }
            } finally {
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        function test_reselect_manual_targets_keeps_entries() {
            screen.addFrequency("First unsaved target", "dmr", "461");
            screen.addFrequency("Second unsaved target", "nxdn", "462");
            var entries = JSON.stringify(screen.entries);
            var source = visualChild(screen, function (item) {
                return item.Accessible.name === "Scan targets";
            });
            verify(source !== null);
            compare(source.currentIndex, 0);
            compare(screen.entries.length, 2);
            compare(screen.draft.targetSource, "entries");

            source.selected(0);

            compare(screen.entries.length, 2);
            compare(JSON.stringify(screen.entries), entries);
            compare(screen.draft.targetSource, "entries");
        }

        function test_reselect_csv_targets_keeps_preview() {
            var fixture = testContext.writeFixtureCsv("scan-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\nCSV ID,p25-conventional,851500000,,,,,--scan-max-visit-ms 20000\n");
            var result = testContext.importNow(fixture, "trunkTargets");
            verify(result.ok, result.detail || "Import failed");
            try {
                screen.selectTargets(result.path);
                compare(screen.targetRows.length, 1);
                compare(screen.targetRows[0].id, "CSV ID");
                var rows = JSON.stringify(screen.targetRows);
                var source = visualChild(screen, function (item) {
                    return item.Accessible.name === "Scan targets";
                });
                verify(source !== null);
                compare(source.currentIndex, 1);
                compare(screen.draft.targetsCsvPath, result.path);

                source.selected(1);

                compare(screen.draft.targetSource, "csv");
                compare(screen.draft.targetsCsvPath, result.path);
                compare(JSON.stringify(screen.targetRows), rows);

                source.selected(0);
                compare(screen.draft.targetSource, "entries");
                compare(screen.draft.targetsCsvPath, result.path);
                compare(JSON.stringify(screen.targetRows), rows);
                compare(screen.entries.length, 0);
            } finally {
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        function test_switch_to_csv_preserves_manual_entries() {
            screen.addFrequency("First unsaved target", "dmr", "461");
            screen.addFrequency("Second unsaved target", "nxdn", "462");
            var source = visualChild(screen, function (item) {
                return item.Accessible.name === "Scan targets";
            });
            verify(source !== null);
            compare(source.currentIndex, 0);
            compare(screen.entries.length, 2);

            source.selected(1);

            compare(screen.draft.targetSource, "csv");
            compare(screen.entries.length, 2);
            source.selected(0);
            compare(screen.entries[0].name, "First unsaved target");
            compare(screen.entries[1].name, "Second unsaved target");
            compare(screen.draft.targetsCsvPath, "");
            compare(screen.targetRows.length, 0);
        }

        function visualChild(item, name) {
            if (typeof name === "function" ? name(item) : item.objectName === name)
                return item;

            var kids = item.contentItem ? [item.contentItem] : item.children || [];
            for (var i = 0; i < kids.length; ++i) {
                var found = visualChild(kids[i], name);
                if (found)
                    return found;
            }
            return null;
        }

        function test_edit_keeps_row_and_focus() {
            screen.addFrequency("First", "dmr", "461");
            wait(20);
            var row = visualChild(screen, "scanEntryRow");
            verify(row !== null);
            row.forceActiveFocus();
            screen.setEntry(0, "name", "Second");
            wait(20);
            compare(visualChild(screen, "scanEntryRow"), row);
            verify(row.activeFocus);
        }

        function test_typing_keeps_cursor_and_persists_each_edit() {
            screen.draft.name = "Typing";
            screen.addFrequency("First", "dmr", "461");
            var field = null;
            tryVerify(function () {
                var control = visualChild(screen, "scanFrequencyName");
                field = control ? control.input : null;
                return field !== null;
            });
            field.forceActiveFocus();
            field.cursorPosition = 2;
            keyClick(Qt.Key_X, Qt.ShiftModifier);
            compare(screen.entries[0].name, "Fixrst");
            compare(field.cursorPosition, 3);
            verify(field.activeFocus);
            keyClick(Qt.Key_Y, Qt.ShiftModifier);
            compare(screen.entries[0].name, "Fixyrst");
            compare(field.cursorPosition, 4);
            verify(field.activeFocus);
            compare(visualChild(screen, "scanFrequencyName").input, field);
            screen.save();
            compare(scanLists.get(0).entries[0].name, "Fixyrst");
        }

        function test_reorder_remove() {
            screen.addFrequency("First", "dmr", "461");
            screen.addFrequency("Second", "nxdn", "462");
            screen.moveEntry(1, -1);
            compare(screen.entries[0].name, "Second");
            screen.removeEntry(0);
            compare(screen.entries.length, 1);
        }

        function test_validate_never_persists() {
            screen.draft.name = "Unsaved";
            screen.addFrequency("Simplex", "p25", "851.5");
            verify(screen.validate(), screen.validationText);
            compare(scanLists.count, 0);
            screen.closed();
            compare(scanLists.count, 0);
        }

        // Gate r1 F7: Save holds a list to its own tuner, whatever the app
        // receiver: an RTL list with a 10 MHz target saves under an app Airspy,
        // with its next start's refusal shown; an Airspy list with it does not
        // save under an app RTL-SDR.
        function test_save_judges_the_list_on_its_own_tuner() {
            testContext.useLifecycleHost(true);
            try {
                verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
                screen.draft.name = "Low";
                screen.addFrequency("Low", "p25", "10");
                screen.save();
                compare(scanLists.count, 1, screen.validationText);
                screen.openFor(-1);
                verify(prefs.setAppReceiver({kind: "usb"}));
                screen.draft.name = "Low Airspy";
                screen.draft.sourceType = "airspy";
                screen.addFrequency("Low", "p25", "10");
                screen.save();
                compare(scanLists.count, 1, "an Airspy list it cannot tune is not saved");
                verify(screen.validationText.indexOf("10.000000 MHz") >= 0, screen.validationText);
            } finally {
                testContext.clearAppReceiver();
                testContext.useLifecycleHost(false);
            }
        }

        function test_invalid_requires_explicit_draft() {
            screen.draft.name = "Incomplete";
            screen.save();
            compare(scanLists.count, 0);
            verify(screen.validationText.length > 0);
            screen.saveDraft();
            compare(scanLists.count, 1);
            verify(scanLists.get(0).isDraft);
            verify(!scanListStarter.start(scanLists.get(0), null).ok);
        }

        function control(name, root) {
            var item = visualChild(root || screen, name);
            verify(item !== null, name);
            return item;
        }

        // The entry rows, in list order.
        function entryRow(index) {
            var rows = [];
            (function collect(item) {
                if (item.objectName === "scanEntryRow")
                    rows.push(item);
                var kids = item.contentItem ? [item.contentItem] : item.children || [];
                for (var i = 0; i < kids.length; ++i)
                    collect(kids[i]);
            })(screen);
            rows.sort(function (a, b) {
                return a.index - b.index;
            });
            verify(index < rows.length, "entry row " + index);
            return rows[index];
        }

        function edit(name, value, root) {
            var field = control(name, root);
            field.input.forceActiveFocus();
            field.input.selectAll();
            keyClick(Qt.Key_Backspace);
            for (var i = 0; i < value.length; ++i)
                keyClick(value.charAt(i));
            compare(field.text, value, name);
        }

        function choose(name, index, root) {
            var picker = control(name, root);
            // An entry the picker does not have fails here rather than stepping forever.
            verify(index >= 0 && index < picker.count, name + " has no entry " + index);
            while (picker.currentIndex < index)
                picker.incrementCurrentIndex();
            while (picker.currentIndex > index)
                picker.decrementCurrentIndex();
            picker.activated(index);
        }
        // A bandwidth picked by its label, as a tap on its row picks it.
        function chooseWidth(label) {
            var index = control("scanTuner_bandwidthKhz").model.indexOf(label);
            verify(index >= 0, label);
            choose("scanTuner_bandwidthKhz", index);
        }

        function test_header_back_and_discard() {
            var back = control("scanListBack");
            back.Accessible.pressAction();
            compare(closedSpy.count, 1);
            closedSpy.clear();
            edit("scanListName", "Unsaved");
            back.Accessible.pressAction();
            compare(closedSpy.count, 0);
            var dialog = findChild(screen, "scanListDiscardDialog");
            verify(dialog.visible);
            var discard = visualChild(dialog, function(item) { return item.text === "Discard changes" && item.activate; });
            verify(discard !== null);
            discard.Accessible.pressAction();
            compare(closedSpy.count, 1);
        }

        // A frequency typed into "Add a frequency" but not added yet is still
        // typing: Back asks before it goes, as for any other change.
        function test_unadded_frequency_asks_before_closing_data() {
            return [{tag: "name", field: "scanAddFrequencyName", value: "Fire"}, {tag: "frequency", field: "scanAddFrequency", value: "851.5"}];
        }
        function test_unadded_frequency_asks_before_closing(data) {
            var back = control("scanListBack");
            edit(data.field, data.value);
            back.Accessible.pressAction();
            compare(closedSpy.count, 0, "the unadded entry survives Back");
            var dialog = findChild(screen, "scanListDiscardDialog");
            verify(dialog.visible);
            var keep = visualChild(dialog, function(item) { return item.text === "Keep editing" && item.activate; });
            keep.Accessible.pressAction();
            compare(control(data.field).text, data.value);
            back.Accessible.pressAction();
            var discard = visualChild(dialog, function(item) { return item.text === "Discard changes" && item.activate; });
            discard.Accessible.pressAction();
            compare(closedSpy.count, 1);
            compare(screen.entries.length, 0);
        }

        // An Airspy gain index commits only when its field loses focus, and an
        // emptied one never does. Typing still counts as a change, so leaving
        // asks before it goes, and reopening the list shows its settings, not
        // the typing a dismissed edit left behind.
        function test_pending_airspy_gain_counts_and_is_reset_on_reopen() {
            screen.draft = Object.assign({}, screen.draft, {sourceType: "airspy", airspy: {gain_mode: "sensitivity", sensitivity_gain: 9}});
            screen.initialDraft = screen.fingerprint();
            var controls = findChild(screen, "scanAirspyControls");
            var gain = findChild(controls, "airspy_sensitivity_gain");
            verify(gain !== null);
            compare(gain.text, "9");
            gain.text = "";
            verify(screen.fingerprint() !== screen.initialDraft, "an emptied gain is a change");
            control("scanListBack").Accessible.pressAction();
            compare(closedSpy.count, 0, "the emptied gain survives Back");
            var dialog = findChild(screen, "scanListDiscardDialog");
            verify(dialog.visible);
            var discard = visualChild(dialog, function(item) { return item.text === "Discard changes" && item.activate; });
            discard.Accessible.pressAction();
            compare(closedSpy.count, 1);
            screen.draft.name = "Airspy list";
            screen.draft = Object.assign({}, screen.draft, {name: "Airspy list", sourceType: "airspy", airspy: {gain_mode: "sensitivity", sensitivity_gain: 9}, isDraft: true});
            verify(screen.persist());
            gain.text = "14";
            screen.openFor(0);
            compare(gain.text, "9", "reopening shows the setting, not the dropped typing");
            compare(screen.fingerprint(), screen.initialDraft);
        }

        // Gate r5z: a stored serial no text names stays one when its field is focused and left without typing: Save
        // stays held, never "any Airspy".
        function test_airspy_serial_no_text_survives_focus() {
            edit("scanListName", "Airspy no-text serial");
            screen.addFrequency("Simplex", "p25", "851.5");
            screen.draft = Object.assign({}, screen.draft, {sourceType: "airspy", airspy: {serial: []}});
            var controls = findChild(screen, "scanAirspyControls");
            var serial = findChild(controls, "airspy_serial");
            serial.forceActiveFocus();
            verify(serial.activeFocus);
            findChild(controls, "airspy_sample_rate").forceActiveFocus();
            verify(!serial.activeFocus);
            verify(Array.isArray(screen.draft.airspy.serial), "the draft keeps the stored serial");
            screen.save();
            compare(closedSpy.count, 0, "Save is held");
            compare(scanLists.count, 0);
        }

        // Gate r5t: an Airspy list saves its gains in the ASCII digits the decoder reads, an untouched stored gain in
        // another locale's digits (the field's validator takes them) included.
        function test_airspy_list_saves_ascii_gains() {
            edit("scanListName", "Airspy digits");
            screen.addFrequency("Simplex", "p25", "851.5");
            var gain = findChild(findChild(screen, "scanAirspyControls"), "airspy_sensitivity_gain");
            var locale = gain.validator.locale;
            gain.validator.locale = "ar_EG";
            screen.draft = Object.assign({}, screen.draft, {sourceType: "airspy",
                airspy: {gain_mode: "sensitivity", sensitivity_gain: "\u0661\u0662"}});
            compare(gain.text, "\u0661\u0662", "shown as stored");
            verify(gain.acceptableInput);
            screen.save();
            gain.validator.locale = locale;
            compare(closedSpy.count, 1, screen.validationText);
            compare(scanLists.get(0).airspy.sensitivity_gain, "12");
        }

        // A-B4, A-B6: an Airspy list saves only the serial and gain text its fields show as valid: an emptied
        // index or a serial of another shape holds Save, with the field's own reason, rather than keep the old
        // value or wait on a device that never matches.
        function test_airspy_fields_hold_save_data() {
            return [{tag: "emptied gain", field: "airspy_sensitivity_gain", text: "", error: "Enter an index from 0 to 21."},
                    {tag: "gain out of range", field: "airspy_sensitivity_gain", text: "22", error: "Enter an index from 0 to 21."},
                    {tag: "0x serial", field: "airspy_serial", text: "0x1234",
                     error: "Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy."}];
        }
        function test_airspy_fields_hold_save(data) {
            edit("scanListName", "Airspy fields");
            screen.addFrequency("Simplex", "p25", "851.5");
            screen.draft = Object.assign({}, screen.draft, {sourceType: "airspy", airspy: {gain_mode: "sensitivity", sensitivity_gain: 9}});
            var controls = findChild(screen, "scanAirspyControls");
            var field = findChild(controls, data.field);
            verify(field !== null);
            field.forceActiveFocus();
            field.text = data.text;
            screen.save();
            compare(closedSpy.count, 0, "Save is held");
            compare(scanLists.count, 0);
            compare(screen.validationText, data.error);
            screen.saveDraft();
            compare(scanLists.count, 0, "so is Save as draft");
            field.forceActiveFocus();
            field.text = data.field === "airspy_serial" ? "0123456789ABCDEF" : "12";
            screen.save();
            compare(closedSpy.count, 1, screen.validationText);
            compare(scanLists.get(0).airspy[data.field.substring(7)], data.field === "airspy_serial" ? "0123456789ABCDEF" : "12");
        }

        // Issue #924: the production preferences with @p choice as the app receiver; null puts the fixture's map
        // back (As saved), every receiver field removed.
        function useReceiver(choice) {
            for (var key of ["kind", "rtlSerial", "host", "port", "airspy"])
                testContext.storeAppReceiverField(key, undefined);
            testContext.useAppPrefs(choice !== null);
            if (choice !== null)
                verify(prefs.setAppReceiver(choice));
        }

        // Issue #924: a new list starts on the app receiver and says so under the tuner chips; an edit keeps its
        // own tuner.
        function test_receiver_notice_and_fresh_draft_prefill() {
            var notice = control("scanReceiverNotice");
            verify(!notice.visible, "As saved says nothing");
            useReceiver({kind: "rtltcp", host: "10.9.8.7", port: 4321});
            try {
                verify(notice.visible);
                compare(notice.text, "Starts on the app receiver (RTL-TCP · 10.9.8.7:4321) while it is set in Settings.");
                screen.openFor(-1);
                compare(screen.draft.sourceType, "rtltcp");
                compare(control("scanHost").text, "10.9.8.7");
                compare(control("scanPort").text, "4321");
                compare(screen.fingerprint(), screen.initialDraft, "the prefill is the draft's baseline");
                verify(prefs.setAppReceiver({kind: "usb", rtlSerial: "00000102"}));
                screen.openFor(-1);
                compare(screen.draft.sourceType, "usb");
                compare(control("scanRtlSerial").text, "00000102");
                verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "0123456789ABCDEF"}}));
                screen.openFor(-1);
                compare(screen.draft.sourceType, "airspy");
                compare(findChild(control("scanAirspyControls"), "airspy_serial").text, "0123456789ABCDEF");
                verify(scanLists.add({name: "Own tuner", isDraft: true, sourceType: "usb", rtlSerial: "MINE",
                                      entries: [{kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5"}]}));
                screen.openFor(0);
                compare(screen.draft.sourceType, "usb", "an edit keeps its own tuner");
                compare(control("scanRtlSerial").text, "MINE");
                verify(notice.visible, "and says what it starts on");
            } finally {
                useReceiver(null);
            }
            screen.openFor(-1);
            compare(screen.draft.sourceType, "usb", "As saved: a new list's own default");
        }

        // Issue #924: an Airspy list that starts on an RTL receiver shows the list and entry gain, which then
        // applies; a refused gain holds Save. The bandwidth note names what the list runs at on that receiver.
        function test_gain_and_bandwidth_follow_the_effective_receiver() {
            edit("scanListName", "Airspy list");
            screen.addFrequency("Simplex", "p25", "851.5");
            screen.draft = Object.assign({}, screen.draft, {sourceType: "airspy", airspy: {}});
            screen.advancedOpen = true;
            verify(!control("scanGainMode").visible, "an Airspy As saved has no RTL gain");
            verify(!control("scanEntryGainMode").visible);
            useReceiver({kind: "usb", rtlSerial: ""});
            try {
                verify(control("scanGainMode").visible, "it starts on an RTL-SDR, so the gain applies");
                verify(control("scanEntryGainMode").visible, "the entry gain too");
                control("scanGainMode").selected(2);
                edit("scanTuner_gainDb", "99");
                screen.save();
                compare(closedSpy.count, 0, "a refused gain holds Save");
                edit("scanTuner_gainDb", "33");
                screen.save();
                compare(closedSpy.count, 1, "the gain shown saves: " + screen.validationText);
                compare(scanLists.get(0).sourceType, "airspy", "its own tuner stays");
                compare(scanLists.get(0).gainDb, 33, "the gain shown is the gain saved");
                screen.openFor(0);
                screen.advancedOpen = true;
                prefs.bandwidthKhz = 32;
                screen.draft = Object.assign({}, screen.draft, {sourceType: "usb"});
                verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
                compare(control("scanBandwidthNote").text, "App default · " + sessionArgs.effectiveBandwidthKhz("", "airspy", 32) + " kHz",
                        "the bandwidth the list runs at on the Airspy it starts on");
                verify(sessionArgs.effectiveBandwidthKhz("", "airspy", 32) !== sessionArgs.effectiveBandwidthKhz("", "usb", 32), "the case's premise");
                verify(prefs.setAppReceiver({kind: ""}));
                compare(control("scanBandwidthNote").text, "App default · " + sessionArgs.effectiveBandwidthKhz("", "usb", 32) + " kHz");
            } finally {
                prefs.bandwidthKhz = 48;
                useReceiver(null);
            }
        }

        function test_advanced_hidden_by_default_and_keyboard_accessible() {
            verify(!control("scanAdvancedBody").visible);
            var toggle = control("scanAdvancedToggle");
            toggle.forceActiveFocus();
            keyClick(Qt.Key_Space);
            verify(control("scanAdvancedBody").visible);
            toggle.Accessible.pressAction();
            verify(!control("scanAdvancedBody").visible);
        }

        function test_advanced_navigation_uses_its_own_surface() {
            var toggle = control("scanAdvancedToggle");
            toggle.focus = false;
            var layer = {surface: toggle};
            Ui.Navigation.addLayer(layer);
            try {
                verify(toggle.activeFocusOnTab);
                verify(!toggle.Accessible.ignored);
                toggle.Accessible.pressAction();
                verify(screen.advancedOpen);
                toggle.forceActiveFocus();
                keyClick(Qt.Key_Space);
                verify(!screen.advancedOpen);
            } finally {
                Ui.Navigation.removeLayer(layer);
            }
        }

        function test_tuner_modes_have_accessible_names() {
            // In Advanced, named only while it is open (issue #902 B9).
            compare(control("scanGainMode").Accessible.name, "", "collapsed, nameless");
            screen.advancedOpen = true;
            var names = {
                scanGainMode: "Gain",
                scanPpmMode: "Frequency correction",
                scanTuner_bandwidthKhz: "Bandwidth",
                scanBiasTee: "Bias tee"
            };
            for (var name in names)
                compare(control(name).Accessible.name, names[name], name);
        }

        function test_tuner_object_names_identify_text_fields() {
            for (var key of ["gainDb", "ppm", "defaultDwellMs", "defaultHoldMs"]) {
                var field = control("scanTuner_" + key);
                verify(field.input !== undefined, key);
                verify(field.label.length > 0, key);
            }
            // B9: the bandwidth is a choice of the widths the radio runs, not a text field.
            var bandwidth = control("scanTuner_bandwidthKhz");
            compare(bandwidth.input, undefined, "bandwidthKhz");
            screen.advancedOpen = true;
            compare(bandwidth.Accessible.name, "Bandwidth");
        }

        // B9 / D6: App default and the eight widths every radio runs; App
        // default says what it runs on this list's radio.
        function test_bandwidth_offers_the_widths_a_radio_runs() {
            control("scanAdvancedToggle").Accessible.pressAction();
            var bandwidth = control("scanTuner_bandwidthKhz");
            compare(JSON.stringify(bandwidth.model), JSON.stringify(["App default", "4 kHz", "6 kHz", "8 kHz", "12 kHz", "16 kHz", "24 kHz", "48 kHz", "72 kHz"]));
            compare(bandwidth.displayText, "App default");
            compare(control("scanBandwidthNote").text, "App default · 48 kHz");
            // An odd app default says what this radio runs it at.
            testContext.setPrefs("bandwidthKhz", 25);
            try {
                compare(control("scanBandwidthNote").text, "App default · 48 kHz");
                screen.draft = Object.assign({}, screen.draft, {sourceType: "airspy"});
                compare(control("scanBandwidthNote").text, "App default · 24 kHz");
            } finally {
                testContext.setPrefs("bandwidthKhz", 48);
            }
            chooseWidth("72 kHz");
            compare(screen.draft.bandwidthKhz, 72);
            verify(!control("scanBandwidthNote").visible, "a width the radio runs needs no note");
        }

        // B9: a list saved with a width no radio runs (an older build took any
        // number) shows it as it is, with what it runs at, and saves it
        // unchanged until another width is picked. Opening another list drops it.
        function test_odd_stored_bandwidth_shown_and_kept() {
            verify(scanLists.add({name: "Odd width", isDraft: true, bandwidthKhz: 25, entries: []}));
            verify(scanLists.add({name: "Plain width", isDraft: true, bandwidthKhz: 48, entries: []}));
            screen.openFor(0);
            control("scanAdvancedToggle").Accessible.pressAction();
            var bandwidth = control("scanTuner_bandwidthKhz");
            compare(bandwidth.displayText, "25 kHz");
            compare(bandwidth.model.length, 10);
            compare(control("scanBandwidthNote").text, "Runs at 48 kHz on an RTL-SDR, 24 kHz on an Airspy.");
            compare(screen.fingerprint(), screen.initialDraft, "opening rewrote the width");
            chooseWidth("48 kHz");
            compare(screen.draft.bandwidthKhz, 48);
            compare(bandwidth.model.length, 10, "the list does not change under the reader");
            chooseWidth("25 kHz");
            compare(screen.draft.bandwidthKhz, 25);
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1);
            compare(Number(scanLists.get(0).bandwidthKhz), 25);
            screen.openFor(0);
            chooseWidth("48 kHz");
            screen.openFor(1);
            compare(bandwidth.displayText, "48 kHz");
            compare(bandwidth.model.indexOf("25 kHz"), -1, "another list's width is offered here");
        }

        function test_legacy_numeric_fields_round_trip_data() {
            var cases = [
                {tag: "automatic", gain: 0, bw: -1, bias: 1, dwell: 2500, hold: 0,
                 gainMode: 1, gainLabel: "Automatic", bwMode: 0, biasMode: 1, biasLabel: "On"},
                {tag: "inherited", gain: -1, bw: -1, bias: -1, dwell: 0, hold: 0,
                 gainMode: 0, gainLabel: "App default", bwMode: 0, biasMode: 0, biasLabel: "App default"},
                {tag: "explicit", gain: 25, bw: 24, bias: 0, dwell: 1000, hold: 2000,
                 gainMode: 2, gainLabel: "Set", bwMode: 1, biasMode: 2, biasLabel: "Off"}
            ];
            var rows = [];
            for (var row of cases) {
                rows.push(Object.assign({}, row, {tag: row.tag + "-numbers", strings: false}));
                rows.push(Object.assign({}, row, {tag: row.tag + "-strings", strings: true}));
            }
            return rows;
        }

        function test_legacy_numeric_fields_round_trip(data) {
            function stored(value) {
                return data.strings ? String(value) : value;
            }
            verify(scanLists.add({
                name: "Legacy numeric fields", isDraft: true,
                gainDb: stored(data.gain), bandwidthKhz: stored(data.bw), biasTee: stored(data.bias),
                defaultDwellMs: stored(data.dwell), defaultHoldMs: stored(data.hold), ppm: "0",
                entries: [{kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5",
                           gainDb: stored(data.gain), dwellMs: stored(data.dwell), holdMs: stored(data.hold)}]
            }));
            screen.openFor(0);
            control("scanAdvancedToggle").Accessible.pressAction();
            var gain = control("scanGainMode");
            compare(gain.currentIndex, data.gainMode);
            compare(gain.model[gain.currentIndex], data.gainLabel);
            compare(control("scanTuner_gainDb").text, data.gain > 0 ? String(data.gain) : "");
            var bandwidth = control("scanTuner_bandwidthKhz");
            compare(bandwidth.model[bandwidth.currentIndex], data.bwMode ? data.bw + " kHz" : "App default");
            var bias = control("scanBiasTee");
            compare(bias.currentIndex, data.biasMode);
            compare(bias.model[bias.currentIndex], data.biasLabel);
            if (data.bias === -1) {
                verify(visualChild(screen, function (item) {
                    return item.visible && item.text === "App default · Off";
                }) !== null);
            }
            compare(control("scanPpmMode").currentIndex, 1);
            compare(control("scanTuner_ppm").text, "0");
            compare(control("scanTuner_defaultDwellMs").text, data.dwell > 0 ? String(data.dwell) : "");
            compare(control("scanTuner_defaultHoldMs").text, data.hold > 0 ? String(data.hold) : "");
            compare(control("scanTuner_defaultDwellMs").hint, "Scan default when empty");
            // Stored -1 / 0 / n, as numbers or as an earlier release's strings.
            var entryGain = control("scanEntryGainMode");
            compare(entryGain.currentIndex, data.gainMode);
            compare(entryGain.textAt(entryGain.currentIndex), data.gainMode === 0 ? "Inherit" : data.gainLabel);
            compare(control("scanEntryGain").visible, data.gain > 0);
            compare(control("scanEntryGain").text, data.gain > 0 ? String(data.gain) : "");
            compare(control("scanEntryDwell").text, data.dwell > 0 ? String(data.dwell) : "");
            compare(control("scanEntryHold").text, data.hold > 0 ? String(data.hold) : "");
            compare(control("scanEntryGainHint").text, "Uses the list's gain");
            compare(control("scanEntryGainHint").visible, data.gain < 0);
            compare(control("scanEntryDwell").hint, "List default when empty");

            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1);
            var saved = scanLists.get(0);
            compare(Number(saved.gainDb), data.gain);
            compare(Number(saved.bandwidthKhz), data.bw);
            compare(Number(saved.biasTee), data.bias);
            compare(Number(saved.defaultDwellMs), data.dwell);
            compare(Number(saved.defaultHoldMs), data.hold);
            compare(saved.ppm, "0");
            compare(Number(saved.entries[0].gainDb), data.gain);
            compare(Number(saved.entries[0].dwellMs), data.dwell);
            compare(Number(saved.entries[0].holdMs), data.hold);
            screen.openFor(0);
            compare(control("scanGainMode").currentIndex, data.gainMode);
            compare(control("scanTuner_bandwidthKhz").displayText, data.bwMode ? data.bw + " kHz" : "App default");
            compare(control("scanBiasTee").currentIndex, data.biasMode);
            compare(control("scanEntryGainMode").currentIndex, data.gainMode);
        }

        function test_save_draft_rejects_invalid_set_fields_data() {
            return [
                {tag: "gain-empty", mode: "scanGainMode", index: 2, field: "scanTuner_gainDb", value: "", valid: "25"},
                {tag: "gain-zero", mode: "scanGainMode", index: 2, field: "scanTuner_gainDb", value: "0", valid: "25"},
                {tag: "gain-range", mode: "scanGainMode", index: 2, field: "scanTuner_gainDb", value: "50", valid: "25"},
                {tag: "ppm-empty", mode: "scanPpmMode", index: 1, field: "scanTuner_ppm", value: "", valid: "0"},
                {tag: "ppm-sign", mode: "scanPpmMode", index: 1, field: "scanTuner_ppm", value: "-", valid: "-1"},
                // B9: the engine holds a correction to +-200.
                {tag: "ppm-above-range", mode: "scanPpmMode", index: 1, field: "scanTuner_ppm", value: "201", valid: "200"},
                {tag: "ppm-below-range", mode: "scanPpmMode", index: 1, field: "scanTuner_ppm", value: "-201", valid: "-200"}
            ];
        }

        function test_save_draft_rejects_invalid_set_fields(data) {
            edit("scanListName", "Incomplete override");
            screen.advancedOpen = true;
            control(data.mode).selected(data.index);
            edit(data.field, data.value);
            if (data.mode === "scanGainMode") {
                compare(screen.draft.gainDb, -1);
                control(data.mode).selected(0);
                control(data.mode).selected(data.index);
                compare(screen.draft.gainDb, -1);
            }
            screen.advancedOpen = false;
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 0);
            compare(scanLists.count, 0);
            verify(screen.validationText.length > 0);
            verify(control(data.field).error.length > 0);
            verify(control(data.field).visible);
            compare(control(data.mode).currentIndex, data.index);
            edit(data.field, data.valid);
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1);
            verify(scanLists.get(0).isDraft);
            screen.openFor(0);
            compare(control(data.mode).currentIndex, data.index);
            compare(control(data.field).text, data.valid);
        }

        function test_numeric_input_rejects_localized_and_grouped_values_data() {
            var fields = [
                {field: "scanTuner_gainDb", key: "gainDb", fallback: -1, valid: "25", mode: "scanGainMode", index: 2},
                {field: "scanTuner_ppm", key: "ppm", fallback: "", valid: "-1", mode: "scanPpmMode", index: 1},
                {field: "scanTuner_defaultDwellMs", key: "defaultDwellMs", fallback: 0, valid: "1000"},
                {field: "scanTuner_defaultHoldMs", key: "defaultHoldMs", fallback: 0, valid: "2000"},
                {field: "scanPort", key: "port", fallback: 1234, valid: "1234"},
                {field: "scanEntryDwell", key: "dwellMs", fallback: 0, valid: "1000", entry: true},
                {field: "scanEntryHold", key: "holdMs", fallback: 0, valid: "2000", entry: true},
                // A refused set gain keeps the last valid one: the entry keeps its 25.
                {field: "scanEntryGain", key: "gainDb", fallback: 25, valid: "26", entry: true},
                {field: "scanEntryFrequency", key: "freqMhz", fallback: "", valid: "851.5", entry: true}
            ];
            var rows = [];
            for (var field of fields) {
                for (var value of ["٢٥", "1,024", "0,025", "1,000"])
                    rows.push(Object.assign({}, field, {tag: field.field + "-" + value, value: value}));
            }
            for (var fixture of [
                {field: 0, value: "1e1"}, {field: 0, value: "25.0"}, {field: 0, value: " 25"},
                {field: 1, value: "9999999999999999999999999999999999999999"},
                {field: 1, value: "2147483648"}, {field: 1, value: "201"}, {field: 1, value: "-201"},
                {field: 2, value: "600001"}, {field: 3, value: "-1"},
                {field: 5, value: "600001"}, {field: 6, value: "-1"}, {field: 7, value: "50"},
                {field: 8, value: "NaN"}, {field: 8, value: "Infinity"}
            ]) {
                var rangedField = fields[fixture.field];
                rows.push(Object.assign({}, rangedField, {tag: rangedField.field + "-" + fixture.value, value: fixture.value}));
            }
            return rows;
        }

        function test_numeric_input_rejects_localized_and_grouped_values(data) {
            verify(scanLists.add({
                name: "Explicit numeric settings", isDraft: true, sourceType: "rtltcp", host: "127.0.0.1", port: 1234,
                gainDb: 25, ppm: "-1", bandwidthKhz: 24, defaultDwellMs: 1000, defaultHoldMs: 2000,
                entries: [{kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5",
                           gainDb: 25, dwellMs: 1000, holdMs: 2000}]
            }));
            var before = JSON.stringify(scanLists.get(0));
            // A fresh editor lets this test exercise the commit handler directly
            // without replacing the shared screen's text bindings for later tests.
            var editor = createTemporaryObject(numericEditor, screen.parent);
            var spy = createTemporaryObject(numericClosedSpy, editor, {target: editor});
            editor.openFor(0);
            editor.advancedOpen = true;
            var field = visualChild(editor, data.field);
            verify(field !== null);
            field.input.text = data.value;
            field.input.textEdited();
            compare(field.text, data.value);
            verify(field.error.length > 0, data.field + " must show an error");
            compare((data.entry ? editor.entries[0] : editor.draft)[data.key], data.fallback);
            if (data.mode) {
                var mode = visualChild(editor, data.mode);
                mode.selected(0);
                mode.selected(data.index);
                compare(editor.draft[data.key], data.fallback);
                verify(field.error.length > 0);
            }
            for (var button of ["scanSaveDraft", "scanSave"]) {
                editor.advancedOpen = false;
                visualChild(editor, button).Accessible.pressAction();
                compare(spy.count, 0);
                compare(scanLists.count, 1);
                compare(JSON.stringify(scanLists.get(0)), before);
                verify(editor.validationText.length > 0);
                verify(field.visible);
                verify(field.error.length > 0);
            }
            verify(JSON.stringify(editor.selectedDraft()).indexOf(":null") < 0);

            field.input.text = data.valid;
            field.input.textEdited();
            compare(field.error, "");
            visualChild(editor, "scanSaveDraft").Accessible.pressAction();
            compare(spy.count, 1);
            var saved = scanLists.get(0);
            compare(String((data.entry ? saved.entries[0] : saved)[data.key]), data.valid);
            var json = JSON.stringify(saved);
            verify(json.indexOf(":null") < 0);
            verify(scanLists.update(0, JSON.parse(json)));
            editor.openFor(0);
            compare(visualChild(editor, "scanGainMode").currentIndex, 2);
            compare(visualChild(editor, "scanTuner_gainDb").text, "25");
            compare(visualChild(editor, data.field).text, data.valid);
            compare(scanLists.get(0).gainDb, 25);
        }

        // Design 4 (B4): an entry's gain is Inherit, Automatic or a set 1-49 dB,
        // stored as -1, 0 or the dB, from a choice like its Modulation.
        function test_entry_gain_modes_write_sentinels() {
            edit("scanListName", "Entry gain modes");
            screen.addFrequency("Simplex", "p25", "851.5");
            var mode = control("scanEntryGainMode");
            compare(mode.Accessible.name, "Entry gain");
            compare([mode.textAt(0), mode.textAt(1), mode.textAt(2)], ["Inherit", "Automatic", "Set"]);
            compare(mode.currentIndex, 0);
            verify(!control("scanEntryGain").visible);
            choose("scanEntryGainMode", 1);
            compare(screen.entries[0].gainDb, 0);
            verify(!control("scanEntryGain").visible);
            choose("scanEntryGainMode", 2);
            verify(control("scanEntryGain").visible);
            compare(control("scanEntryGain").error, "Enter a gain from 1 to 49 dB.");
            compare(screen.entries[0].gainDb, 0, "an empty Set keeps the last valid value");
            edit("scanEntryGain", "12");
            compare(control("scanEntryGain").error, "");
            compare(screen.entries[0].gainDb, 12);
            choose("scanEntryGainMode", 0);
            compare(screen.entries[0].gainDb, -1);
            choose("scanEntryGainMode", 2);
            compare(control("scanEntryGain").text, "12");
            compare(screen.entries[0].gainDb, 12);
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1);
            compare(scanLists.get(0).entries[0].gainDb, 12);
        }

        function test_entry_gain_refused_set_stays_set_data() {
            // Typed a key at a time, "50" passes through a valid 5.
            return [{tag: "empty", value: "", stored: 25}, {tag: "zero", value: "0", stored: 25},
                    {tag: "range", value: "50", stored: 5}];
        }

        // An emptied or refused Set stays Set with its error and holds Save,
        // while the entry keeps the last valid gain typed; before, an emptied
        // field turned the entry to inherit.
        function test_entry_gain_refused_set_stays_set(data) {
            verify(scanLists.add({
                name: "Entry gain kept", isDraft: true,
                entries: [{kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5", gainDb: 25}]
            }));
            var before = JSON.stringify(scanLists.get(0));
            screen.openFor(0);
            edit("scanEntryGain", data.value);
            compare(screen.entries[0].gainDb, data.stored, "a refused gain keeps the last valid one");
            compare(control("scanEntryGainMode").currentIndex, 2);
            verify(control("scanEntryGain").visible);
            compare(control("scanEntryGain").error, "Enter a gain from 1 to 49 dB.");
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 0);
            compare(JSON.stringify(scanLists.get(0)), before);
            screen.rebuildEntryRows();
            compare(control("scanEntryGainMode").currentIndex, 2);
            compare(control("scanEntryGain").text, data.value);
            verify(control("scanEntryGain").visible);
            verify(control("scanEntryGain").error.length > 0);
        }

        function test_entry_hidden_gain_error_never_blocks_save_data() {
            return [{tag: "inherit", index: 0, stored: -1}, {tag: "automatic", index: 1, stored: 0}];
        }

        // A refused Set left for Inherit or Automatic is hidden and holds nothing.
        function test_entry_hidden_gain_error_never_blocks_save(data) {
            edit("scanListName", "Hidden entry gain");
            screen.addFrequency("Simplex", "p25", "851.5");
            choose("scanEntryGainMode", 2);
            edit("scanEntryGain", "50");
            verify(control("scanEntryGain").error.length > 0);
            choose("scanEntryGainMode", data.index);
            verify(!control("scanEntryGain").visible);
            compare(control("scanEntryGain").error, "");
            compare(screen.entries[0].gainDb, data.stored);
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1, screen.validationText);
            compare(scanLists.get(0).entries[0].gainDb, data.stored);
            screen.openFor(0);
            compare(control("scanEntryGainMode").currentIndex, data.index);
            verify(!control("scanEntryGain").visible);
        }

        // Each entry's gain draft (choice, text, stored value) follows its entry
        // through a reorder, a refused Set included.
        function test_entry_gain_draft_survives_reorder() {
            edit("scanListName", "Retain entry gain");
            screen.addFrequency("First", "p25", "851.5");
            screen.addFrequency("Second", "dmr", "461");
            screen.addFrequency("Third", "nfm", "154.43");
            choose("scanEntryGainMode", 2, entryRow(0));
            edit("scanEntryGain", "50", entryRow(0));
            // One tap on Set, straight from Inherit (choose() steps through Automatic).
            control("scanEntryGainMode", entryRow(1)).activated(2);
            choose("scanEntryGainMode", 1, entryRow(2));
            screen.moveEntry(0, 1);
            screen.moveEntry(2, -1);
            compare(screen.entries.map(function (entry) {
                return entry.name;
            }), ["Second", "Third", "First"]);
            compare(screen.entries.map(function (entry) {
                return entry.gainDb;
            }), [-1, 0, 5]);
            compare(control("scanEntryGainMode", entryRow(0)).currentIndex, 2);
            compare(control("scanEntryGain", entryRow(0)).text, "");
            verify(control("scanEntryGain", entryRow(0)).error.length > 0);
            compare(control("scanEntryGainMode", entryRow(1)).currentIndex, 1);
            verify(!control("scanEntryGain", entryRow(1)).visible);
            compare(control("scanEntryGainMode", entryRow(2)).currentIndex, 2);
            compare(control("scanEntryGain", entryRow(2)).text, "50");
            verify(control("scanEntryGain", entryRow(2)).error.length > 0);
            screen.saveDraft();
            compare(closedSpy.count, 0);
            compare(scanLists.count, 0);
            choose("scanEntryGainMode", 0, entryRow(0));
            edit("scanEntryGain", "25", entryRow(2));
            screen.saveDraft();
            compare(closedSpy.count, 1, screen.validationText);
            compare(scanLists.get(0).entries.map(function (entry) {
                return entry.gainDb;
            }), [-1, 0, 25]);
        }

        // Removing an entry drops only its own gain draft: the others keep
        // their choice, text, error and stored value.
        function test_entry_gain_draft_survives_removal() {
            edit("scanListName", "Remove entry gain");
            screen.addFrequency("First", "p25", "851.5");
            screen.addFrequency("Second", "dmr", "461");
            screen.addFrequency("Third", "nfm", "154.43");
            choose("scanEntryGainMode", 2, entryRow(0));
            edit("scanEntryGain", "50", entryRow(0));
            choose("scanEntryGainMode", 1, entryRow(1));
            control("scanEntryGainMode", entryRow(2)).activated(2);
            control("scanEntryRemove", entryRow(1)).Accessible.pressAction();
            compare(screen.entries.map(function (entry) {
                return entry.name;
            }), ["First", "Third"]);
            compare(screen.entries.map(function (entry) {
                return entry.gainDb;
            }), [5, -1]);
            compare(control("scanEntryGainMode", entryRow(0)).currentIndex, 2);
            compare(control("scanEntryGain", entryRow(0)).text, "50");
            verify(control("scanEntryGain", entryRow(0)).error.length > 0);
            compare(control("scanEntryGainMode", entryRow(1)).currentIndex, 2);
            compare(control("scanEntryGain", entryRow(1)).text, "");
            verify(control("scanEntryGain", entryRow(1)).error.length > 0);
            compare(Object.keys(screen.entryInputText).length, 2);
        }

        // RTL gain means nothing on an Airspy list: the entry's gain hides with
        // the list's, a refused Set behind it never holds Save, and the stored
        // gain is left as it was.
        function test_entry_gain_hidden_on_airspy() {
            verify(scanLists.add({
                name: "Airspy entry gain", isDraft: true,
                entries: [{kind: "freq", name: "Simplex", protocol: "p25", freqMhz: "851.5", gainDb: 25}]
            }));
            screen.openFor(0);
            edit("scanEntryGain", "");
            verify(control("scanEntryGain").error.length > 0);
            control("scanSource_airspy").clicked();
            compare(screen.draft.sourceType, "airspy");
            verify(screen.validateEntrySettings(), "a hidden refused Set holds nothing: " + screen.validationText);
            verify(!control("scanEntryGainMode").visible, "no entry gain on an Airspy list");
            verify(!control("scanEntryGainHint").visible);
            verify(!control("scanEntryGain").visible);
            compare(control("scanEntryGain").error, "");
            screen.addFrequency("Second", "dmr", "461");
            verify(!control("scanEntryGainMode", entryRow(1)).visible);
            verify(!control("scanEntryGainHint", entryRow(1)).visible);
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1, screen.validationText);
            compare(scanLists.get(0).entries.map(function (entry) {
                return entry.gainDb;
            }), [25, -1]);
            screen.openFor(0);
            control("scanSource_usb").clicked();
            verify(control("scanEntryGainMode").visible);
            compare(control("scanEntryGainMode").currentIndex, 2);
            compare(control("scanEntryGain").text, "25");
        }

        // B4: Inherit says where the gain comes from, by the entry's kind.
        function test_entry_gain_hint_by_kind() {
            var savedRow = savedSystems.count;
            verify(savedSystems.add({name: "Hint system", sourceType: "usb", freqMhz: "851.5", decodeFlag: "-fp"}));
            try {
                edit("scanListName", "Entry gain hints");
                choose("scanSystemPicker", savedRow);
                control("scanAddSystem").Accessible.pressAction();
                screen.addFrequency("Simplex", "p25", "851.5");
                var systemHint = control("scanEntryGainHint", entryRow(0));
                var freqHint = control("scanEntryGainHint", entryRow(1));
                compare(systemHint.text, "Uses the saved system's gain, else the list's");
                compare(freqHint.text, "Uses the list's gain");
                verify(systemHint.visible && freqHint.visible);
                compare(systemHint.Accessible.name, systemHint.text);
                compare(freqHint.Accessible.name, freqHint.text);
                for (var index of [1, 2]) {
                    choose("scanEntryGainMode", index, entryRow(1));
                    verify(!freqHint.visible, "hidden outside Inherit");
                    compare(freqHint.Accessible.name, "");
                }
                verify(systemHint.visible);
            } finally {
                savedSystems.remove(savedRow);
            }
        }

        function test_add_frequency_rejects_localized_input() {
            var editor = createTemporaryObject(numericEditor, screen.parent);
            editor.openFor(-1);
            var field = visualChild(editor, "scanAddFrequency");
            var add = visualChild(editor, "scanAddFrequencyButton");
            for (var value of ["٢٥", "1,024", "0,025", "1,000", "NaN", "Infinity"]) {
                field.input.text = value;
                field.input.textEdited();
                verify(field.error.length > 0);
                verify(!add.enabled);
                compare(editor.entries.length, 0);
            }
            field.input.text = "851.5";
            field.input.textEdited();
            compare(field.error, "");
            verify(add.enabled);
            add.Accessible.pressAction();
            compare(editor.entries[0].freqMhz, "851.5");
        }

        function test_list_inheritance_round_trip_data() {
            return [
                {tag: "inherited", gainMode: 0, gain: "", ppmMode: 0, ppm: "", bwMode: 0, bw: "", bias: 0,
                 dwell: "", hold: "", expectedGain: -1, expectedPpm: "", expectedBw: -1, expectedBias: -1},
                {tag: "automatic-zero-ppm", gainMode: 1, gain: "", ppmMode: 1, ppm: "0", bwMode: 1, bw: "24", bias: 1,
                 dwell: "1500", hold: "3000", expectedGain: 0, expectedPpm: "0", expectedBw: 24, expectedBias: 1},
                {tag: "explicit-negative-ppm", gainMode: 2, gain: "23", ppmMode: 1, ppm: "-1", bwMode: 1, bw: "48", bias: 2,
                 dwell: "2000", hold: "4000", expectedGain: 23, expectedPpm: "-1", expectedBw: 48, expectedBias: 0}
            ];
        }

        function test_list_inheritance_round_trip(data) {
            edit("scanListName", "Sentinels");
            control("scanAdvancedToggle").Accessible.pressAction();
            // Populate explicit values first, then change inheritance states. App
            // values are hints only and must never replace the saved sentinels.
            control("scanGainMode").selected(2);
            edit("scanTuner_gainDb", "19");
            control("scanPpmMode").selected(1);
            edit("scanTuner_ppm", "12");
            chooseWidth("16 kHz");
            control("scanGainMode").selected(data.gainMode);
            if (data.gainMode === 2) edit("scanTuner_gainDb", data.gain);
            control("scanPpmMode").selected(data.ppmMode);
            if (data.ppmMode === 1) edit("scanTuner_ppm", data.ppm);
            chooseWidth(data.bwMode === 1 ? data.bw + " kHz" : "App default");
            control("scanBiasTee").selected(data.bias);
            edit("scanTuner_defaultDwellMs", "100");
            edit("scanTuner_defaultHoldMs", "200");
            edit("scanTuner_defaultDwellMs", data.dwell);
            edit("scanTuner_defaultHoldMs", data.hold);
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1);
            var saved = scanLists.get(0);
            verify(saved.isDraft);
            compare(saved.gainDb, data.expectedGain);
            compare(saved.ppm, data.expectedPpm);
            compare(saved.bandwidthKhz, data.expectedBw);
            compare(saved.biasTee, data.expectedBias);
            compare(saved.defaultDwellMs, Number(data.dwell));
            compare(saved.defaultHoldMs, Number(data.hold));
            screen.openFor(0);
            compare(control("scanGainMode").currentIndex, data.gainMode);
            compare(control("scanPpmMode").currentIndex, data.ppmMode);
            compare(control("scanTuner_bandwidthKhz").displayText, data.bwMode === 1 ? data.bw + " kHz" : "App default");
            compare(control("scanBiasTee").currentIndex, data.bias);
            compare(control("scanTuner_defaultDwellMs").text, data.dwell);
            compare(control("scanTuner_defaultHoldMs").text, data.hold);
        }

        function test_entry_inheritance_round_trip_data() {
            return [
                {tag: "inherit", gainMode: 0, gain: "", dwell: "", hold: "", modulation: 0, expectedGain: -1, expectedModulation: ""},
                {tag: "automatic", gainMode: 1, gain: "", dwell: "100", hold: "200", modulation: 1, expectedGain: 0, expectedModulation: "c4fm"},
                {tag: "simulcast", gainMode: 2, gain: "30", dwell: "300", hold: "400", modulation: 2, expectedGain: 30, expectedModulation: "cqpsk"},
                {tag: "gfsk", gainMode: 2, gain: "12", dwell: "500", hold: "600", modulation: 3, expectedGain: 12, expectedModulation: "gfsk"}
            ];
        }

        function test_entry_inheritance_round_trip(data) {
            edit("scanListName", "Entry defaults");
            screen.addFrequency("Simplex", "p25", "851.5");
            choose("scanEntryGainMode", 2);
            edit("scanEntryGain", "20");
            edit("scanEntryDwell", "1000");
            edit("scanEntryHold", "2000");
            choose("scanEntryGainMode", data.gainMode);
            if (data.gainMode === 2)
                edit("scanEntryGain", data.gain);
            edit("scanEntryDwell", data.dwell);
            edit("scanEntryHold", data.hold);
            choose("scanEntryModulation", data.modulation);
            control("scanSaveDraft").Accessible.pressAction();
            var entry = scanLists.get(0).entries[0];
            compare(entry.gainDb, data.expectedGain);
            compare(entry.dwellMs, Number(data.dwell));
            compare(entry.holdMs, Number(data.hold));
            compare(entry.modulation, data.expectedModulation);
            screen.openFor(0);
            compare(control("scanEntryGainMode").currentIndex, data.gainMode);
            compare(control("scanEntryGain").visible, data.gainMode === 2);
            compare(control("scanEntryGain").text, data.gain);
            compare(control("scanEntryDwell").text, data.dwell);
            compare(control("scanEntryHold").text, data.hold);
            compare(control("scanEntryModulation").currentIndex, data.modulation);
        }

        // Issue #890: the picker order is P25, DMR, NXDN96, NXDN48, dPMR, D-STAR, YSF, M17, TETRA
        // DMO, then the analog modes, from the C++ catalog the target generator reads.
        readonly property var protocolNames: ["P25", "DMR", "NXDN96", "NXDN48", "dPMR", "D-STAR", "YSF (C4FM)", "M17", "TETRA DMO", "NFM (analog)", "AM (analog)"]
        readonly property var protocolIds: ["p25", "dmr", "nxdn", "nxdn48", "dpmr", "dstar", "ysf", "m17", "tetra_dmo", "nfm", "am"]

        function test_human_protocol_labels_map_to_ids() {
            edit("scanListName", "Protocols");
            var names = protocolNames;
            var ids = protocolIds;
            compare(control("scanAddProtocol").count, ids.length);
            for (var i = 0; i < ids.length; ++i) {
                var picker = control("scanAddProtocol");
                compare(picker.textAt(i), names[i]);
                choose("scanAddProtocol", i);
                edit("scanAddFrequencyName", names[i]);
                edit("scanAddFrequency", "851.5");
                control("scanAddFrequencyButton").Accessible.pressAction();
                compare(screen.entries[i].protocol, ids[i]);
            }
            for (var j = 0; j < ids.length; ++j) {
                compare(control("scanEntryProtocol").textAt(j), names[j]);
                choose("scanEntryProtocol", j);
                compare(screen.entries[0].protocol, ids[j]);
            }
            screen.saveDraft();
            compare(scanLists.get(0).entries[0].protocol, "am");
        }

        // Issue #526: an nfm or am entry, frequency or saved analog system, holds on carrier and
        // has no digital modulation, keys or talkgroups: the modulation and decryption choices are
        // hidden for it and come back for a digital protocol. The hidden values are kept, not
        // written into the targets the list builds.
        function test_analog_entries_hide_modulation_and_decryption() {
            var savedRow = savedSystems.count;
            verify(savedSystems.add({name: "Tower AM", sourceType: "usb", freqMhz: "118.3", decodeFlag: "-fM"}));
            try {
                edit("scanListName", "Analog");
                screen.addFrequency("Fire", "p25", "154.43");
                choose("scanEntryModulation", 3);
                compare(screen.entries[0].modulation, "gfsk");
                verify(control("scanEntryModulation").visible && control("scanEntryDecryptionScope").visible);
                for (var analog of ["nfm", "am"]) {
                    choose("scanEntryProtocol", protocolIds.indexOf(analog));
                    compare(screen.entries[0].protocol, analog);
                    verify(!control("scanEntryModulation").visible, analog);
                    verify(!control("scanEntryDecryptionScope").visible, analog);
                    verify(!control("scanEntryDecryptionProfile").visible, analog);
                }
                choose("scanEntryProtocol", 0);
                verify(control("scanEntryModulation").visible && control("scanEntryDecryptionScope").visible);
                compare(control("scanEntryModulation").currentIndex, 3);
                choose("scanEntryProtocol", protocolIds.indexOf("am"));
                screen.removeEntry(0);
                choose("scanSystemPicker", savedRow);
                control("scanAddSystem").Accessible.pressAction();
                verify(!control("scanEntryModulation").visible && !control("scanEntryDecryptionScope").visible);
                screen.addFrequency("Guard", "am", "121.5");
                verify(screen.validate(), screen.validationText);
                verify(screen.validationText.indexOf("2 targets ready.") === 0, screen.validationText);
            } finally {
                savedSystems.remove(savedRow);
            }
        }

        // Issue #890: each protocol shows only the choices its row takes. dPMR, D-STAR, YSF, M17 and
        // TETRA DMO run their own modulation; YSF, D-STAR and TETRA DMO decrypt nothing; M17 runs the
        // session's keys and says so; dPMR keeps the decryption choice for its scrambler key. Hidden
        // values are kept, not written. A saved TETRA system's entry is TETRA DMO.
        function test_simplex_entries_follow_the_catalog() {
            var savedRow = savedSystems.count;
            verify(savedSystems.add({name: "DMO site", sourceType: "usb", freqMhz: "430.5", decodeFlag: "-fT"}));
            try {
                edit("scanListName", "Simplex");
                screen.addFrequency("Net", "p25", "430.1");
                choose("scanEntryModulation", 3);
                const rows = {
                    "dpmr": {modulation: false, decryption: true, session: false},
                    "dstar": {modulation: false, decryption: false, session: false},
                    "ysf": {modulation: false, decryption: false, session: false},
                    "m17": {modulation: false, decryption: false, session: true},
                    "tetra_dmo": {modulation: false, decryption: false, session: false},
                    "p25": {modulation: true, decryption: true, session: false},
                    "nxdn48": {modulation: true, decryption: true, session: false}
                };
                for (var id in rows) {
                    choose("scanEntryProtocol", protocolIds.indexOf(id));
                    compare(screen.entries[0].protocol, id);
                    compare(control("scanEntryModulation").visible, rows[id].modulation, id);
                    compare(control("scanEntryDecryptionScope").visible, rows[id].decryption, id);
                    compare(control("scanEntrySessionKeys").visible, rows[id].session, id);
                }
                choose("scanEntryProtocol", protocolIds.indexOf("m17"));
                compare(control("scanEntrySessionKeys").text, "M17 entries use the session's keys. Set them in the app's decoder options.");
                // The hidden modulation is kept for a protocol that has one.
                choose("scanEntryProtocol", 0);
                compare(control("scanEntryModulation").currentIndex, 3);
                compare(screen.entryLabel(screen.entries[0]), "Net · 430.1 MHz");
                screen.removeEntry(0);
                choose("scanSystemPicker", savedRow);
                control("scanAddSystem").Accessible.pressAction();
                verify(!control("scanEntryModulation").visible && !control("scanEntryDecryptionScope").visible);
                verify(!control("scanEntrySessionKeys").visible);
            } finally {
                savedSystems.remove(savedRow);
            }
        }

        // Issue #890 (D3): a TETRA DMO target runs the list at 72 kHz. App default says so; an
        // explicit bandwidth TETRA cannot decode at is named as the problem, with its fix, beside the
        // choice, and validation refuses it; switching the target off (it leaves the CSV) clears both.
        function test_tetra_rate_notice() {
            edit("scanListName", "DMO");
            screen.addFrequency("Direct", "p25", "430.5");
            var note = control("scanBandwidthNote");
            // The tuner settings sit under Advanced, which may be closed: the notes are read by their text.
            var rate = control("scanTetraRateNote");
            verify(!screen.tetraTargets && note.text.indexOf("TETRA") < 0 && rate.text.length === 0);
            choose("scanEntryProtocol", protocolIds.indexOf("tetra_dmo"));
            verify(screen.tetraTargets);
            compare(note.text, "App default · 72 kHz, which the TETRA DMO targets need");
            verify(rate.text.length === 0);
            chooseWidth("48 kHz");
            verify(rate.text.length > 0);
            // The start's own refusal, word for word.
            compare(rate.text, "This scan has TETRA DMO targets, which decode only at a bandwidth of 72 kHz. Set this list's bandwidth to 72 kHz or App default, or remove the TETRA DMO targets.");
            verify(!screen.validate());
            verify(screen.validationText.indexOf("decode only at a bandwidth of 72 kHz") >= 0, screen.validationText);
            chooseWidth("72 kHz");
            verify(rate.text.length === 0);
            chooseWidth("48 kHz");
            control("scanEntryEnabled").toggle();
            control("scanEntryEnabled").toggled();
            compare(screen.entries[0].enabled, false);
            verify(!screen.tetraTargets && rate.text.length === 0);
        }

        function test_save_empty_name_stays_open_data() {
            return [{tag: "save", button: "scanSave", entry: true},
                    {tag: "empty-list", button: "scanSave", entry: false},
                    {tag: "draft", button: "scanSaveDraft", entry: true}];
        }

        function test_save_empty_name_stays_open(data) {
            if (data.entry)
                screen.addFrequency("Simplex", "p25", "851.5");
            control(data.button).Accessible.pressAction();
            compare(closedSpy.count, 0);
            compare(scanLists.count, 0);
            compare(screen.validationText, "Name this scan list.");
            compare(control("scanListName").error, "Name this scan list.");
            verify(fieldErrorMessage(control("scanListName")).visible);
            verify(!control("scanValidation").visible);
        }

        function test_modes_preserved_until_selected_mode_is_saved_data() {
            return [{tag: "manual", mode: 0}, {tag: "csv", mode: 1}];
        }

        function test_modes_preserved_until_selected_mode_is_saved(data) {
            var fixture = testContext.writeFixtureCsv("both-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\nCSV ID,p25-conventional,851500000,,,,,\n");
            var result = testContext.importNow(fixture, "trunkTargets");
            verify(result.ok, result.detail);
            try {
                edit("scanListName", "Both modes");
                screen.addFrequency("Manual", "dmr", "461");
                screen.selectTargets(result.path);
                compare(screen.entries.length, 1);
                var modes = control("scanTargetMode");
                modes.selected(0);
                compare(screen.entries[0].name, "Manual");
                modes.selected(1);
                compare(screen.draft.targetsCsvPath, result.path);
                compare(screen.targetRows.length, 1);
                modes.selected(data.mode);
                screen.save();
                compare(closedSpy.count, 1);
                var saved = scanLists.get(0);
                compare(saved.targetSource, data.mode ? "csv" : "entries");
                compare(saved.entries.length, data.mode ? 0 : 1);
                compare(saved.targetsCsvPath, data.mode ? result.path : "");
            } finally {
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        function test_narrow_themes_and_keyboard_reveal_data() {
            return [{tag: "light", appearance: 1}, {tag: "dark", appearance: 2}];
        }

        function test_narrow_themes_and_keyboard_reveal(data) {
            testContext.setPrefs("appearance", data.appearance);
            compare(screen.width, 360);
            control("scanAdvancedToggle").Accessible.pressAction();
            var field = control("scanTuner_defaultHoldMs");
            field.input.forceActiveFocus();
            decoderHost.keyboardTop = 420;
            var scroll = control("scanListScroll");
            tryVerify(function() {
                var point = field.mapToItem(screen, 0, 0);
                return point.y >= scroll.y && point.y + field.height <= 420;
            });
            for (var name of ["scanTargetMode", "scanGainMode", "scanBiasTee", "scanSave", "scanSaveDraft", "validateScanDraft"]) {
                var item = control(name);
                var pos = item.mapToItem(screen, 0, 0);
                verify(pos.x >= 0 && pos.x + item.width <= 360, name);
            }
        }

        function test_app_default_hints_do_not_change_the_draft() {
            control("scanAdvancedToggle").Accessible.pressAction();
            testContext.setPrefs("gainDb", 37);
            testContext.setPrefs("ppm", -7);
            testContext.setPrefs("bandwidthKhz", 24);
            testContext.setPrefs("biasTee", true);
            try {
                for (var label of ["App default · 37 dB", "App default · -7 ppm", "App default · 24 kHz", "App default · On"])
                    verify(visualChild(screen, function(item) { return item.text === label; }) !== null, label);
                edit("scanListName", "Inherited");
                screen.saveDraft();
                var saved = scanLists.get(0);
                compare(saved.gainDb, -1);
                compare(saved.ppm, "");
                compare(saved.bandwidthKhz, -1);
                compare(saved.biasTee, -1);
            } finally {
                testContext.setPrefs("gainDb", 30);
                testContext.setPrefs("ppm", 0);
                testContext.setPrefs("bandwidthKhz", 48);
                testContext.setPrefs("biasTee", false);
            }
        }

        function test_saved_system_entry_actions_and_scope() {
            var savedRow = savedSystems.count;
            verify(savedSystems.add({name: "Local system", sourceType: "usb", freqMhz: "851.5", decodeFlag: "-fp"}));
            try {
                edit("scanListName", "System actions");
                choose("scanSystemPicker", savedRow);
                control("scanAddSystem").Accessible.pressAction();
                compare(screen.entries[0].systemUid, savedSystems.get(savedRow).uid);
                verify(!control("scanFrequencyName").visible);
                control("scanEntryEnabled").toggle();
                control("scanEntryEnabled").toggled();
                compare(screen.entries[0].enabled, false);
                choose("scanEntryDecryptionScope", 1);
                verify(control("scanEntryDecryptionProfile").visible);
                choose("scanEntryDecryptionScope", 2);
                compare(screen.entries[0].decryptionMode, "none");
                screen.addFrequency("Second", "dmr", "461");
                verify(!control("scanEntryUp").enabled);
                control("scanEntryDown").Accessible.pressAction();
                compare(screen.entries[0].name, "Second");
                control("scanEntryRemove").Accessible.pressAction();
                compare(screen.entries.length, 1);
                screen.saveDraft();
                var entry = scanLists.get(0).entries[0];
                compare(entry.decryptionMode, "none");
                compare(entry.enabled, false);
                compare(entry.gainDb, -1);
            } finally {
                savedSystems.remove(savedRow);
            }
        }

        function test_tuner_sources_and_network_errors() {
            edit("scanListName", "Network");
            screen.addFrequency("Simplex", "p25", "851.5");
            control("scanSource_rtltcp").Accessible.pressAction();
            compare(screen.draft.sourceType, "rtltcp");
            verify(control("scanHost").visible);
            compare(control("scanHost").error, "");
            compare(control("scanHost").text, "192.168.1.10");
            edit("scanHost", "bad host");
            edit("scanPort", "0");
            verify(control("scanHost").error.length > 0);
            verify(control("scanPort").error.length > 0);
            screen.save();
            compare(closedSpy.count, 0);
            compare(scanLists.count, 0);
            edit("scanHost", "127.0.0.1");
            edit("scanPort", "1234");
            control("scanSource_usb").Accessible.pressAction();
            control("scanSource_rtltcp").Accessible.pressAction();
            compare(control("scanHost").text, "127.0.0.1");
            compare(control("scanHost").error, "");
            compare(control("scanPort").error, "");
            screen.save();
            compare(closedSpy.count, 1);
            compare(scanLists.get(0).host, "127.0.0.1");
            compare(scanLists.get(0).port, 1234);
        }

        function test_failed_save_keeps_message_in_view_data() {
            var rows = [];
            for (var keyboard of [false, true]) {
                for (var override of [false, true]) {
                    for (var button of ["scanSave", "scanSaveDraft"]) {
                        rows.push({tag: button + (override ? "-gain" : "-name") + (keyboard ? "-keyboard" : "-no-keyboard"),
                            button: button, override: override, keyboard: keyboard});
                    }
                }
            }
            return rows;
        }

        function renderEditor() {
            screen.Window.window.update();
            verify(waitForRendering(screen));
        }

        function waitForEditorLayout() {
            // Render the newly visible items before reading their Column positions,
            // and wait for the disclosure's final geometry rather than a timer.
            renderEditor();
            var body = control("scanAdvancedBody");
            var header = control("scanAdvancedToggle");
            var height = header.height + (screen.advancedOpen ? body.height + Ui.Theme.cardPadding : 0);
            tryCompare(body.parent, "height", height);
            renderEditor();
            compare(body.parent.height, height);
        }

        function prepareFailedValidation(data) {
            screen.addFrequency("Simplex", "p25", "851.5");
            waitForEditorLayout();
            if (data.override) {
                edit("scanListName", "Incomplete gain");
                control("scanAdvancedToggle").Accessible.pressAction();
                control("scanGainMode").selected(2);
                waitForEditorLayout();
                control("scanAdvancedToggle").Accessible.pressAction();
            }
            control("scanListName").input.forceActiveFocus();
            decoderHost.keyboardTop = data.keyboard ? 420 : -1;
            waitForEditorLayout();
            verify(!screen.advancedOpen);
        }

        function insideVisibleArea(item) {
            var scroll = control("scanListScroll");
            var visibleHeight = Math.min(scroll.height, Ui.Theme.keyboardTop(scroll));
            var pos = item.mapToItem(scroll.contentItem, 0, 0);
            return item.visible && pos.y >= scroll.contentY && pos.y < scroll.contentY + visibleHeight
                && pos.y + item.height <= scroll.contentY + visibleHeight;
        }

        function verifyFailedValidation(data) {
            compare(closedSpy.count, 0);
            compare(scanLists.count, 0);
            compare(screen.advancedOpen, data.override);
            var field = control(data.override ? "scanTuner_gainDb" : "scanListName");
            compare(field.error, data.override ? "Enter a gain from 1 to 49 dB." : "Name this scan list.");
            var message = fieldErrorMessage(field);
            compare(field.border.color, Ui.Theme.alert);
            verify(!control("scanValidation").visible);
            waitForEditorLayout();
            tryVerify(function() { return insideVisibleArea(message); }, 5000, "Settled validation message is visible");
            tryVerify(function() { return insideVisibleArea(field); }, 5000, "Invalid field is visible with the message");
            renderEditor();
            verify(insideVisibleArea(message));
            verify(insideVisibleArea(field));
            verifyMessagePainted(message, field.color);
        }

        function fieldErrorMessage(field) {
            var message = visualChild(field, function(item) { return item.text === field.error; });
            verify(message !== null, "Field must contain its error message");
            return message;
        }

        function scrollEditorToBottom() {
            // A geometry change queues Qt.callLater(screen.revealFocus), which scrolls back to the
            // focused name field. Let a queued reveal run first: run after the scroll, it takes
            // the Save buttons off screen and the click lands on nothing (seen on a busy host).
            wait(0);
            var scroll = control("scanListScroll");
            var bottom = scroll.contentHeight - scroll.height;
            scroll.contentY = bottom;
            renderEditor();
            fuzzyCompare(scroll.contentY, bottom, 0.5, "The editor stays scrolled to its Save buttons");
        }

        function test_failed_save_keeps_message_in_view(data) {
            prepareFailedValidation(data);
            scrollEditorToBottom();
            var save = control(data.button);
            mouseClick(save, save.width / 2, save.height / 2);
            verifyFailedValidation(data);
        }

        function verifyMessagePainted(message, background) {
            verify(message.contentWidth > 0 && message.implicitHeight > 0);
            for (var ancestor = message; ancestor; ancestor = ancestor.parent) {
                verify(ancestor.visible && ancestor.opacity > 0, "Validation ancestor must be visible: " + ancestor);
            }
            // Grab the screen so clipping, occlusion and the actual background are
            // included. Only inspect the text rectangle, excluding the field border.
            var image = grabImage(screen);
            var pos = message.mapToItem(screen, 0, 0);
            var scaleX = image.width / screen.width;
            var scaleY = image.height / screen.height;
            verify(pos.x >= 0 && pos.y >= 0 && pos.x + message.width <= screen.width
                && pos.y + message.height <= screen.height, "Paint sample must be inside the screen");
            var painted = 0;
            for (var y = Math.ceil(pos.y * scaleY); y < Math.floor((pos.y + message.height) * scaleY); ++y) {
                for (var x = Math.ceil(pos.x * scaleX); x < Math.floor((pos.x + message.width) * scaleX); ++x) {
                    var pixel = image.pixel(x, y);
                    if (Math.abs(pixel.r - background.r) + Math.abs(pixel.g - background.g)
                            + Math.abs(pixel.b - background.b) > 0.1)
                        ++painted;
                }
            }
            verify(painted > 20, "Validation must paint glyphs; found " + painted + " contrasting pixels");
        }

        function test_failed_save_paints_name_error_data() {
            return [{tag: "light", appearance: 1, keyboard: false},
                    {tag: "light-keyboard", appearance: 1, keyboard: true},
                    {tag: "dark", appearance: 2, keyboard: false},
                    {tag: "dark-keyboard", appearance: 2, keyboard: true}];
        }

        function test_failed_save_paints_name_error(data) {
            testContext.setPrefs("appearance", data.appearance);
            data.override = false;
            prepareFailedValidation(data);
            scrollEditorToBottom();
            var save = control("scanSave");
            mouseClick(save, save.width / 2, save.height / 2);
            verifyFailedValidation(data);
            var field = control("scanListName");
            edit("scanListName", "Local");
            compare(field.error, "");
            compare(screen.validationText, "");
            compare(field.border.color, Ui.Theme.cyan);
            screen.openFor(-1);
            compare(field.error, "");
            compare(field.text, "");
        }

        function test_repeated_validation_reveals_message_data() {
            return [{tag: "name", override: false, keyboard: false},
                    {tag: "name-keyboard", override: false, keyboard: true},
                    {tag: "gain", override: true, keyboard: false},
                    {tag: "gain-keyboard", override: true, keyboard: true}];
        }

        function test_non_field_validation_paints_in_footer() {
            control("scanSave").Accessible.pressAction();
            compare(control("scanListName").error, "Name this scan list.");
            edit("scanListName", "No entries");
            control("scanSave").Accessible.pressAction();
            compare(closedSpy.count, 0);
            compare(scanLists.count, 0);
            compare(control("scanListName").error, "");
            compare(screen.validationField, null);
            var message = control("scanValidation");
            verify(message.text.length > 0);
            waitForEditorLayout();
            tryVerify(function() { return insideVisibleArea(message); });
            renderEditor();
            verify(insideVisibleArea(message));
            verifyMessagePainted(message, Ui.Theme.bg);
        }

        function test_repeated_validation_reveals_message(data) {
            prepareFailedValidation(data);
            for (var i = 0; i < 2; ++i) {
                scrollEditorToBottom();
                // Out of view before validating, so the reveal below is validation's own.
                var field = control(data.override ? "scanTuner_gainDb" : "scanListName");
                verify(!insideVisibleArea(field), "The invalid field starts out of view");
                control("validateScanDraft").Accessible.pressAction();
                verifyFailedValidation(data);
            }
        }

        function test_explicit_values_survive_inheritance_toggle() {
            edit("scanListName", "Remember overrides");
            control("scanAdvancedToggle").Accessible.pressAction();
            var fields = [
                {mode: "scanGainMode", set: 2, field: "scanTuner_gainDb", value: "23", key: "gainDb", inherited: -1},
                {mode: "scanPpmMode", set: 1, field: "scanTuner_ppm", value: "-1", key: "ppm", inherited: ""}
            ];
            for (var field of fields) {
                control(field.mode).selected(field.set);
                edit(field.field, field.value);
                control(field.mode).selected(0);
                compare(screen.draft[field.key], field.inherited);
                verify(!control(field.field).visible);
                control(field.mode).selected(field.set);
                compare(control(field.field).text, field.value);
                compare(String(screen.draft[field.key]), field.value);
            }
            // The bandwidth is a choice: App default and back is a pick each way.
            chooseWidth("24 kHz");
            chooseWidth("App default");
            compare(screen.draft.bandwidthKhz, -1);
            chooseWidth("24 kHz");
            compare(screen.draft.bandwidthKhz, 24);
            screen.saveDraft();
            screen.openFor(-1);
            compare(control("scanListName").text, "");
            compare(control("scanTuner_gainDb").text, "");
            compare(control("scanTuner_ppm").text, "");
            compare(control("scanTuner_bandwidthKhz").displayText, "App default");
            screen.openFor(0);
            compare(control("scanTuner_bandwidthKhz").displayText, "24 kHz");
            compare(control("scanListName").text, "Remember overrides");
            for (var savedField of fields) {
                compare(control(savedField.mode).currentIndex, savedField.set);
                compare(control(savedField.field).text, savedField.value);
            }
        }

        // Switching to an Airspy hides the RTL gain: a field being typed in gives up the focus, and later keys
        // change nothing.
        function test_airspy_source_takes_the_focus_from_the_gain_field() {
            control("scanAdvancedToggle").Accessible.pressAction();
            control("scanGainMode").selected(2);
            edit("scanTuner_gainDb", "23");
            var field = control("scanTuner_gainDb");
            verify(field.input.activeFocus);
            screen.draft = Object.assign({}, screen.draft, {sourceType: "airspy", airspy: {gain_mode: "sensitivity", sensitivity_gain: 9}});
            verify(!field.visible);
            keyClick("4");
            compare(field.text, "23", "a key after the switch reached nothing");
            // The field's own release hands the keyboard on once the switch has settled (issue #902).
            tryVerify(function () { return !field.input.activeFocus; }, 1000, "the hidden gain field gave up the focus");
            compare(screen.gainText, "23");
            compare(screen.draft.gainDb, 23);
        }

        function test_inherited_automatic_gain_hint() {
            testContext.setPrefs("gainDb", 0);
            try {
                control("scanAdvancedToggle").Accessible.pressAction();
                verify(visualChild(screen, function (item) {
                    return item.visible && item.text === "App default · Automatic";
                }) !== null);
                edit("scanListName", "Automatic app gain");
                screen.saveDraft();
                compare(scanLists.get(0).gainDb, -1);
            } finally {
                testContext.setPrefs("gainDb", 30);
            }
        }

        function test_voice_and_optional_files_round_trip_data() {
            return [{tag: "files", selected: true}, {tag: "none", selected: false}];
        }

        function test_voice_and_optional_files_round_trip(data) {
            var fixtures = [
                {key: "groupCsvPath", type: "group", csv: "id,mode,name\n1001,A,Dispatch\n"},
                {key: "srcCsvPath", type: "src", csv: "id,name\n1234,Portable\n"}
            ];
            var paths = [];
            try {
                edit("scanListName", "Optional files");
                control("scanAdvancedToggle").Accessible.pressAction();
                for (var fixture of fixtures) {
                    var source = testContext.writeFixtureCsv("scan-" + fixture.type + ".csv", fixture.csv);
                    var result = testContext.importNow(source, fixture.type);
                    verify(result.ok, result.detail);
                    paths.push(result.path);
                    var picker = control("scanFile_" + fixture.key);
                    compare(picker.textAt(0), "None");
                    var index = picker.model.findIndex(function (file) { return file.path === result.path; });
                    verify(index > 0);
                    choose(picker.objectName, index);
                    if (!data.selected)
                        choose(picker.objectName, 0);
                }
                var voice = control("scanVoiceOnly");
                voice.forceActiveFocus();
                keyClick(Qt.Key_Space);
                screen.saveDraft();
                var saved = scanLists.get(0);
                verify(saved.voiceOnly);
                compare(saved.groupCsvPath, data.selected ? paths[0] : "");
                compare(saved.srcCsvPath, data.selected ? paths[1] : "");
            } finally {
                for (var path of paths)
                    importedFiles.remove(importedFiles.rowForPath(path));
            }
        }

        // Issue #834: the session-wide Skip silent channels switch, its help read through it, and saved with the list.
        readonly property string skipSilentHelpText: "Moves on early when a quick signal check finds a conventional channel quiet. Weak or very short transmissions can be missed. Trunked systems, open squelch and holds keep normal timing, and so do receivers that can't measure the channel."

        function skipSilentHelp() {
            var help = visualChild(screen, function (item) {
                return item.text === skipSilentHelpText;
            });
            verify(help !== null, "skip-silent help");
            return help;
        }

        function test_skip_silent_switch_round_trip() {
            edit("scanListName", "Quiet skip");
            control("scanAdvancedToggle").Accessible.pressAction();
            var box = control("scanSkipSilent");
            compare(box.text, "Skip silent channels");
            verify(box.visible && !box.checked);
            verify(!screen.draft.skipSilent);
            compare(box.Accessible.description, skipSilentHelpText);
            var help = skipSilentHelp();
            verify(help.visible);
            verify(help.Accessible.ignored, "the help is read through the switch, not as a second stop");
            // The control's own click; test_skip_silent_pointer_click presses it once the Advanced panel is open.
            box.click();
            verify(box.checked);
            compare(screen.draft.skipSilent, true);
            box.forceActiveFocus();
            keyClick(Qt.Key_Space);
            verify(!box.checked);
            compare(screen.draft.skipSilent, false);
            keyClick(Qt.Key_Space);
            compare(screen.draft.skipSilent, true);
            screen.saveDraft();
            compare(scanLists.get(0).skipSilent, true);
            compare(scanLists.get(0).voiceOnly, false);
            // On and off again is no change to discard, in a new list and a saved one.
            for (var row of [-1, 0]) {
                screen.openFor(row);
                control("scanAdvancedToggle").Accessible.pressAction();
                var again = control("scanSkipSilent");
                compare(again.checked, row === 0);
                var before = screen.fingerprint();
                again.forceActiveFocus();
                keyClick(Qt.Key_Space);
                verify(screen.fingerprint() !== before);
                keyClick(Qt.Key_Space);
                compare(screen.fingerprint(), before);
            }
        }

        // Whether a press at the middle of @p item reaches it: inside every clipping ancestor (the Advanced panel clips
        // while its height animates open, the scroll view clips to its viewport), at the same place as at the last ask.
        // Callers first wait for the editor's final layout (waitForEditorLayout()): while the Advanced panel grows, the
        // rows below it (Save) are placed only on the next frame and still lie over its lower part, and the item can be
        // inside its clip and still while a press there goes to Save.
        property var lastPointerPlace: null
        function settledForPointer(item) {
            for (var at = item.parent; at; at = at.parent) {
                if (!at.clip)
                    continue;
                var rect = item.mapToItem(at, 0, 0, item.width, item.height);
                if (rect.y < 0 || rect.x < 0 || rect.y + rect.height > at.height || rect.x + rect.width > at.width)
                    return false;
            }
            var place = item.mapToItem(null, 0, 0);
            var same = lastPointerPlace !== null && lastPointerPlace.x === place.x && lastPointerPlace.y === place.y;
            lastPointerPlace = place;
            return same;
        }

        // Issue #718 class: a combo tapped while a field holds a composing
        // word commits the word first. The field saves as it is typed, so a
        // gain of "3" composing "3" saved 3 dB, not 33, when the combo took
        // the focus and the keyboard's word was dropped.
        function tapComboWhileComposing(fieldName, typed, word, comboName) {
            edit(fieldName, typed);
            waitForEditorLayout();
            var field = control(fieldName);
            var combo = control(comboName);
            var scroll = control("scanListScroll");
            // Scrolled again at every look: the screen keeps the focused field
            // in view as its content changes, which can move the combo back
            // out of the viewport.
            lastPointerPlace = null;
            tryVerify(function () {
                var top = Math.min(field.mapToItem(scroll.contentItem, 0, 0).y,
                                   combo.mapToItem(scroll.contentItem, 0, 0).y);
                scroll.contentY = Math.max(0, top - 40);
                return settledForPointer(combo);
            }, 2000, "the combo is in view and still");
            verify(field.input.activeFocus);
            verify(testContext.composeText(word), "the field holds the word as composing text");
            compare(field.text, typed);
            mouseClick(combo);
            compare(field.input.preeditText, "");
            compare(field.text, typed + word, "the composing word was dropped");
            tryCompare(combo.popup, "opened", true);
            combo.popup.close();
            tryCompare(combo.popup, "visible", false);
        }

        function test_entry_gain_combo_keeps_a_composing_word() {
            edit("scanListName", "Composing gain");
            screen.addFrequency("Simplex", "p25", "851.5");
            choose("scanEntryGainMode", 2);
            tapComboWhileComposing("scanEntryGain", "3", "3", "scanEntryGainMode");
            compare(screen.entries[0].gainDb, 33);
            compare(control("scanEntryGainMode").currentIndex, 2);
        }

        // Folding Advanced hides the field being typed in: the word is
        // committed first, not dropped with the focus.
        // A list saved with "+5" (an older build took the sign) opens valid,
        // saves its text as it was, and "+201" is still refused.
        function test_plus_ppm_is_a_correction() {
            verify(scanLists.add({name: "Plus PPM", isDraft: true, ppm: "+5", entries: []}));
            screen.openFor(0);
            control("scanAdvancedToggle").Accessible.pressAction();
            compare(control("scanPpmMode").currentIndex, 1);
            compare(control("scanTuner_ppm").text, "+5");
            compare(control("scanTuner_ppm").error, "");
            compare(screen.fingerprint(), screen.initialDraft);
            control("scanSaveDraft").Accessible.pressAction();
            compare(closedSpy.count, 1, screen.validationText);
            compare(scanLists.get(0).ppm, "+5");
            screen.openFor(0);
            screen.advancedOpen = true;
            edit("scanTuner_ppm", "+201");
            compare(control("scanTuner_ppm").error, "Enter a correction from -200 to 200 ppm.");
            compare(screen.draft.ppm, "");
            edit("scanTuner_ppm", "+12");
            compare(control("scanTuner_ppm").error, "");
            compare(screen.draft.ppm, "+12");
        }

        function test_folding_advanced_keeps_a_composing_ppm_word() {
            edit("scanListName", "Fold composing");
            control("scanAdvancedToggle").Accessible.pressAction();
            control("scanPpmMode").selected(1);
            edit("scanTuner_ppm", "1");
            verify(testContext.composeText("2"));
            control("scanAdvancedToggle").Accessible.pressAction();
            verify(!screen.advancedOpen);
            compare(screen.ppmText, "12");
            compare(screen.draft.ppm, "12");
        }

        function test_bandwidth_combo_keeps_a_composing_ppm_word() {
            edit("scanListName", "Composing PPM");
            control("scanAdvancedToggle").Accessible.pressAction();
            control("scanPpmMode").selected(1);
            tapComboWhileComposing("scanTuner_ppm", "1", "2", "scanTuner_bandwidthKhz");
            compare(screen.draft.ppm, "12");
            compare(screen.ppmText, "12");
        }

        function test_skip_silent_pointer_click() {
            edit("scanListName", "Pointer");
            control("scanAdvancedToggle").Accessible.pressAction();
            waitForEditorLayout();
            var box = control("scanSkipSilent");
            box.forceActiveFocus();
            for (var want of [true, false]) {
                lastPointerPlace = null;
                tryVerify(function () {
                    return settledForPointer(box);
                }, 2000, "the checkbox is open, in view and still");
                mouseClick(box);
                compare(box.checked, want);
                compare(screen.draft.skipSilent, want);
            }
        }

        function test_skip_silent_help_wraps_at_large_text_data() {
            return [{tag: "phone", width: 360, scale: 2}, {tag: "desktop", width: 900, scale: 2}];
        }

        function test_skip_silent_help_wraps_at_large_text(data) {
            var width = screen.width;
            screen.anchors.fill = undefined;
            screen.width = data.width;
            Ui.Theme.fontScale = data.scale;
            try {
                control("scanAdvancedToggle").Accessible.pressAction();
                var box = control("scanSkipSilent");
                var help = skipSilentHelp();
                tryVerify(function () {
                    return help.lineCount > 1;
                });
                compare(help.width, box.width);
                verify(help.leftPadding + help.contentWidth <= help.width + 0.5, "the help's lines fit beside its indent");
                compare(help.leftPadding, box.leftPadding + box.indicator.width + box.spacing, "the help hangs under the label");
                var pos = help.mapToItem(screen, 0, 0);
                verify(pos.x >= 0 && pos.x + help.width <= data.width + 0.5);
                tryVerify(function () {
                    return help.y >= box.y + box.height;
                }, 1000, "the help sits under the switch");
            } finally {
                Ui.Theme.resetFontScale();
                screen.width = width;
                screen.anchors.fill = screen.parent;
            }
        }

        function test_remove_list_requires_confirmation() {
            edit("scanListName", "Remove me");
            screen.saveDraft();
            screen.openFor(0);
            closedSpy.clear();
            edit("scanListName", "Only typed");
            control("scanRemoveList").Accessible.pressAction();
            var dialog = findChild(screen, "scanListRemoveDialog");
            verify(dialog.visible);
            compare(dialog.title, "Remove Remove me?");
            visualChild(dialog, "confirmCancelButton").Accessible.pressAction();
            compare(scanLists.count, 1);
            compare(closedSpy.count, 0);
            control("scanRemoveList").Accessible.pressAction();
            visualChild(dialog, "confirmActionButton").Accessible.pressAction();
            compare(scanLists.count, 0);
            compare(closedSpy.count, 1);
        }

        name: "ScanListScreen"
        when: windowShown
    }
}
