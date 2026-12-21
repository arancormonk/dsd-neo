// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Issue #940: Settings → Manage I/Q captures. The store is a fake with the
// capture store's readings; a case sets them and reads back the deletes the
// screen asked for.
Item {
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
        property int refreshes: 0
        property var removes: []
        signal removeFinished(int id, var result)
        function refresh() {
            refreshes += 1;
        }
        function remove(id) {
            removes = removes.concat([id]);
            return removes.length;
        }
    }

    Loader {
        id: loader
        anchors.fill: parent
        source: uiDir + "/CapturesScreen.qml"
        onLoaded: item.store = fakeStore
    }

    TestCase {
        name: "CapturesScreen"
        when: windowShown

        // 2026-12-20 10:15:00 UTC.
        readonly property var complete: ({id: "20261220-101500Z-3", startedMs: 1797761700000, centerHz: 460125000, durationMs: 125000, bytes: 384001234, state: "complete", protected: false, limitReached: false})
        readonly property var recording: ({id: "20261220-103000Z-4", startedMs: 1797762600000, centerHz: 460125000, durationMs: 0, bytes: 1200000, state: "recording", protected: true})
        readonly property var interrupted: ({id: "20261219-080000Z-2", startedMs: 1797667200000, centerHz: 0, durationMs: 0, bytes: 0, state: "notStarted", protected: false})

        function item(name) {
            return findChild(loader.item, name);
        }
        function menuAction(name) {
            var menu = item("capturesRowMenu");
            verify(menu.visible, "the row menu is open");
            for (var i = 0; i < menu.actions.length; i++) {
                if (menu.actions[i].objectName === name)
                    return menu.actions[i];
            }
            fail("no action " + name);
        }

        function init() {
            verify(loader.item !== null);
            fakeStore.captures = [];
            fakeStore.listed = true;
            fakeStore.usedBytes = 0;
            fakeStore.freeBytes = -1;
            fakeStore.storageAway = false;
            fakeStore.removes = [];
            loader.item.notice = "";
        }
        function cleanup() {
            for (var name of ["capturesRowMenu", "capturesDeleteConfirm"])
                item(name).visible = false;
        }

        // First use: say how captures get here, and nothing else.
        function test_empty_state_teaches() {
            verify(item("capturesEmpty").visible);
            compare(item("capturesEmptyDetail").text, "While a saved system plays from an RTL-SDR, rtl_tcp or Airspy receiver, open Radio and turn on Record I/Q. The receiver's raw signal is saved here, to replay later.");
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
            compare(item("capturesUsage").text, "385 MB · 3 captures · 12 GB free");
            var row = item("captureRow1");
            verify(row.subtitle.indexOf("460.1250 MHz · 2:05 · 384 MB · Complete") === 0, row.subtitle);
            compare(item("captureRow0").subtitle, "460.1250 MHz · 1.2 MB · Recording");
            compare(item("captureRow2").subtitle, "0 kB · Did not start: nothing was recorded");
            verify(item("capturesWhere").text.indexOf("/storage/app/files/I-Q captures") > 0);
        }

        function test_delete_asks_then_deletes_both_files() {
            fakeStore.captures = [complete];
            item("captureRow0").activate();
            var action = menuAction("captureActionDelete");
            verify(action.enabled && action.destructive);
            item("capturesRowMenu").activate(0);
            var confirm = item("capturesDeleteConfirm");
            verify(confirm.visible);
            compare(findChild(confirm, "confirmMessage").text, "Both of its files, the samples and their description, are deleted from this phone. This can't be undone.");
            findChild(confirm, "confirmActionButton").activate();
            compare(fakeStore.removes, [complete.id]);
            fakeStore.removeFinished(1, {ok: true});
            compare(item("capturesNotice").text, "Capture deleted.");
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
            compare(item("capturesNotice").text, "That capture is in use: it is recording, or about to. Stop it first.");
            fakeStore.removeFinished(1, {ok: true});
            compare(item("capturesNotice").text, "That capture is in use: it is recording, or about to. Stop it first.",
                    "an answer to no delete of this screen changes nothing");
        }

        function test_storage_away_is_said() {
            fakeStore.storageAway = true;
            verify(item("capturesAway").visible);
        }

        function test_opening_lists_again() {
            var before = fakeStore.refreshes;
            loader.item.visible = false;
            loader.item.visible = true;
            verify(fakeStore.refreshes > before);
        }
    }
}
