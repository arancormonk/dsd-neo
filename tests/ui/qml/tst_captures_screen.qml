// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #940: Settings → Manage I/Q captures. The store is a fake with the
// capture store's readings; a case sets them and reads back the deletes the
// screen asked for. The host is a fake with the transfer's readings and the
// Save and Share calls; the save picker is the decoderHost map's
// (testContext answers it).
Item {
    id: harness
    width: 420
    height: 900

    QtObject {
        id: fakeStore
        property var captures: []
        property bool listed: true
        property real usedBytes: 0
        property real freeBytes: -1
        property bool storageAway: false
        property string rootPath: "/storage/app/files/I-Q captures"
        property real liveBytes: -1
        property real liveElapsedMs: 0
        property real liveLimitBytes: 0
        property bool liveLimitReached: false
        property bool liveStalled: false
        readonly property int captureCount: captures.length
        property int refreshes: 0
        property var removes: []
        signal removeFinished(int id, var result)
        signal rowChanged(string root, string id)
        function refresh() {
            refreshes += 1;
        }
        property var removeRoots: []
        function remove(id, root) {
            removes = removes.concat([id]);
            removeRoots = removeRoots.concat([root]);
            return removes.length;
        }
        // What selectForTransfer() answers next, and every selection and release asked for.
        property var selectAnswer: ({})
        property var selections: []
        property var releases: []
        function selectForTransfer(root, id, zip) {
            selections = selections.concat([{root: root, id: id, zip: zip}]);
            return selectAnswer;
        }
        function releaseTransfer(selection) {
            releases = releases.concat([selection]);
        }
    }

    QtObject {
        id: fakeHost
        property bool recordingExportSupported: true
        property bool shareSupported: true
        property bool recordingTransferActive: false
        property real recordingTransferBytes: 0
        property real recordingTransferTotalBytes: 0
        property var saves: []
        property var shares: []
        property var discards: []
        property int cancels: 0
        property var savedNames: ({})
        signal captureTransferFinished(int selection, int result)
        signal captureShareFinished(int selection, bool shared)
        function saveCapture(selection, reference) {
            saves = saves.concat([{selection: selection.selection, reference: reference}]);
            recordingTransferActive = true;
            return true;
        }
        function shareCapture(selection, title) {
            shares = shares.concat([{selection: selection.selection, title: title}]);
            return true;
        }
        function cancelRecordingTransfer() {
            cancels += 1;
        }
        function discardPendingDownload(reference) {
            discards = discards.concat([reference]);
        }
        function savedDocumentName(reference) {
            return savedNames[reference] || "";
        }
    }

    Loader {
        id: loader
        anchors.fill: parent
        source: uiDir + "/CapturesScreen.qml"
        onLoaded: {
            item.store = fakeStore;
            item.host = fakeHost;
        }
    }

    TestCase {
        name: "CapturesScreen"
        when: windowShown

        // 2026-12-20 10:15:00 UTC.
        readonly property var complete: ({root: "/storage/app/files/I-Q captures", id: "20261220-101500Z-3", startedMs: 1797761700000, centerHz: 460125000, durationMs: 125000, bytes: 384001234, state: "complete", protected: false, limitReached: false})
        readonly property var recording: ({root: "/storage/app/files/I-Q captures", id: "20261220-103000Z-4", startedMs: 1797762600000, centerHz: 460125000, durationMs: 0, bytes: 1200000, state: "recording", protected: true})
        readonly property var interrupted: ({root: "/storage/app/files/I-Q captures", id: "20261219-080000Z-2", startedMs: 1797667200000, centerHz: 0, durationMs: 0, bytes: 0, state: "notStarted", protected: false})
        readonly property var saving: ({root: "/storage/app/files/I-Q captures", id: "20261220-101500Z-3", startedMs: 1797761700000, centerHz: 460125000, durationMs: 125000, bytes: 384001234, state: "complete", protected: false, transferring: true})
        // A selection as the store answers it for the complete capture.
        readonly property var selection: ({selection: 7, id: "20261220-101500Z-3", root: "/storage/app/files/I-Q captures", paths: ["/storage/app/files/I-Q captures/20261220-101500Z-3/dsdneo_20261220_101500Z.iq", "/storage/app/files/I-Q captures/20261220-101500Z-3/dsdneo_20261220_101500Z.iq.json"], names: ["dsdneo_20261220_101500Z.iq", "dsdneo_20261220_101500Z.iq.json"], sizes: [384000000, 1234], mtimeSecs: [1, 2], mtimeNanos: [0, 0], bytes: 384001234, zipBytes: 384120000})

        function item(name) {
            return findChild(loader.item, name);
        }
        function menuAction(name) {
            var menu = item("capturesRowMenu");
            verify(menu.visible, "the row menu is open");
            for (var i = 0; i < menu.actions.length; i++) {
                // As the menu shows it: its label and enabled read now.
                if (menu.actions[i].objectName === name)
                    return Object.assign({}, menu.actions[i], {text: menu.actionText(i), enabled: menu.actionEnabled(i)});
            }
            fail("no action " + name);
        }

        function actionNames() {
            var menu = item("capturesRowMenu");
            verify(menu.visible, "the row menu is open");
            return menu.actions.map(function (action) {
                return action.objectName;
            });
        }
        function choose(name) {
            var menu = item("capturesRowMenu");
            for (var i = 0; i < menu.actions.length; i++) {
                if (menu.actions[i].objectName === name) {
                    menu.activate(i);
                    return;
                }
            }
            fail("no action " + name);
        }
        // The save request the picker waits on, answered by the host.
        function saveRequest() {
            var request = testContext.lastDocumentRequest();
            compare(request.kind, "save");
            compare(request.mime, "application/zip");
            verify(item("capturesSavePicker").visible, "the picker waits");
            return request;
        }
        function pick(reference, inDownloads) {
            testContext.answerDocumentPicked(saveRequest().id, reference, reference.split("/").pop(), inDownloads === true);
        }
        // Save the complete capture into @p reference, as far as the host's call.
        function startSave(reference, inDownloads) {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            item("captureRow0").activate();
            choose("captureActionSave");
            pick(reference, inDownloads);
            compare(fakeHost.saves.length, 1, "the host saves it");
        }

        function init() {
            verify(loader.item !== null);
            fakeStore.selectAnswer = ({});
            fakeStore.selections = [];
            fakeStore.releases = [];
            fakeHost.recordingTransferActive = false;
            fakeHost.recordingTransferBytes = 0;
            fakeHost.recordingTransferTotalBytes = 0;
            fakeHost.saves = [];
            fakeHost.shares = [];
            fakeHost.discards = [];
            fakeHost.cancels = 0;
            fakeHost.savedNames = ({});
            fakeHost.recordingExportSupported = true;
            fakeHost.shareSupported = true;
            loader.item.saveSelection = 0;
            loader.item.saveStarted = false;
            loader.item.unseen = [];
            loader.item.shareSelection = 0;
            loader.item.presentedThisTurn = false;
            loader.item.resultsOpen = false;
            fakeStore.captures = [];
            fakeStore.listed = true;
            fakeStore.usedBytes = 0;
            fakeStore.freeBytes = -1;
            fakeStore.storageAway = false;
            fakeStore.removes = [];
            fakeStore.removeRoots = [];
            loader.item.removeRequest = 0;
            fakeStore.liveBytes = -1;
            fakeStore.liveElapsedMs = 0;
            fakeStore.liveLimitBytes = 0;
            fakeStore.liveLimitReached = false;
            fakeStore.liveStalled = false;
            loader.item.notice = "";
        }
        function cleanup() {
            for (var name of ["capturesRowMenu", "capturesDeleteConfirm"])
                item(name).visible = false;
            item("capturesSavePicker").cancel();
            loader.item.visible = true;
        }

        // First use: say how captures get here, and nothing else.
        function test_empty_state_teaches() {
            verify(item("capturesEmpty").visible);
            compare(item("capturesEmptyDetail").text, "On Listen, open a saved system's More menu and choose Start and record I/Q: it starts the system and saves its RTL-SDR, rtl_tcp or Airspy receiver's raw signal here until you stop listening, to replay later.");
            verify(!item("capturesList").visible && !item("capturesUsage").visible);
            fakeStore.listed = false;
            verify(!item("capturesEmpty").visible, "no empty state before the first listing");
            compare(item("capturesUsage").text, "Counting captures…");
        }

        function test_rows_say_time_centre_length_size_and_state() {
            fakeStore.captures = [recording, complete, interrupted];
            fakeStore.usedBytes = 385201234;
            fakeStore.freeBytes = 12300000000;
            verify(item("capturesList").visible && !item("capturesEmpty").visible);
            compare(item("capturesUsage").text, "367 MiB · 3 captures · 11 GiB free");
            var row = item("captureRow1");
            verify(row.subtitle.indexOf("460.1250 MHz · 2:05 · 366 MiB · Complete") === 0, row.subtitle);
            compare(item("captureRow0").subtitle, "Recording", "no live measure yet: no size");
            compare(item("captureRow2").subtitle, "0 KiB · Did not start: nothing was recorded");
            verify(item("capturesWhere").text.indexOf("/storage/app/files/I-Q captures") > 0);
            // Each row's own folder: one root, or both.
            fakeStore.captures = [Object.assign({}, recording, {root: "/storage/shared/I-Q captures"}),
                                  Object.assign({}, complete, {root: "/storage/app/files/I-Q captures"})];
            verify(item("capturesWhere").text.indexOf("in /storage/shared/I-Q captures and /storage/app/files/I-Q captures.") > 0,
                   item("capturesWhere").text);
        }

        function test_delete_asks_then_deletes_both_files() {
            fakeStore.captures = [complete];
            item("captureRow0").activate();
            var action = menuAction("captureActionDelete");
            verify(action.enabled && action.destructive);
            choose("captureActionDelete");
            var confirm = item("capturesDeleteConfirm");
            verify(confirm.visible);
            compare(findChild(confirm, "confirmMessage").text, "Both of its files, the samples and their description, are deleted from this phone. This can't be undone.");
            findChild(confirm, "confirmActionButton").activate();
            compare(fakeStore.removes, [complete.id]);
            compare(fakeStore.removeRoots, [complete.root], "the row's own root");
            // One at a time: the next Delete waits for this one's answer, so none is lost.
            item("captureRow0").activate();
            action = menuAction("captureActionDelete");
            verify(!action.enabled);
            compare(action.text, "Delete (another delete is under way)");
            item("capturesRowMenu").visible = false;
            loader.item.subject = complete;
            loader.item.deleteConfirmed();
            compare(fakeStore.removes, [complete.id], "no second request while one is out");
            fakeStore.removeFinished(1, {ok: true});
            compare(item("capturesNotice").text, "Capture deleted.");
            item("captureRow0").activate();
            verify(menuAction("captureActionDelete").enabled, "offered again once answered");
        }

        function test_recording_capture_cannot_be_deleted() {
            fakeStore.captures = [recording];
            item("captureRow0").activate();
            var action = menuAction("captureActionDelete");
            verify(!action.enabled, "a protected capture offers no delete");
            compare(action.text, "Delete (recording now)");
        }

        function test_refused_delete_says_why() {
            fakeStore.captures = [complete];
            loader.item.subject = complete;
            loader.item.deleteConfirmed();
            fakeStore.removeFinished(1, {ok: false, error: "protected"});
            compare(item("capturesNotice").text, "That capture isn't finished, and listening is on: it may be the one being written. Stop listening, then delete it.");
            fakeStore.removeFinished(1, {ok: true});
            compare(item("capturesNotice").text, "That capture isn't finished, and listening is on: it may be the one being written. Stop listening, then delete it.",
                    "an answer to no delete of this screen changes nothing");
        }

        // The capture under way reads its time and size from the live measure,
        // in place, without a new listing.
        function test_live_row_moves_with_the_measure() {
            fakeStore.captures = [recording];
            var row = item("captureRow0");
            fakeStore.liveBytes = 3400000;
            fakeStore.liveElapsedMs = 65000;
            compare(row.subtitle, "3.2 MiB · Recording", "no centre or length guessed for a capture not yet read");
            fakeStore.liveBytes = 5600000;
            compare(row.subtitle, "5.3 MiB · Recording");
            compare(item("captureRow0"), row, "the same row, updated in place");
        }

        // At its limit the live row says so, with no length until the
        // finished capture is read; a file that stopped growing below it says
        // no samples are being saved.
        function test_live_row_at_its_limit_and_stalled() {
            fakeStore.captures = [Object.assign({}, recording, {sampleRateHz: 1000000, sampleBytes: 2})];
            var row = item("captureRow0");
            fakeStore.liveLimitBytes = 4000000;
            fakeStore.liveBytes = 4000000;
            fakeStore.liveElapsedMs = 600000;
            fakeStore.liveLimitReached = true;
            compare(row.subtitle, "3.8 MiB · Limit reached: listening goes on, the file is finished when it stops");
            fakeStore.liveElapsedMs = 900000;
            compare(row.subtitle, "3.8 MiB · Limit reached: listening goes on, the file is finished when it stops",
                    "no timer");
            fakeStore.liveLimitReached = false;
            fakeStore.liveBytes = 2000000;
            fakeStore.liveElapsedMs = 1000;
            fakeStore.liveStalled = true;
            compare(row.subtitle, "1.9 MiB · No samples are being saved: the file stopped growing");
            compare(row.subtitleColor, Ui.Theme.alert);
        }

        // A finished capture the decoder ended in its session (a receiver
        // restart, which its sidecar does not record) keeps the reason it gave
        // for this run; the sidecar's own reason comes first.
        function test_end_notice_is_said() {
            fakeStore.captures = [Object.assign({}, complete, {endNotice: "I/Q capture stopped: the receiver restarted"})];
            verify(item("captureRow0").subtitle.indexOf("ended early: I/Q capture stopped: the receiver restarted · Complete") > 0,
                   item("captureRow0").subtitle);
            fakeStore.captures = [Object.assign({}, complete, {endReason: "rate_changed", endNotice: "x"})];
            verify(item("captureRow0").subtitle.indexOf("ended early: x") < 0);
        }

        // Hidden, the screen builds no row; shown again, its rows come back.
        function test_hidden_screen_builds_no_rows() {
            fakeStore.captures = [complete, interrupted];
            verify(item("captureRow1") !== null);
            loader.item.visible = false;
            compare(loader.item.rows.length, 0);
            verify(item("captureRow0") === null, "no delegate while hidden");
            loader.item.visible = true;
            verify(item("captureRow1") !== null);
        }

        // Why it ended: the limit first, then the sidecar's reason, the session's notice, else only "ended early".
        function test_end_reason_precedence() {
            fakeStore.captures = [Object.assign({}, complete, {limitReached: true, endReason: "rate_changed"})];
            var text = item("captureRow0").subtitle;
            verify(text.indexOf("limit reached") > 0 && text.indexOf("ended early") < 0, text);
            fakeStore.captures = [Object.assign({}, complete, {limitReached: true, endedEarly: true,
                                                            endNotice: "I/Q capture stopped: the stream restarted"})];
            text = item("captureRow0").subtitle;
            verify(text.indexOf("limit reached") > 0 && text.indexOf("ended early") < 0, "over a later restart: " + text);
            // A capture at its limit that a later restart ended, before its file is finished: at its limit, no problem.
            fakeStore.captures = [Object.assign({}, complete, {state: "ended", limitReached: true, endedEarly: true,
                                                            endNotice: "I/Q capture stopped: the stream restarted"})];
            text = item("captureRow0").subtitle;
            verify(text.indexOf("Limit reached") >= 0 && text.toLowerCase().indexOf("ended early") < 0, "an ended row at its limit: " + text);
            compare(item("captureRow0").subtitleColor, Ui.Theme.textSubdued, "and no problem");
            fakeStore.captures = [Object.assign({}, complete, {endedEarly: true, endNotice: ""})];
            verify(item("captureRow0").subtitle.indexOf("ended early · Complete") > 0, item("captureRow0").subtitle);
        }

        // A live size that cannot be read shows no size, never 0 KiB.
        function test_unreadable_live_size_shows_none() {
            fakeStore.captures = [recording];
            fakeStore.liveBytes = -1;
            compare(item("captureRow0").subtitle, "Recording");
        }

        // The live row's size moves every second on screen; its description keeps the readings' pace, and the
        // limit is heard at once.
        function test_live_row_description_is_paced() {
            fakeStore.captures = [recording];
            var row = item("captureRow0");
            fakeStore.liveBytes = 3400000;
            tryVerify(function () { return row.Accessible.description.indexOf("3.2 MiB") >= 0; }, 3000, row.Accessible.description);
            fakeStore.liveBytes = 5600000;
            compare(row.subtitle, "5.3 MiB · Recording", "the screen is live");
            verify(row.Accessible.description.indexOf("3.2 MiB") >= 0, "the description waits for its period");
            fakeStore.liveLimitBytes = 5600000;
            fakeStore.liveLimitReached = true;
            tryVerify(function () { return row.Accessible.description.indexOf("Limit reached") >= 0; }, 3000,
                      "the limit is heard at once");
        }

        // A finalized capture that ended before its stream says why.
        function test_finalized_end_reason_is_said() {
            fakeStore.captures = [Object.assign({}, complete, {endReason: "rate_changed"})];
            verify(item("captureRow0").subtitle.indexOf("ended early: the receiver's sample rate changed · Complete") > 0,
                   item("captureRow0").subtitle);
            fakeStore.captures = [Object.assign({}, complete, {endReason: "other_reason"})];
            verify(item("captureRow0").subtitle.indexOf("ended early (other_reason)") > 0);
        }

        // A capture the decoder ended inside its session reads ended, kept
        // until listening stops; a deletion of an unfinished one says why.
        function test_ended_capture_is_not_starting() {
            fakeStore.captures = [{id: "20261220-103000Z-4", startedMs: 1797762600000, centerHz: 460125000, durationMs: 0,
                                   bytes: 1200000, state: "ended", protected: true}];
            compare(item("captureRow0").subtitle, "1.1 MiB · Ended early: finished when listening stops");
            item("captureRow0").activate();
            var action = menuAction("captureActionDelete");
            verify(!action.enabled);
            compare(action.text, "Delete (stop listening first)");
        }

        // A reservation whose start is under way (no session to stop yet) says so, here and when a delete is refused.
        function test_pending_capture_says_its_start_is_under_way() {
            fakeStore.captures = [{id: "20261220-103000Z-5", startedMs: 1797762600000, centerHz: 0, durationMs: 0,
                                   bytes: 0, state: "pending", protected: true}];
            item("captureRow0").activate();
            var action = menuAction("captureActionDelete");
            verify(!action.enabled);
            compare(action.text, "Delete (its start is under way)");
            item("capturesRowMenu").visible = false;
            loader.item.removeRequest = 7;
            fakeStore.removeFinished(7, {ok: false, error: "starting"});
            compare(loader.item.notice, "That capture's start is still under way. Delete it once listening has started or the start was refused.");
        }

        // Losses the finished sidecar counts are said on the row, apart.
        function test_final_drops_are_said() {
            fakeStore.captures = [Object.assign({}, complete, {captureDrops: 2000000, ringDrops: 3})];
            var row = item("captureRow0");
            verify(row.subtitle.indexOf("1.9 MiB not written") > 0, row.subtitle);
            verify(row.subtitle.indexOf("input drop") < 0, "the stream's own ring counter is not the capture's: " + row.subtitle);
            compare(row.subtitleColor, Ui.Theme.alert, "the capture's own loss is a problem");
            fakeStore.captures = [Object.assign({}, complete, {ringDrops: 3})];
            compare(item("captureRow0").subtitleColor, Ui.Theme.textSubdued, "the stream's ring drops alone are not");
        }

        // A live row seen at its limit stays at it when a later size cannot be read: never "limit reached · Recording",
        // and never stalled.
        function test_live_row_keeps_its_limit_on_an_unreadable_size() {
            fakeStore.captures = [Object.assign({}, recording, {limitReached: true})];
            fakeStore.liveBytes = -1;
            fakeStore.liveLimitReached = false;
            fakeStore.liveStalled = true;
            var text = item("captureRow0").subtitle;
            compare(text, "Limit reached: listening goes on, the file is finished when it stops");
            compare(item("captureRow0").subtitleColor, Ui.Theme.textSubdued);
        }

        // Hiding the screen closes what it asked, so nothing stays armed for a stale row.
        function test_hiding_closes_menu_and_confirmation() {
            fakeStore.captures = [complete];
            item("captureRow0").activate();
            verify(item("capturesRowMenu").visible);
            loader.item.visible = false;
            loader.item.visible = true;
            verify(!item("capturesRowMenu").visible, "the menu went with the screen");
            loader.item.askDelete(complete);
            verify(item("capturesDeleteConfirm").visible);
            loader.item.visible = false;
            verify(!item("capturesDeleteConfirm").visible && loader.item.subject === null, "so did the confirmation");
            loader.item.visible = true;
            loader.item.deleteConfirmed();
            compare(fakeStore.removes, [], "a stale confirmation deletes nothing");
        }

        function test_storage_away_is_said() {
            fakeStore.storageAway = true;
            verify(item("capturesAway").visible);
        }

        // A complete capture is saved as one ZIP or shared; nothing else is.
        function test_complete_row_offers_save_share_and_delete() {
            fakeStore.captures = [complete];
            item("captureRow0").activate();
            compare(actionNames(), ["captureActionSave", "captureActionShare", "captureActionDelete"]);
            var save = menuAction("captureActionSave");
            compare(save.text, "Save as ZIP…");
            verify(save.enabled);
            compare(menuAction("captureActionShare").text, "Share…");
            verify(menuAction("captureActionShare").enabled);
        }

        function test_other_rows_offer_only_delete_data() {
            return [
                {tag: "did not start", row: interrupted},
                {tag: "recording", row: recording},
                {tag: "interrupted", row: {root: "/storage/app/files/I-Q captures", id: "20261219-090000Z-5", startedMs: 1797670800000, centerHz: 460125000, durationMs: 1000, bytes: 9000, state: "interrupted", protected: false}},
                {tag: "partial", row: {root: "/storage/app/files/I-Q captures", id: "20261219-100000Z-6", startedMs: 1797674400000, centerHz: 0, durationMs: 0, bytes: 9000, state: "partial", protected: false}},
                {tag: "unchecked", row: {root: "/storage/app/files/I-Q captures", id: "20261219-110000Z-7", startedMs: 1797678000000, centerHz: 460125000, durationMs: 0, bytes: 90000000, state: "unchecked", protected: false}},
                {tag: "ended", row: {root: "/storage/app/files/I-Q captures", id: "20261219-120000Z-8", startedMs: 1797681600000, centerHz: 460125000, durationMs: 0, bytes: 9000, state: "ended", protected: true}}
            ];
        }
        function test_other_rows_offer_only_delete(data) {
            fakeStore.captures = [data.row];
            item("captureRow0").activate();
            compare(actionNames(), ["captureActionDelete"]);
        }

        function test_without_a_zip_writer_or_share_neither_is_offered() {
            fakeHost.recordingExportSupported = false;
            fakeHost.shareSupported = false;
            fakeStore.captures = [complete];
            item("captureRow0").activate();
            compare(actionNames(), ["captureActionDelete"]);
        }

        function test_a_capture_being_saved_cannot_be_deleted() {
            fakeStore.captures = [saving];
            item("captureRow0").activate();
            var action = menuAction("captureActionDelete");
            verify(!action.enabled);
            compare(action.text, "Delete (saving now)");
        }

        // Save selects the pair first, then asks where, then hands both to the host.
        function test_save_selects_picks_and_saves() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            item("captureRow0").activate();
            choose("captureActionSave");
            compare(fakeStore.selections, [{root: complete.root, id: complete.id, zip: true}]);
            compare(saveRequest().name, "dsdneo_20261220_101500Z.zip");
            pick("content://picked/capture.zip");
            compare(fakeHost.saves, [{selection: 7, reference: "content://picked/capture.zip"}]);
            compare(fakeStore.releases, [], "the host's end lets the pair go, not the screen");
        }

        // The save running shows its progress, the way out, and its end.
        function test_save_progress_and_cancel() {
            startSave("content://picked/capture.zip");
            fakeHost.recordingTransferTotalBytes = 384001234;
            fakeHost.recordingTransferBytes = 120000000;
            var panel = item("capturesSaveProgress");
            verify(panel.visible);
            // In the binary units the capture limit and the list use, never decimal MB.
            compare(item("capturesSaveText").text, "Saving… 114 MiB of 366 MiB");
            fakeHost.recordingTransferTotalBytes = 3 * 1073741824;
            fakeHost.recordingTransferBytes = 1073741824 + 536870912;
            compare(item("capturesSaveText").text, "Saving… 1.5 GiB of 3 GiB");
            var cancel = item("capturesCancelSave");
            compare(cancel.text, "Cancel save");
            cancel.activate();
            compare(fakeHost.cancels, 1);
            fakeHost.recordingTransferActive = false;
            fakeHost.captureTransferFinished(7, 2);
            compare(item("capturesNotice").text, "Save cancelled.");
            verify(!panel.visible);
            compare(loader.item.saveSelection, 0);
        }

        function test_save_results_data() {
            return [
                {tag: "done", result: 0, text: "Capture saved.", problem: false},
                {tag: "failed", result: 1, text: "The capture couldn't be saved. Try another location.", problem: true},
                {tag: "cancelled", result: 2, text: "Save cancelled.", problem: false},
                {tag: "missing", result: 3, text: "One of the capture's files is gone, so nothing was saved.", problem: true},
                {tag: "busy", result: 4, text: "Another save or export is running. Try again when it finishes.", problem: true},
                {tag: "unsupported", result: 5, text: "This device can't save captures as a ZIP.", problem: true},
                {tag: "changed", result: 6, text: "The capture changed while it was saved, so nothing was kept. Save it again.", problem: true},
                {tag: "too large", result: 7, text: "This capture is 4 GiB or more, too large for one ZIP. Share its two files instead.", problem: true},
                {tag: "incomplete", result: 8, text: "The capture couldn't be saved, and the file you picked may be incomplete or gone.", problem: true}
            ];
        }
        function test_save_results(data) {
            startSave("content://picked/capture.zip");
            fakeHost.captureTransferFinished(8, 0);
            compare(item("capturesNotice").text, "", "another selection's end is not this screen's");
            fakeHost.recordingTransferActive = false;
            fakeHost.captureTransferFinished(7, data.result);
            compare(item("capturesNotice").text, data.text);
            compare(loader.item.noticeProblem, data.problem);
            compare(item("capturesNotice").Accessible.role, data.problem ? Accessible.AlertMessage : Accessible.StaticText);
        }

        // With no save picker the ZIP went to Download/DSD-neo, and says its
        // name, read out too: it is said nowhere else.
        function test_save_to_downloads_names_the_file() {
            fakeHost.savedNames = ({"content://media/downloads/9": "dsdneo_20261220_101500Z (1).zip"});
            startSave("content://media/downloads/9", true);
            var said = loader.item.announcements;
            fakeHost.captureTransferFinished(7, 0);
            var text = "Saved the capture to Download/DSD-neo as dsdneo_20261220_101500Z (1).zip.";
            compare(item("capturesNotice").text, text);
            compare(loader.item.announcements, said + 1, "read out once");
            compare(loader.item.announced, text);
            verify(!loader.item.noticeProblem);
        }

        // Any transfer running (here a call recording export) refuses Save
        // before anything is selected or a picker opens.
        function test_save_refused_while_another_transfer_runs() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            fakeHost.recordingTransferActive = true;
            var before = testContext.lastDocumentRequest().id;
            item("captureRow0").activate();
            choose("captureActionSave");
            compare(item("capturesNotice").text, "Another save or export is running. Try again when it finishes.");
            compare(fakeStore.selections, [], "nothing is selected");
            compare(testContext.lastDocumentRequest().id, before, "no picker asks");
            verify(!item("capturesSaveProgress").visible, "another transfer's progress is not shown as a save");
        }

        // While the picker asks, a transfer that starts elsewhere is not this
        // screen's: no progress and no Cancel until the host took its save.
        function test_progress_and_cancel_are_for_its_own_save_only() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            item("captureRow0").activate();
            choose("captureActionSave");
            verify(item("capturesSavePicker").visible);
            fakeHost.recordingTransferActive = true; // a call recording export began meanwhile
            verify(!item("capturesSaveProgress").visible, "not this screen's transfer");
            fakeHost.recordingTransferActive = false;
            pick("content://picked/capture.zip");
            verify(item("capturesSaveProgress").visible, "the host took this screen's save");
        }

        // A save that ends while the screen is hidden is kept for Settings'
        // Manage I/Q captures row, then said (and read out) when the screen
        // shows again.
        function test_save_ended_while_hidden_is_said_on_return() {
            startSave("content://picked/capture.zip");
            loader.item.visible = false;
            fakeHost.recordingTransferActive = false;
            fakeHost.captureTransferFinished(7, 6);
            var text = "The capture changed while it was saved, so nothing was kept. Save it again.";
            compare(loader.item.unseenNotice, text, "kept while hidden");
            verify(loader.item.unseenProblem);
            var said = loader.item.announcements;
            loader.item.visible = true;
            tryCompare(item("capturesNotice"), "text", text, 2000, "said on return");
            compare(loader.item.announced, text);
            verify(loader.item.announcements > said);
            compare(loader.item.unseenNotice, "", "and no longer pending");
        }

        function test_save_refused_before_the_picker_data() {
            return [
                {tag: "too large", error: "tooLarge", text: "This capture is 4 GiB or more, too large for one ZIP. Share its two files instead."},
                {tag: "protected", error: "protected", text: "That capture is in use: a start is about to record into it."},
                {tag: "changed", error: "changed", text: "That capture changed since the list was read. Try again."},
                {tag: "missing", error: "missing", text: "That capture is gone already."},
                {tag: "deleting", error: "deleting", text: "That capture is being deleted."},
                {tag: "state", error: "state", text: "Only a complete capture can be saved or shared."}
            ];
        }
        function test_save_refused_before_the_picker(data) {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = ({ok: false, error: data.error});
            var before = testContext.lastDocumentRequest().id;
            item("captureRow0").activate();
            choose("captureActionSave");
            compare(item("capturesNotice").text, data.text);
            verify(loader.item.noticeProblem);
            compare(testContext.lastDocumentRequest().id, before, "no picker asks");
            compare(fakeHost.saves, []);
        }

        // A picker dismissed, or a screen closed while it asks, lets the pair go.
        function test_save_picker_dismissed_lets_the_pair_go() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            item("captureRow0").activate();
            choose("captureActionSave");
            item("capturesSavePicker").cancel();
            compare(fakeStore.releases, [7]);
            compare(loader.item.saveSelection, 0);
            item("captureRow0").activate();
            choose("captureActionSave");
            loader.item.visible = false;
            compare(fakeStore.releases, [7, 7], "closing the screen dismisses the picker");
            compare(fakeHost.saves, []);
        }

        // Progress, Cancel and the result stay in view above the list, however
        // far it is scrolled.
        function test_progress_and_result_stay_in_view_when_scrolled() {
            var many = [];
            for (var i = 0; i < 40; i++)
                many.push(Object.assign({}, complete, {id: "20261220-101500Z-" + (100 + i)}));
            fakeStore.captures = many;
            fakeStore.selectAnswer = selection;
            var scroll = item("capturesScroll");
            tryVerify(function () { return scroll.contentHeight > scroll.height; }, 2000, "the list scrolls");
            scroll.contentY = scroll.contentHeight - scroll.height;
            findChild(loader.item, "captureRow39").activate();
            choose("captureActionSave");
            pick("content://picked/capture.zip");
            var panel = item("capturesSaveProgress");
            verify(panel.visible);
            verify(findChild(scroll, "capturesSaveProgress") === null, "not inside the scrolling list");
            var at = panel.mapToItem(loader.item, 0, 0);
            verify(at.y >= 0 && at.y + panel.height <= loader.item.height, "the progress is in view: " + at.y);
            var cancel = item("capturesCancelSave");
            var cancelAt = cancel.mapToItem(loader.item, 0, 0);
            verify(cancelAt.y >= 0 && cancelAt.y + cancel.height <= loader.item.height, "and so is Cancel");
            fakeHost.recordingTransferActive = false;
            fakeHost.captureTransferFinished(7, 1);
            var notice = item("capturesNotice");
            verify(notice.visible && findChild(scroll, "capturesNotice") === null);
            var noticeAt = notice.mapToItem(loader.item, 0, 0);
            verify(noticeAt.y >= 0 && noticeAt.y + notice.height <= loader.item.height, "the result is in view");
        }

        // A short window with large text: the save's controls and notice take
        // at most half the room below the header and scroll there on their
        // own; the list keeps the rest, and Cancel can be reached.
        function test_compact_window_keeps_the_list_and_cancel_in_reach() {
            harness.width = 320;
            harness.height = 200;
            Ui.Theme.fontScale = 1.6;
            try {
                startSave("content://picked/capture.zip");
                loader.item.say("The capture couldn't be saved. Try another location.", true);
                var pinned = item("capturesPinned");
                var scroll = item("capturesScroll");
                tryVerify(function () { return pinned.contentHeight > pinned.height; }, 2000, "the pinned part scrolls on its own");
                verify(scroll.height > 0, "the list keeps room: " + scroll.height);
                verify(pinned.height <= loader.item.height / 2, "the pinned part takes at most half");
                var cancel = item("capturesCancelSave");
                // Scrolled to, as a finger or TalkBack would.
                pinned.contentY = Math.min(cancel.mapToItem(pinned.contentItem, 0, 0).y, pinned.contentHeight - pinned.height);
                var at = cancel.mapToItem(pinned, 0, 0);
                verify(at.y >= 0 && at.y < pinned.height, "Cancel is reachable in the pinned part: " + at.y);
            } finally {
                Ui.Theme.fontScale = 1.0;
                harness.width = 420;
                harness.height = 900;
            }
        }

        // The open menu's Delete follows the row: a save that ends while the
        // menu is open enables it in place, with its own label.
        function test_open_menu_follows_the_transfer() {
            fakeStore.captures = [saving];
            item("captureRow0").activate();
            var menu = item("capturesRowMenu");
            var index = actionNames().indexOf("captureActionDelete");
            verify(!menu.actionEnabled(index));
            compare(menu.actionText(index), "Delete (saving now)");
            fakeStore.captures = [complete]; // the save ended: the store let it go
            verify(menu.actionEnabled(index), "enabled in place");
            compare(menu.actionText(index), "Delete capture");
        }

        // One share at a time: a second waits for the first offer's answer.
        function test_one_share_at_a_time() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            item("captureRow0").activate();
            choose("captureActionShare");
            compare(fakeHost.shares.length, 1);
            item("captureRow0").activate();
            choose("captureActionShare");
            compare(item("capturesNotice").text, "A share is still opening. Try again once it has.");
            compare(fakeStore.selections.length, 1, "nothing more is selected");
            fakeHost.captureShareFinished(7, false);
            compare(item("capturesNotice").text, "The capture couldn't be shared. Try again, or save it as a ZIP.", "the first share's answer is still said");
        }

        // Results that land under the row menu are kept, and all said once it
        // closes: none overwrites another.
        function test_results_under_a_menu_are_kept_and_all_said() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            // A share waiting on the platform, and a save running.
            item("captureRow0").activate();
            choose("captureActionShare");
            item("captureRow0").activate();
            choose("captureActionSave");
            pick("content://picked/capture.zip");
            item("captureRow0").activate(); // the menu covers the notice now
            verify(!loader.item.noticeReachable);
            fakeHost.captureShareFinished(7, false);
            fakeHost.captureTransferFinished(7, 3);
            compare(loader.item.unseen.length, 2, "both kept under the menu");
            item("capturesRowMenu").cancel();
            tryVerify(function () { return loader.item.unseen.length === 0; }, 2000);
            var text = item("capturesNotice").text;
            verify(text.indexOf("The capture couldn't be shared.") === 0 && text.indexOf("One of the capture's files is gone") > 0, text);
            compare(loader.item.announced, text, "read out together");
            compare(loader.item.unseen.length, 0);
        }

        // A result kept under the menu outlives the action chosen there: a
        // Share that starts does not clear it, a refusal is said after it, and
        // a confirmation that opens keeps it waiting until it closes.
        function test_results_under_a_menu_outlive_its_action() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            var gone = "One of the capture's files is gone, so nothing was saved.";
            item("captureRow0").activate();
            loader.item.report(gone, true, false);
            compare(loader.item.unseen.length, 1, "kept under the menu");
            choose("captureActionShare");
            compare(fakeHost.shares.length, 1, "the share starts");
            tryCompare(item("capturesNotice"), "text", gone, 2000, "the result is said once the share has started");
            compare(loader.item.unseen.length, 0);
            fakeHost.captureShareFinished(7, true);

            fakeStore.selectAnswer = ({ok: false, error: "protected"});
            item("captureRow0").activate();
            loader.item.report(gone, true, false);
            choose("captureActionShare");
            tryCompare(item("capturesNotice"), "text", gone + " That capture is in use: a start is about to record into it.", 2000, "the result, then the refusal");

            item("captureRow0").activate();
            loader.item.report(gone, true, false);
            choose("captureActionDelete");
            verify(item("capturesDeleteConfirm").visible, "the confirmation opens");
            wait(50);
            compare(loader.item.unseen.length, 1, "still kept under the confirmation");
            item("capturesDeleteConfirm").visible = false;
            tryCompare(item("capturesNotice"), "text", gone, 2000, "said once it closes");
        }

        // Results said in a turn are not cleared by an action started in it.
        function test_an_action_in_the_same_turn_keeps_a_presented_result() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            var gone = "One of the capture's files is gone, so nothing was saved.";
            loader.item.unseen = [{text: gone, problem: true}];
            loader.item.presentUnseen(loader.item.sayings);
            loader.item.beginShare(complete);
            compare(fakeHost.shares.length, 1);
            compare(item("capturesNotice").text, gone, "the share kept it");
            wait(50);
            loader.item.beginShare(complete);
            compare(item("capturesNotice").text, "A share is still opening. Try again once it has.", "a later turn's action says its own");
        }

        // A listing that changed the row a menu or confirmation shows closes
        // it, so nothing acts on another pair than the one shown.
        function test_a_changed_row_closes_its_menu_and_confirmation() {
            fakeStore.captures = [complete, interrupted];
            item("captureRow0").activate();
            fakeStore.rowChanged(interrupted.root, interrupted.id);
            verify(item("capturesRowMenu").visible, "another row's change leaves it");
            fakeStore.rowChanged("/storage/other/IQ-captures", complete.id);
            verify(item("capturesRowMenu").visible, "so does another root's row of that name");
            fakeStore.rowChanged(complete.root, complete.id);
            verify(!item("capturesRowMenu").visible, "its own row's change closes it");
            item("captureRow0").activate();
            choose("captureActionDelete");
            verify(item("capturesDeleteConfirm").visible);
            fakeStore.rowChanged(complete.root, complete.id);
            verify(!item("capturesDeleteConfirm").visible && loader.item.subject === null, "and the confirmation");
            loader.item.deleteConfirmed();
            compare(fakeStore.removes, [], "nothing is deleted");
        }

        // Results that end together while the notice can be read are all
        // shown, oldest first, and each read out, in either order.
        function test_results_that_end_together_are_all_shown_data() {
            return [{tag: "save first", saveFirst: true}, {tag: "share first", saveFirst: false}];
        }
        function test_results_that_end_together_are_all_shown(data) {
            fakeStore.captures = [complete];
            verify(loader.item.noticeReachable);
            var incomplete = "The capture couldn't be saved, and the file you picked may be incomplete or gone.";
            var unshared = "The capture couldn't be shared. Try again, or save it as a ZIP.";
            loader.item.saveSelection = 7;
            loader.item.saveStarted = true;
            loader.item.shareSelection = 8;
            var said = loader.item.announcements;
            if (data.saveFirst) {
                fakeHost.captureTransferFinished(7, 8);
                fakeHost.captureShareFinished(8, false);
            } else {
                fakeHost.captureShareFinished(8, false);
                fakeHost.captureTransferFinished(7, 8);
            }
            var both = data.saveFirst ? incomplete + " " + unshared : unshared + " " + incomplete;
            compare(item("capturesNotice").text, both, "both shown");
            verify(loader.item.noticeProblem);
            compare(loader.item.announcements, said + 2, "each read out");
            item("captureRow0").activate(); // the next action: the next result starts afresh
            item("capturesRowMenu").cancel();
            loader.item.report(unshared, true, false);
            tryCompare(item("capturesNotice"), "text", unshared, 2000);
        }

        // A delete confirmed while a save result waits under its confirmation:
        // the delete's outcome joins the save's result, whichever lands first.
        function test_a_delete_outcome_joins_a_waiting_result_data() {
            return [{tag: "outcome first", outcomeFirst: true}, {tag: "outcome after", outcomeFirst: false}];
        }
        function test_a_delete_outcome_joins_a_waiting_result(data) {
            fakeStore.captures = [complete, interrupted];
            var incomplete = "The capture couldn't be saved, and the file you picked may be incomplete or gone.";
            loader.item.askDelete(interrupted);
            verify(item("capturesDeleteConfirm").visible);
            loader.item.report(incomplete, true, false);
            compare(loader.item.unseen.length, 1, "kept under the confirmation");
            item("capturesDeleteConfirm").visible = false;
            loader.item.deleteConfirmed();
            var request = fakeStore.removes.length; // what remove() answered
            if (data.outcomeFirst) {
                fakeStore.removeFinished(request, {ok: true});
                tryCompare(item("capturesNotice"), "text", "Capture deleted. " + incomplete, 2000);
            } else {
                tryCompare(item("capturesNotice"), "text", incomplete, 2000);
                fakeStore.removeFinished(request, {ok: true});
                compare(item("capturesNotice").text, incomplete + " Capture deleted.");
            }
            verify(loader.item.noticeProblem, "the problem still shows as one");
        }

        // A second Save while one runs says so and selects nothing.
        function test_one_save_at_a_time() {
            startSave("content://picked/capture.zip");
            item("captureRow0").activate();
            choose("captureActionSave");
            compare(item("capturesNotice").text, "A save is running. Save again when it finishes.");
            compare(fakeStore.selections.length, 1);
        }

        // Share selects the pair (no ZIP limit) and hands both files to the host.
        function test_share_hands_both_files_over() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = selection;
            item("captureRow0").activate();
            choose("captureActionShare");
            compare(fakeStore.selections, [{root: complete.root, id: complete.id, zip: false}]);
            compare(fakeHost.shares.length, 1);
            compare(fakeHost.shares[0].selection, 7);
            verify(fakeHost.shares[0].title.indexOf("I/Q capture") === 0, fakeHost.shares[0].title);
            fakeHost.captureShareFinished(7, true);
            compare(item("capturesNotice").text, "", "a share that started needs no word");
            loader.item.shareSelection = 7;
            fakeHost.captureShareFinished(7, false);
            compare(item("capturesNotice").text, "The capture couldn't be shared. Try again, or save it as a ZIP.");
            verify(loader.item.noticeProblem);
        }

        function test_share_refused_says_why() {
            fakeStore.captures = [complete];
            fakeStore.selectAnswer = ({ok: false, error: "protected"});
            item("captureRow0").activate();
            choose("captureActionShare");
            compare(item("capturesNotice").text, "That capture is in use: a start is about to record into it.");
            compare(fakeHost.shares, []);
        }

        function test_delete_refused_while_saving() {
            fakeStore.captures = [complete];
            loader.item.subject = complete;
            loader.item.deleteConfirmed();
            fakeStore.removeFinished(1, {ok: false, error: "busy"});
            compare(item("capturesNotice").text, "That capture is being saved or shared. Delete it once that ends.");
        }

        // D4: a saved or shared capture names the receiver it came from.
        function test_where_says_what_a_capture_names() {
            fakeStore.captures = [complete];
            var text = item("capturesWhere").text;
            verify(text.indexOf("/storage/app/files/I-Q captures") > 0, text);
            verify(text.indexOf("A saved or shared capture keeps that description, which names the receiver it came from: the dongle's serial number, or the rtl_tcp server's host and port.") > 0, text);
        }

        function test_opening_lists_again() {
            var before = fakeStore.refreshes;
            loader.item.visible = false;
            loader.item.visible = true;
            verify(fakeStore.refreshes > before);
        }
    }
}
