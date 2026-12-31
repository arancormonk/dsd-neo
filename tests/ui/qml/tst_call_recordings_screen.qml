// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #708: Settings → Manage call recordings. The store is the `recordings` map (qml_test_context.h): a case sets
// its readings and reads back the calls the screen made; the decoderHost map runs the export.
Item {
    width: 420
    height: 900
    Loader { id: loader; anchors.fill: parent; source: uiDir + "/CallRecordingsScreen.qml" }

    TestCase {
        name: "CallRecordingsScreen"
        when: windowShown

        readonly property var county: ({uid: "u1", kind: "saved", name: "County P25", count: 842, bytes: 210000000, first: 1761300000, last: 1761600000, available: true})
        readonly property var metro: ({uid: "u2", kind: "scan", name: "Metro scan", count: 1, bytes: 96000, first: 1761500000, last: 1761500000, available: true})
        readonly property var away: ({uid: "explore", kind: "explore", name: "Explore", count: 22, bytes: 6000000, first: 1761550000, last: 1761550000, available: false})

        function screen() {
            return loader.item;
        }
        function item(name) {
            return findChild(loader.item, name);
        }
        function lastStoreCall() {
            var calls = recordings.calls();
            return calls.length > 0 ? calls[calls.length - 1] : ({});
        }
        function lastHostCall() {
            var calls = testContext.hostCalls();
            return calls.length > 0 ? calls[calls.length - 1] : ({});
        }
        function hostCallsNamed(name) {
            return testContext.hostCalls().filter(function (call) { return call.name === name; });
        }
        // Issue #829: the save request the export waits on, answered by the host.
        function exportRequest() {
            var request = testContext.lastDocumentRequest();
            compare(request.kind, "save");
            compare(request.mime, "application/zip");
            verify(item("callRecordingsExportPicker").visible, "the picker waits");
            return request.id;
        }
        function pick(reference, inDownloads) {
            testContext.answerDocumentPicked(exportRequest(), reference, reference.split("/").pop(), inDownloads === true);
        }
        function fill() {
            recordings.folders = [county, metro, {uid: "empty", kind: "saved", name: "Quiet", count: 0, bytes: 0, first: 0, last: 0, available: true}];
            recordings.recordingCount = 843;
            recordings.usedBytes = 210096000;
        }
        function menuAction(name) {
            var menu = item("callRecordingsFolderMenu");
            verify(menu.visible, "the folder menu is open");
            for (var i = 0; i < menu.actions.length; i++) {
                if (menu.actions[i].objectName === name) {
                    menu.activate(i);
                    return;
                }
            }
            fail("no action " + name + " in " + JSON.stringify(menu.actions));
        }

        function init() {
            verify(screen() !== null);
            recordings.reset();
            testContext.resetHostPlayback();
            testContext.setHostReading("recordingExportSupported", true);
            testContext.setPrefs("recordCalls", false);
            screen().notice = "";
            screen().exportSelection = 0;
            screen().exportStarted = false;
            screen().removedShown = 0;
            screen().failuresShown = 0;
        }
        function cleanup() {
            for (var name of ["callRecordingsFolderMenu", "callRecordingsRange", "callRecordingsDeleteConfirm"])
                item(name).visible = false;
            item("callRecordingsExportPicker").cancel();
            screen().visible = true;
            recordings.reset();
            testContext.resetHostPlayback();
            testContext.setHostReading("recordingExportSupported", false);
            testContext.setHostReading("showInFolderSupported", false);
            testContext.setPrefs("recordCalls", false);
            testContext.resetLocalDay();
        }

        function test_empty_state() {
            verify(item("callRecordingsEmpty").visible);
            verify(!item("callRecordingsFolders").visible);
            verify(!item("callRecordingsUsage").visible);
            compare(item("callRecordingsEmptyDetail").text, "Turn on Record calls in Settings, and every call you hear is saved here to play from History.");
            testContext.setPrefs("recordCalls", true);
            compare(item("callRecordingsEmptyDetail").text, "Calls you hear are saved here. Open one in History to play it.");
            recordings.indexed = false;
            verify(!item("callRecordingsEmpty").visible, "not empty before the store has counted");
            compare(item("callRecordingsUsage").text, "Counting recordings…");
        }

        // A count as the run's locale writes a whole number (the screen's
        // digits); the dates beside it are always written the one way.
        function counted(n) {
            return Number(n).toLocaleString(Qt.locale(), "f", 0);
        }

        // Local noon on @p d @p m (1-12) 2025, in seconds: a recording stamp
        // whose local date is the same in every zone the run may be in.
        function noon2025(m, d) {
            return Math.floor(new Date(2025, m - 1, d, 12, 0, 0).getTime() / 1000);
        }
        // County over 24 to 27 October and Metro on 26 October, in local time.
        function fillLocal() {
            recordings.folders = [Object.assign({}, county, {first: noon2025(10, 24), last: noon2025(10, 27)}),
                                  Object.assign({}, metro, {first: noon2025(10, 26), last: noon2025(10, 26)})];
            recordings.recordingCount = 843;
        }

        // A span's dates are local, with the year outside the local day's
        // (issue #902): one day reads as one date.
        function test_folders() {
            fill();
            verify(!item("callRecordingsEmpty").visible);
            compare(item("callRecordingsUsage").text, "210 MB of 1 GB · " + counted(843) + " recordings");
            compare(item("callRecordingsFolder0").title, "County P25");
            compare(item("callRecordingsFolder2"), null, "a folder with nothing in it is not listed");
            verify(!item("callRecordingsUnfinished").visible);
            recordings.unfinishedCount = 2;
            recordings.unfinishedBytes = 4100000;
            verify(item("callRecordingsUnfinished").visible);
            compare(item("callRecordingsUnfinished").subtitle, counted(2) + " recordings · 4.1 MB · left when listening stopped unexpectedly");
            testContext.setLocalNowMs(new Date(2025, 10, 1, 12, 0, 0).getTime());
            fillLocal();
            compare(item("callRecordingsFolder0").subtitle, counted(842) + " recordings · 210 MB · 24 Oct – 27 Oct");
            compare(item("callRecordingsFolder1").subtitle, "1 recording · 96 kB · 26 Oct", "one day reads as one date");
        }

        // Issue #902 B1: the span follows the local day: the year turning gives
        // the same folder's dates their year. B11: a stamp at 00:00 UTC is the
        // day before west of UTC.
        function test_folder_span_follows_the_local_day() {
            testContext.setLocalNowMs(new Date(2025, 11, 31, 12, 0, 0).getTime());
            fillLocal();
            compare(item("callRecordingsFolder0").subtitle, counted(842) + " recordings · 210 MB · 24 Oct – 27 Oct");
            testContext.setLocalNowMs(new Date(2026, 0, 1, 0, 0, 5).getTime());
            compare(item("callRecordingsFolder0").subtitle, counted(842) + " recordings · 210 MB · 24 Oct 2025 – 27 Oct 2025", "the new year shows last year's");
            // Only this needs a zone west of UTC.
            if (!testContext.localTimeZoneIs("America/Los_Angeles"))
                skip("this run is not in America/Los_Angeles (CTest starts it with TZ set; Windows reads no IANA name in TZ)");
            testContext.setLocalNowMs(Date.UTC(2026, 0, 1, 8, 0, 5));
            recordings.folders = [{uid: "u3", kind: "saved", name: "Midnight", count: 1, bytes: 1000, first: Date.UTC(2026, 0, 1) / 1000, last: Date.UTC(2026, 0, 1) / 1000, available: true}];
            compare(item("callRecordingsFolder0").subtitle, "1 recording · 1 kB · 31 Dec 2025");
        }

        function test_storage_away() {
            recordings.folders = [away];
            recordings.recordingCount = 22;
            compare(item("callRecordingsFolder0").subtitle, "22 recordings · 6 MB · storage not available");
            verify(!item("callRecordingsAway").visible);
            recordings.available = false;
            verify(item("callRecordingsAway").visible);
            verify(!item("callRecordingsExportAll").enabled, "nothing to export from storage that is away");
            item("callRecordingsFolder0").activate();
            var menu = item("callRecordingsFolderMenu");
            verify(menu.actions.every(function (action) { return action.enabled === false; }), "its row's actions wait for it");
        }

        // On a computer, which exports nothing: the file manager with an entry's folder, by the keyboard alone.
        function test_show_in_folder_data() {
            return [
                {tag: "system", row: "callRecordingsFolder0", path: "/r/u1/newest.wav"},
                {tag: "scan list", row: "callRecordingsFolder1", path: "/r/u2/newest.wav"},
                {tag: "unfinished", row: "callRecordingsUnfinished", path: "/r/left/newest.wav"}
            ];
        }
        function test_show_in_folder(data) {
            testContext.setHostReading("recordingExportSupported", false);
            testContext.setHostReading("showInFolderSupported", true);
            fill();
            recordings.unfinishedCount = 1;
            screen().say("Export cancelled.", false);
            var row = item(data.row);
            row.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Return);
            var menu = item("callRecordingsFolderMenu");
            verify(menu.visible);
            var show = findChild(menu, "folderActionShow");
            tryVerify(function () { return show !== null && show.visible; });
            compare(show.text, "Show in folder");
            compare(show.accessibleName, "Show in folder. Opens the folder of the newest recording.");
            compare(menu.actions[0].key, "show", "before what deletes");
            show.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Return);
            compare(hostCallsNamed("showInFolder").length, 1);
            compare(lastHostCall().path, data.path);
            verify(!menu.visible);
            compare(item("callRecordingsNotice").text, "", "the last result is not about this");
            tryVerify(function () { return row.activeFocus; }, 5000, "the keyboard is not back on the row");
        }

        function test_no_show_in_folder_on_a_phone() {
            fill();
            recordings.unfinishedCount = 1;
            for (var name of ["callRecordingsFolder0", "callRecordingsUnfinished"]) {
                item(name).activate();
                var menu = item("callRecordingsFolderMenu");
                verify(menu.visible && menu.actions.every(function (action) { return action.key !== "show"; }));
                menu.visible = false;
            }
        }

        function test_show_in_folder_that_fails_data() {
            return [
                {tag: "told later", asked: 1, text: "The folder could not be opened."},
                {tag: "none any more", none: true, asked: 0, text: "The folder could not be opened."},
                {tag: "not read yet", none: true, unread: true, asked: 0, text: "Recordings are still loading. Try again in a moment."},
                {tag: "storage away", away: true, asked: 0, text: "Storage for call recordings isn't available right now. Saved recordings are kept."}
            ];
        }
        function test_show_in_folder_that_fails(data) {
            testContext.setHostReading("showInFolderSupported", true);
            fill();
            item("callRecordingsFolder0").activate();
            // What is known changes while the menu is open.
            recordings.available = data.away !== true;
            recordings.indexed = data.unread !== true;
            recordings.setLoading(data.none === true);
            var said = screen().announcements;
            menuAction("folderActionShow");
            compare(hostCallsNamed("showInFolder").length, data.asked);
            if (data.asked > 0)
                testContext.failShowInFolder();
            compare(item("callRecordingsNotice").text, data.text);
            compare(item("callRecordingsNotice").Accessible.role, Accessible.AlertMessage);
            compare(screen().announcements, said + 1);
            compare(screen().announced, data.text);
        }

        // The screen says already that the storage is away.
        function test_no_show_in_folder_of_unfinished_while_the_storage_is_away() {
            testContext.setHostReading("showInFolderSupported", true);
            fill();
            recordings.unfinishedCount = 1;
            for (var there of [false, true]) {
                recordings.available = there;
                item("callRecordingsUnfinished").activate();
                var menu = item("callRecordingsFolderMenu");
                compare(menu.actions[0].key, "show");
                compare(menu.actions[0].enabled, there);
                menu.visible = false;
            }
        }

        // The notice is above a list that is scrolled to its end: it comes into view, and the keyboard stays.
        function test_a_problem_is_brought_into_view() {
            testContext.setHostReading("showInFolderSupported", true);
            var many = [];
            for (var i = 0; i < 30; i++)
                many.push(Object.assign({}, county, {uid: "m" + i, name: "System " + i}));
            recordings.folders = many;
            recordings.recordingCount = 30;
            var row = item("callRecordingsFolder29");
            row.forceActiveFocus(Qt.TabFocusReason);
            var scroll = item("callRecordingsScroll");
            tryVerify(function () { return scroll.contentHeight > 1.5 * scroll.height; }, 5000, "the list is too short");
            keyClick(Qt.Key_Return);
            menuAction("folderActionShow");
            tryVerify(function () { return row.activeFocus; });
            scroll.contentY = scroll.contentHeight - scroll.height;
            verify(scroll.contentY > 200);
            testContext.failShowInFolder();
            var notice = item("callRecordingsNotice");
            tryVerify(function () {
                var top = notice.mapToItem(scroll, 0, 0).y;
                return notice.visible && top >= 0 && top + notice.height <= scroll.height;
            }, 5000, "the problem is out of view");
            verify(row.activeFocus, "the keyboard left the row");
        }

        // An answer that comes when the user has left says nothing then or at the next visit.
        function test_a_failure_after_leaving_is_not_said() {
            testContext.setHostReading("showInFolderSupported", true);
            fill();
            item("callRecordingsFolder0").activate();
            menuAction("folderActionShow");
            screen().visible = false;
            testContext.failShowInFolder();
            screen().visible = true;
            compare(item("callRecordingsNotice").text, "");
        }

        function test_export_folder() {
            fill();
            item("callRecordingsFolder0").activate();
            compare(item("callRecordingsFolderMenu").title, "County P25");
            menuAction("folderActionExport");
            var range = item("callRecordingsRange");
            verify(range.visible);
            compare(range.accessibleName, "Export County P25");
            compare(range.choices, ["Today", "Yesterday", "Last 7 days", "Last 30 days", "All"]);

            recordings.setSelection(0, 0, []);
            findChild(range, "callRecordingsRange0").activate();
            compare(lastStoreCall().name, "selectForExport");
            compare(lastStoreCall().folderUid, "u1");
            compare(lastStoreCall().preset, "today");
            compare(item("callRecordingsNotice").text, "No recordings in that range.");
            compare(screen().exportSelection, 0, "no picker for an empty range");

            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            item("callRecordingsFolder0").activate();
            menuAction("folderActionExport");
            findChild(range, "callRecordingsRange2").activate();
            compare(lastStoreCall().preset, "last7");
            var selection = screen().exportSelection;
            verify(selection > 0);
            // B1: the reference reaches the export as the host sent it.
            var reference = "content://com.Example.Provider/document/primary%3ADownload%2Fmy%20calls.zip";
            pick(reference);
            compare(lastHostCall().name, "exportRecordings");
            compare(lastHostCall().reference, reference);
            compare(lastHostCall().selection.selection, selection);

            // Running: progress and a way out.
            verify(item("callRecordingsExportProgress").visible);
            verify(!item("callRecordingsExportAll").enabled, "one export at a time");
            testContext.setHostReading("recordingTransferBytes", 18000000);
            testContext.setHostReading("recordingTransferTotalBytes", 40000000);
            compare(item("callRecordingsExportText").text, "Exporting… 18 MB of 40 MB");
            // A folder's export waits for this one, as Export all does, and says why if reached.
            item("callRecordingsFolder1").activate();
            var actions = item("callRecordingsFolderMenu").actions;
            var exportAction = actions.filter(function (action) { return action.objectName === "folderActionExport"; })[0];
            verify(exportAction.enabled === false, "a folder's Export as zip waits for the running export");
            item("callRecordingsFolderMenu").visible = false;
            var selects = recordings.calls().filter(function (call) { return call.name === "selectForExport"; }).length;
            screen().beginExport(metro, "today");
            compare(item("callRecordingsNotice").text, "An export is running. Export again when it finishes.");
            compare(recordings.calls().filter(function (call) { return call.name === "selectForExport"; }).length, selects, "nothing new is selected");
            compare(screen().exportSelection, selection);
            item("callRecordingsCancelExport").activate();
            compare(lastHostCall().name, "cancelRecordingTransfer");

            testContext.finishRecordingTransfer(selection, 0, 2);
            verify(!item("callRecordingsExportProgress").visible);
            compare(item("callRecordingsNotice").text, "Exported 10 recordings. 2 were gone and left out.");
        }

        function test_export_results_data() {
            return [
                {tag: "done", result: 0, missing: 0, text: "Exported 12 recordings.", problem: false},
                {tag: "one-gone", result: 0, missing: 1, text: "Exported 11 recordings. 1 was gone and left out.", problem: false},
                {tag: "failed", result: 1, missing: 0, text: "The export couldn't be written. Try another location.", problem: true},
                {tag: "cancelled", result: 2, missing: 0, text: "Export cancelled.", problem: false},
                {tag: "missing", result: 3, missing: 12, text: "Those recordings are gone.", problem: true},
                {tag: "busy", result: 4, missing: 0, text: "Another export is running. Try again when it finishes.", problem: true},
                {tag: "unsupported", result: 5, missing: 0, text: "This device can't export call recordings.", problem: true},
                {tag: "changed", result: 6, missing: 1, text: "Those recordings changed. Export again.", problem: true}
            ];
        }
        function test_export_results(data) {
            fill();
            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            item("callRecordingsExportAll").activate();
            var range = item("callRecordingsRange");
            compare(range.accessibleName, "Export all");
            findChild(range, "callRecordingsRange4").activate();
            compare(lastStoreCall().folderUid, "");
            compare(lastStoreCall().preset, "all");
            var selection = screen().exportSelection;
            pick("content://picked/all.zip");
            testContext.finishRecordingTransfer(selection + 50, 1, 0);
            compare(item("callRecordingsNotice").text, "", "a save from a detail sheet is not this screen's");
            testContext.finishRecordingTransfer(selection, data.result, data.missing);
            compare(item("callRecordingsNotice").text, data.text);
            compare(screen().noticeProblem, data.problem);
            compare(item("callRecordingsNotice").Accessible.role, data.problem ? Accessible.AlertMessage : Accessible.StaticText);
            compare(screen().exportSelection, 0);
        }

        // Issue #940: a capture save running refuses an export before anything
        // is selected or a picker opens, and its progress is never shown here.
        function test_export_refused_while_another_transfer_runs() {
            fill();
            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            var before = testContext.lastDocumentRequest().id;
            var selects = recordings.calls().filter(function (call) { return call.name === "selectForExport"; }).length;
            testContext.setHostReading("recordingTransferActive", true);
            try {
                screen().beginExport(county, "all");
                compare(item("callRecordingsNotice").text, "Another save or export is running. Try again when it finishes.");
                compare(recordings.calls().filter(function (call) { return call.name === "selectForExport"; }).length, selects, "nothing is selected");
                compare(screen().exportSelection, 0);
                compare(testContext.lastDocumentRequest().id, before, "no picker asks");
                verify(!item("callRecordingsExportProgress").visible, "another transfer's progress is not this screen's");
            } finally {
                testContext.setHostReading("recordingTransferActive", false);
            }
        }

        // While the picker asks, a transfer that starts elsewhere shows no
        // progress and no Cancel here; the export's own does once it began.
        function test_export_progress_is_its_own_only() {
            fill();
            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            screen().beginExport(county, "all");
            verify(screen().exportSelection > 0);
            testContext.setHostReading("recordingTransferActive", true); // a capture save began meanwhile
            verify(!item("callRecordingsExportProgress").visible, "not this screen's transfer");
            testContext.setHostReading("recordingTransferActive", false);
            var selection = screen().exportSelection;
            pick("content://picked/all.zip");
            verify(item("callRecordingsExportProgress").visible, "the host took this screen's export");
            testContext.finishRecordingTransfer(selection, 2, 0);
        }

        function test_export_picker_dismissed() {
            fill();
            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            screen().beginExport(county, "last30");
            var selection = screen().exportSelection;
            verify(selection > 0);
            var id = exportRequest();
            testContext.answerDocumentCancelled(id);
            compare(lastStoreCall().name, "releaseSelection");
            compare(lastStoreCall().selection, selection, "a dismissed picker lets the files go");
            compare(screen().exportSelection, 0);
            compare(testContext.hostCalls().map(function (call) { return call.name; }), ["requestSaveDocument"], "and nothing was written");
            compare(screen().notice, "", "backing out says nothing");
        }

        // Issue #829: no picker could ask. The files go again at once, the
        // reason shows as a problem and is read out, and Export works again.
        function test_export_picker_unavailable() {
            fill();
            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            var said = screen().announcements;
            screen().beginExport(county, "last30");
            var selection = screen().exportSelection;
            var id = exportRequest();
            testContext.answerDocumentUnavailable(id, "noSavePicker");
            compare(lastStoreCall().name, "releaseSelection");
            compare(lastStoreCall().selection, selection, "the hold is let go");
            compare(screen().exportSelection, 0);
            compare(hostCallsNamed("exportRecordings").length, 0);
            var message = "This device has no save picker, and DSD-neo could not save to the Download folder.";
            compare(item("callRecordingsNotice").text, message);
            verify(screen().noticeProblem);
            compare(item("callRecordingsNotice").Accessible.role, Accessible.AlertMessage);
            compare(screen().announcements, said + 1, "read out once");
            compare(screen().announced, message);
            testContext.answerDocumentPicked(id, "content://late/doc.zip", "doc.zip", false);
            compare(hostCallsNamed("exportRecordings").length, 0, "a late answer writes nothing");
            verify(item("callRecordingsExportAll").enabled, "Export works again");
            screen().beginExport(county, "last30");
            testContext.answerDocumentUnavailable(exportRequest(), "noSavePicker");
            compare(screen().announcements, said + 2, "a repeat is read out again");
        }

        // B5: while the picker is still asking nothing is exported yet. Export
        // all waits like a folder's Export does, and "An export is running"
        // is said only once a transfer runs.
        function test_export_all_waits_for_the_picker_without_saying_running() {
            fill();
            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            screen().beginExport(county, "last30");
            var selection = screen().exportSelection;
            verify(selection > 0);
            verify(!decoderHost.recordingTransferActive);
            verify(!item("callRecordingsExportAll").enabled, "Export all waits while the picker asks");
            var selects = recordings.calls().filter(function (call) { return call.name === "selectForExport"; }).length;
            screen().beginExport(metro, "today");
            compare(item("callRecordingsNotice").text, "", "no export is running yet");
            compare(recordings.calls().filter(function (call) { return call.name === "selectForExport"; }).length, selects, "nothing new is selected");
            compare(screen().exportSelection, selection);
            pick("content://picked/doc.zip");
            verify(!item("callRecordingsExportAll").enabled);
            screen().beginExport(metro, "today");
            compare(item("callRecordingsNotice").text, "An export is running. Export again when it finishes.");
            testContext.finishRecordingTransfer(selection, 0, 0);
            verify(item("callRecordingsExportAll").enabled);
        }

        // Issue #829: with no save picker the export went to Download/DSD-neo;
        // the result counts it and names the file there, followed by what was
        // left out, and is read out, as it is the only place that says where.
        function test_export_saved_to_downloads_data() {
            return [
                {tag: "named", count: 12, name: "Call recordings County P25 2026-11-08 (1).zip", missing: 2, readOut: true, text: "Exported 10 recordings to Download/DSD-neo as Call recordings County P25 2026-11-08 (1).zip. 2 were gone and left out."},
                {tag: "named-all-there", count: 12, name: "Call recordings 2026-11-08.zip", missing: 0, readOut: true, text: "Exported 12 recordings to Download/DSD-neo as Call recordings 2026-11-08.zip."},
                {tag: "named-one", count: 1, name: "Call recordings 2026-11-08 (2).zip", missing: 0, readOut: true, text: "Exported 1 recording to Download/DSD-neo as Call recordings 2026-11-08 (2).zip."},
                {tag: "named-with-marker", count: 12, name: "Calls %1 100%.zip", missing: 0, readOut: true, text: "Exported 12 recordings to Download/DSD-neo as Calls %1 100%.zip."},
                // A system name holding markup is shown as saved, not drawn as markup.
                {tag: "named-with-markup", count: 12, name: "Call recordings Fire &lt;East&gt; <b>2</b>.zip", missing: 0, readOut: true, text: "Exported 12 recordings to Download/DSD-neo as Call recordings Fire &lt;East&gt; <b>2</b>.zip."},
                {tag: "no-name", count: 12, name: "", missing: 1, readOut: false, text: "Exported 11 recordings. 1 was gone and left out."}
            ];
        }
        function test_export_saved_to_downloads(data) {
            fill();
            recordings.setSelection(data.count, 40000000, ["/r/a.wav"]);
            screen().beginExport(county, "all");
            var selection = screen().exportSelection;
            var reference = "content://media/external/downloads/" + data.tag;
            if (data.name.length > 0)
                testContext.setSavedDocumentName(reference, data.name);
            pick(reference, true);
            compare(lastHostCall().name, "exportRecordings");
            compare(lastHostCall().reference, reference);
            var said = screen().announcements;
            testContext.finishRecordingTransfer(selection, 0, data.missing);
            compare(item("callRecordingsNotice").text, data.text);
            compare(item("callRecordingsNotice").textFormat, Text.PlainText);
            verify(!screen().noticeProblem);
            compare(item("callRecordingsNotice").Accessible.role, Accessible.StaticText);
            compare(screen().announcements, said + (data.readOut ? 1 : 0), "read out once only when it names the file");
            if (data.readOut)
                compare(screen().announced, data.text);

            // A failed write never claims the Download folder; the next export
            // through a picker reads as before.
            screen().beginExport(county, "all");
            selection = screen().exportSelection;
            pick(reference, true);
            testContext.finishRecordingTransfer(selection, 1, 0);
            compare(item("callRecordingsNotice").text, "The export couldn't be written. Try another location.");
            screen().beginExport(county, "all");
            selection = screen().exportSelection;
            pick("content://picked/other.zip", false);
            said = screen().announcements;
            testContext.finishRecordingTransfer(selection, 0, 0);
            compare(item("callRecordingsNotice").text, data.count === 1 ? "Exported 1 recording." : "Exported 12 recordings.");
            compare(screen().announcements, said, "an ordinary result is not read out");
        }

        // Issue #829: leaving the screen (Back clears callRecordingsOpen in
        // Main) while the picker asks lets the files go, and its late answer
        // writes nothing; an export already writing runs on.
        function test_closing_ends_the_picker_and_lets_the_files_go() {
            fill();
            recordings.setSelection(12, 40000000, ["/r/a.wav"]);
            screen().beginExport(county, "all");
            var selection = screen().exportSelection;
            var id = exportRequest();
            screen().visible = false;
            verify(testContext.documentCalls().some(function (call) {
                return call.name === "cancelDocumentRequest" && call.id === id;
            }), "the host request was cancelled");
            compare(lastStoreCall().name, "releaseSelection");
            compare(lastStoreCall().selection, selection);
            compare(screen().exportSelection, 0);
            testContext.answerDocumentPicked(id, "content://late/doc.zip", "doc.zip", false);
            compare(hostCallsNamed("exportRecordings").length, 0);
            screen().visible = true;

            screen().beginExport(county, "all");
            selection = screen().exportSelection;
            pick("content://picked/doc.zip");
            var calls = recordings.calls().length;
            screen().visible = false;
            compare(recordings.calls().length, calls, "a running export keeps its files");
            compare(hostCallsNamed("cancelRecordingTransfer").length, 0, "and runs on");
            compare(screen().exportSelection, selection);
            screen().visible = true;
            testContext.finishRecordingTransfer(selection, 0, 0);
        }

        function test_export_unsupported() {
            fill();
            testContext.setHostReading("recordingExportSupported", false);
            verify(!item("callRecordingsExportAll").visible);
            compare(item("callRecordingsDeleteAll").width, item("callRecordingsFolders").width);
            item("callRecordingsFolder0").activate();
            var menu = item("callRecordingsFolderMenu");
            compare(menu.actions.length, 1);
            compare(menu.actions[0].objectName, "folderActionDelete");
        }

        function test_delete_data() {
            return [
                {tag: "system", folder: 0, action: "Delete all for this system", title: "Delete recordings of County P25?", message: "Only the audio of 842 recordings is deleted. History and detections are unchanged.", call: "deleteFolder", uid: "u1"},
                {tag: "scan", folder: 1, action: "Delete all for this scan list", title: "Delete recordings of Metro scan?", message: "Only the audio of 1 recording is deleted. History and detections are unchanged.", call: "deleteFolder", uid: "u2"}
            ];
        }
        // Issue #809 B3: a bulk delete takes only the files. A recording with no
        // History row (never linked, or trimmed away) is deleted too, so no
        // confirmation promises that the calls stay in History.
        function test_delete_says_only_the_audio_goes() {
            fill();
            item("callRecordingsFolder0").activate();
            menuAction("folderActionDelete");
            var message = findChild(item("callRecordingsDeleteConfirm"), "confirmMessage").text;
            verify(message.indexOf("stay in History") < 0, message);
            verify(message.indexOf("History and detections are unchanged.") > 0, message);
            findChild(item("callRecordingsDeleteConfirm"), "confirmCancelButton").activate();
        }
        function test_delete(data) {
            fill();
            item("callRecordingsFolder" + data.folder).activate();
            var menu = item("callRecordingsFolderMenu");
            compare(menu.actions[menu.actions.length - 1].text, data.action);
            verify(menu.actions[menu.actions.length - 1].destructive);
            menuAction("folderActionDelete");
            var confirm = item("callRecordingsDeleteConfirm");
            verify(confirm.visible);
            compare(confirm.title, data.title);
            compare(findChild(confirm, "confirmMessage").text, data.message);
            compare(findChild(confirm, "confirmActionButton").text, "Delete recordings");
            findChild(confirm, "confirmActionButton").activate();
            compare(lastStoreCall().name, data.call);
            compare(lastStoreCall().uid, data.uid);
        }

        function test_delete_explore_unfinished_and_all() {
            recordings.folders = [{uid: "explore", kind: "explore", name: "Explore", count: 3, bytes: 300000, first: 1761550000, last: 1761550000, available: true}];
            recordings.recordingCount = 3;
            recordings.unfinishedCount = 2;
            item("callRecordingsFolder0").activate();
            var menu = item("callRecordingsFolderMenu");
            compare(menu.actions[menu.actions.length - 1].text, "Delete all from Explore");
            menu.cancel();

            // Like a folder row, it opens its actions rather than a confirmation.
            item("callRecordingsUnfinished").activate();
            compare(menu.title, "Unfinished recordings");
            compare(menu.actions.length, 1);
            compare(menu.actions[0].text, "Delete unfinished");
            verify(menu.actions[0].destructive);
            menuAction("unfinishedActionDelete");
            var confirm = item("callRecordingsDeleteConfirm");
            compare(confirm.title, "Delete unfinished recordings?");
            compare(findChild(confirm, "confirmMessage").text, "They were left when listening stopped unexpectedly, and may be cut short.");
            compare(findChild(confirm, "confirmActionButton").text, "Delete unfinished");
            findChild(confirm, "confirmActionButton").activate();
            compare(lastStoreCall().name, "deleteUnfinished");

            item("callRecordingsDeleteAll").activate();
            compare(confirm.title, "Delete all call recordings?");
            compare(findChild(confirm, "confirmActionButton").text, "Delete all");
            compare(findChild(confirm, "confirmMessage").text, "Only the audio of 5 recordings is deleted. History and detections are unchanged.");
            findChild(confirm, "confirmCancelButton").activate();
            compare(lastStoreCall().name, "deleteUnfinished", "a cancelled confirmation deletes nothing");
            item("callRecordingsDeleteAll").activate();
            findChild(confirm, "confirmActionButton").activate();
            compare(lastStoreCall().name, "deleteAll");
        }

        // Issue #902: while storage that came back is read again, the store
        // refuses an export and every delete. The screen says so, holds no
        // selection and opens no picker, and keeps nothing of the request.
        function test_refused_while_loading() {
            fill();
            recordings.unfinishedCount = 2;
            recordings.setLoading(true);
            recordings.setSelection(2, 2000, ["/r/a.wav"]);
            var requests = testContext.lastDocumentRequest();
            screen().beginExport(null, "all");
            compare(item("callRecordingsNotice").text, "Recordings are still loading. Try again in a moment.");
            compare(screen().exportSelection, 0, "nothing is held");
            verify(!item("callRecordingsExportPicker").visible, "no picker asks");
            compare(testContext.lastDocumentRequest(), requests, "the host is asked for nothing");
            var confirm = item("callRecordingsDeleteConfirm");
            for (var step of [["callRecordingsFolder0", "folderActionDelete", "deleteFolder"],
                              ["callRecordingsUnfinished", "unfinishedActionDelete", "deleteUnfinished"],
                              ["callRecordingsDeleteAll", "", "deleteAll"]]) {
                screen().say("", false);
                item(step[0]).activate();
                if (step[1].length > 0)
                    menuAction(step[1]);
                verify(confirm.visible, step[2] + " asks first");
                findChild(confirm, "confirmActionButton").activate();
                compare(lastStoreCall().name, step[2]);
                verify(!confirm.visible, step[2] + ": the confirmation is gone");
                compare(confirm.kind, "", step[2] + ": nothing of the request stays");
                compare(screen().subject, null, step[2] + ": no folder stays chosen");
                compare(item("callRecordingsNotice").text, "Recordings are still loading. Try again in a moment.", step[2]);
            }
            recordings.setLoading(false);
            item("callRecordingsDeleteAll").activate();
            findChild(confirm, "confirmActionButton").activate();
            compare(item("callRecordingsNotice").text, "", "accepted, nothing to say");
        }

        // Issue #902: a delete naming any recording on storage that is not
        // connected is refused whole; the screen says so and keeps nothing of
        // the request. Back, the same delete is asked.
        function test_delete_refused_while_storage_away() {
            fill();
            recordings.unfinishedCount = 2;
            recordings.setStorageAway(true);
            var confirm = item("callRecordingsDeleteConfirm");
            for (var step of [["callRecordingsFolder0", "folderActionDelete", "deleteFolder"],
                              ["callRecordingsUnfinished", "unfinishedActionDelete", "deleteUnfinished"],
                              ["callRecordingsDeleteAll", "", "deleteAll"]]) {
                screen().say("", false);
                item(step[0]).activate();
                if (step[1].length > 0)
                    menuAction(step[1]);
                findChild(confirm, "confirmActionButton").activate();
                compare(lastStoreCall().name, step[2]);
                compare(confirm.kind, "", step[2] + ": nothing of the request stays");
                compare(item("callRecordingsNotice").text, "That storage isn't connected. Delete again once it's back.", step[2]);
            }
            recordings.setStorageAway(false);
            item("callRecordingsDeleteAll").activate();
            findChild(confirm, "confirmActionButton").activate();
            compare(lastStoreCall().name, "deleteAll");
            compare(item("callRecordingsNotice").text, "", "back, the delete is asked");
        }

        // The store's failed deletes and the limit's removals show here and are acknowledged as they show, so Settings
        // stops repeating them; each visit starts from what is new.
        function test_delete_failures_and_limit_notices() {
            fill();
            verify(!item("callRecordingsDeleteFailures").visible);
            verify(!item("callRecordingsRemovedByLimit").visible);
            recordings.deleteFailures = 1;
            recordings.lastDeleteError = "Permission denied";
            tryCompare(recordings, "deleteFailures", 0);
            compare(lastStoreCall().name, "acknowledgeNotices");
            verify(item("callRecordingsDeleteFailures").visible);
            compare(item("callRecordingsDeleteFailures").text, "1 recording couldn't be deleted. The phone said: Permission denied");
            recordings.deleteFailures = 3;
            recordings.lastDeleteError = "Read-only file system";
            tryCompare(recordings, "deleteFailures", 0);
            compare(item("callRecordingsDeleteFailures").text, "4 recordings couldn't be deleted. The phone said: Read-only file system");
            recordings.removedByLimit = 2;
            tryCompare(recordings, "removedByLimit", 0);
            compare(item("callRecordingsRemovedByLimit").text, "The storage limit removed the 2 oldest recordings.");

            // Away, nothing is taken; the next visit shows only what came since.
            screen().visible = false;
            recordings.removedByLimit = 1;
            wait(20);
            compare(recordings.removedByLimit, 1, "not acknowledged unseen");
            screen().visible = true;
            compare(recordings.removedByLimit, 0);
            compare(item("callRecordingsRemovedByLimit").text, "The storage limit removed the oldest recording.");
            verify(!item("callRecordingsDeleteFailures").visible);
        }

        // Issue #902: accepted deletes the store cancelled because their
        // storage changed are told here, not silently dropped from the
        // waiting count, and acknowledged as they show.
        function test_cancelled_deletes_notice() {
            fill();
            verify(!item("callRecordingsDeletesCancelled").visible);
            recordings.deletesWaiting = 2;
            recordings.deletesWaiting = 0;
            recordings.deletesCancelled = 2;
            tryCompare(recordings, "deletesCancelled", 0);
            compare(lastStoreCall().name, "acknowledgeNotices");
            verify(item("callRecordingsDeletesCancelled").visible);
            compare(item("callRecordingsDeletesCancelled").text, "Some recordings weren't deleted because their storage changed. Delete them again.");
            screen().visible = false;
            screen().visible = true;
            verify(!item("callRecordingsDeletesCancelled").visible, "the next visit shows only what came since");
        }

        // Issue #902: deletes not done because the file was not the one
        // recorded are told apart: left as they are, nothing to ask again.
        function test_skipped_deletes_notice() {
            fill();
            verify(!item("callRecordingsDeletesSkipped").visible);
            recordings.deletesSkipped = 1;
            tryCompare(recordings, "deletesSkipped", 0);
            compare(lastStoreCall().name, "acknowledgeNotices");
            verify(item("callRecordingsDeletesSkipped").visible);
            verify(!item("callRecordingsDeletesCancelled").visible, "not the storage-changed notice");
            compare(item("callRecordingsDeletesSkipped").text, "Some files weren't deleted because they changed after they were recorded. They were left as they are.");
            screen().visible = false;
            screen().visible = true;
            verify(!item("callRecordingsDeletesSkipped").visible, "the next visit shows only what came since");
        }

        function test_deletes_waiting() {
            fill();
            verify(!item("callRecordingsDeletesWaiting").visible);
            recordings.deletesWaiting = 1;
            compare(item("callRecordingsDeletesWaiting").text, "1 recording is deleted once it stops playing, uploading or exporting.");
            recordings.deletesWaiting = 3;
            compare(item("callRecordingsDeletesWaiting").text, "3 recordings are deleted once they stop playing, uploading or exporting.");
        }

        function test_export_file_name_is_safe() {
            recordings.folders = [{uid: "u9", kind: "saved", name: "Fire/EMS: \"North\" <1>", count: 2, bytes: 2000, first: 1761300000, last: 1761300000, available: true}];
            recordings.recordingCount = 2;
            recordings.setSelection(2, 2000, ["/r/a.wav"]);
            screen().beginExport(recordings.folders[0], "all");
            var name = findChild(screen(), "callRecordingsExportPicker").suggestedName;
            verify(name.indexOf("Fire_EMS_ _North_ _1_") >= 0, name);
            compare(testContext.lastDocumentRequest().name, name, "the host is asked with that name");
            testContext.answerDocumentCancelled(exportRequest());
        }

        // Issue #902 B6: the zip is named for the day the store selected by
        // (the selection's `day`), never a second reading of the clock, which
        // a press across midnight would put on the next day.
        function test_export_name_uses_the_selection_day() {
            fill();
            recordings.setSelection(2, 2000, ["/r/a.wav"]);
            screen().beginExport(null, "today");
            compare(findChild(screen(), "callRecordingsExportPicker").suggestedName, "Call recordings 2001-02-03.zip");
            testContext.answerDocumentCancelled(exportRequest());
            screen().beginExport(recordings.folders[0], "yesterday");
            compare(findChild(screen(), "callRecordingsExportPicker").suggestedName, "Call recordings County P25 2001-02-03.zip");
            testContext.answerDocumentCancelled(exportRequest());
        }

        function test_storage_away_wording_matches_settings() {
            recordings.available = false;
            compare(item("callRecordingsAway").text, "Storage for call recordings isn't available right now. Saved recordings are kept.");
        }

        function test_back() {
            var closed = 0;
            screen().closed.connect(function () { closed++; });
            item("callRecordingsBack").activate();
            compare(closed, 1);
        }
    }
}
