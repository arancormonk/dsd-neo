// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

Item {
    width: 420
    height: 900

    Loader {
        id: loader
        active: false
        source: uiDir + "/Main.qml"
    }
    Component.onCompleted: {
        testContext.useLifecycleHost(true);
        loader.active = true;
    }

    SignalSpy {
        id: historyCleared
        target: callHistory
        // A clear removes every row; nothing else in these cases removes one.
        signalName: "rowsRemoved"
    }
    SignalSpy {
        id: confirmed
        signalName: "confirmed"
    }
    SignalSpy {
        id: cancelled
        signalName: "cancelled"
    }

    TestCase {
        name: "BackModals"
        when: windowShown && loader.status === Loader.Ready
        property var app: loader.item
        property bool oldOnboarding: false
        property bool oldAutoStart: false
        property bool oldBackgroundListening: false

        function visualChild(root, predicate) {
            if (predicate(root))
                return root;
            var children = root.contentItem ? [root.contentItem] : root.children || [];
            for (var child of children) {
                var found = visualChild(child, predicate);
                if (found)
                    return found;
            }
            return null;
        }
        function item(name, root) {
            var found = findChild(root || app, name);
            verify(found !== null, name + " exists");
            return found;
        }
        function tap(button) {
            verify(waitForPolish(app.contentItem));
            waitForRendering(button);
            mouseClick(button, button.width / 2, button.height / 2);
        }
        function init() {
            // A control that opens a modal while it has the focus keeps its tab
            // stop until the modal takes the focus; Qt warns when it does not.
            failOnWarning(/activeFocusOnTab/);
            testContext.useLifecycleHost(true);
            oldOnboarding = prefs.onboardingDone;
            oldAutoStart = prefs.autoStartOnAttach;
            oldBackgroundListening = prefs.backgroundListening;
            prefs.onboardingDone = true;
            prefs.autoStartOnAttach = false;
            prefs.backgroundListening = false;
            app.currentTab = 0;
            app.sessionDestination = "";
            app.startError = "";
            while (savedSystems.count)
                savedSystems.remove(0);
            savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "851.5"});
            callHistory.clearAll();
            callHistory.push("TODAY");
            confirmed.target = null;
            cancelled.target = null;
            historyCleared.clear();
            app.requestActivate();
            tryCompare(app, "active", true);
            tryCompare(item("homeScreen"), "enabled", true);
            item("homeScreen").showSection("systems");
            item("dongleScrollBody").contentY = 0;
            wait(200); // Wait for the idle shell's opacity transition.
        }
        function cleanup() {
            for (var modal of Ui.Navigation.modals.slice())
                modal.visible = false;
            var management = visualChild(item("homeScreen"), function (entry) {
                return entry.systemName === "County radio";
            });
            if (management)
                management.visible = false;
            app.wizardOpen = false;
            app.licensesOpen = false;
            app.radioReferenceAccountOpen = false;
            app.scanListOpen = false;
            app.spectrumOpen = false;
            app.talkgroupsOpen = false;
            app.diagnosticsOpen = false;
            app.exploreSetupOpen = false;
            testContext.setRadioReference("available", false);
            testContext.setMetric("radioInput", false);
            while (scanLists.count)
                scanLists.remove(0);
            app.sessionDestination = "";
            app.currentTab = 0;
            app.width = 420;
            app.height = 900;
            prefs.onboardingDone = oldOnboarding;
            prefs.autoStartOnAttach = oldAutoStart;
            prefs.backgroundListening = oldBackgroundListening;
            prefs.lastStartedKind = "";
            prefs.lastStartedUid = "";
            prefs.compactView = false;
            testContext.setScanTestUsb(false, false);
            testContext.useLifecycleHost(false);
            while (savedSystems.count)
                savedSystems.remove(0);
            callHistory.clearAll();
            confirmed.target = null;
            cancelled.target = null;
        }
        function openManage() {
            // The cards follow a change to the saved systems on the next turn.
            wait(0);
            var opener = null;
            tryVerify(function () {
                opener = visualChild(item("homeScreen"), function (entry) {
                    return entry.icon === "more" && entry.accessibleName === "More options for County radio" && entry.visible;
                });
                return opener !== null;
            }, 1000, "County radio's More");
            opener.forceActiveFocus();
            tap(opener);
            var sheet = visualChild(item("homeScreen"), function (entry) {
                return entry.systemName === "County radio";
            });
            verify(sheet !== null);
            tryCompare(sheet, "visible", true);
            return {sheet: sheet, opener: opener};
        }
        function openRemove() {
            var management = openManage();
            var count = savedSystems.count;
            var remove = visualChild(management.sheet, function (entry) {
                return entry.text === "Remove…" && typeof entry.clicked === "function";
            });
            verify(remove !== null);
            tap(remove);
            compare(savedSystems.count, count, "Remove asks before changing saved systems");
            var sheet = item("removeSystemConfirm");
            tryCompare(sheet, "visible", true);
            verify(!management.sheet.visible);
            confirmed.target = sheet;
            cancelled.target = sheet;
            confirmed.clear();
            cancelled.clear();
            return {sheet: sheet, opener: management.opener};
        }
        function openHistory(session) {
            app.currentTab = 1;
            if (session) {
                app.startSystem(0);
                testContext.setLifecyclePhase(2);
                app.sessionDestination = "history";
            }
            var screen = item(session ? "sessionHistoryScreen" : "idleHistoryScreen");
            var opener = item("clearHistoryButton", screen);
            opener.forceActiveFocus();
            tap(opener);
            var sheet = item("clearHistoryConfirm", screen);
            tryCompare(sheet, "visible", true);
            confirmed.target = sheet;
            cancelled.target = sheet;
            confirmed.clear();
            cancelled.clear();
            return {sheet: sheet, opener: opener};
        }
        // Issue #902: a call row has the keyboard when Clear is tapped (a tap takes no keyboard), so the row is the
        // confirmation's opener, and the hand-back gives it the keyboard; confirming then clears the log, which
        // takes the row away under it. The keyboard falls to the list, a container, and goes on to the Back owner, so
        // Escape still goes back to Listen.
        function test_cleared_row_hands_the_keyboard_to_the_back_owner() {
            app.currentTab = 1;
            var screen = item("idleHistoryScreen");
            var uid = callHistory.newestUid();
            var row = null;
            tryVerify(function () { row = screen.rowFocusFor(uid); return row !== null; }, 2000, "the call is listed");
            tryVerify(function () {
                if (!row.activeFocus)
                    row.forceActiveFocus();
                return row.activeFocus;
            }, 5000, "the row takes the keyboard");
            tap(item("clearHistoryButton", screen));
            var sheet = item("clearHistoryConfirm", screen);
            tryCompare(sheet, "visible", true);
            tap(item("confirmActionButton", sheet));
            tryCompare(sheet, "visible", false);
            compare(callHistory.count, 0, "the log is cleared");
            // The list drops the row at its next layout, which waits for a frame.
            tryVerify(function () { return item("safeArea").activeFocus; }, 5000, "the keyboard is the Back owner's, not the list's");
            keyClick(Qt.Key_Escape);
            tryCompare(app, "currentTab", 0, 1000, "Escape goes back to Listen");
        }
        // Issue #902: a search finished with Enter is left by the user; Clear tapped later opens its confirmation
        // over a container holding the keyboard, and cancelling it does not put the keyboard back in the search
        // (typing then would change the filter): only a control that lost the keyboard as the sheet opened is its
        // opener.
        function test_finished_search_is_no_opener() {
            app.currentTab = 1;
            var screen = item("idleHistoryScreen");
            var input = item("historySearch", screen).input;
            tryVerify(function () {
                if (!input.activeFocus)
                    input.forceActiveFocus();
                return input.activeFocus;
            }, 5000, "the search takes the keyboard");
            keyClick(Qt.Key_4);
            keyClick(Qt.Key_Return);
            tryVerify(function () { return !input.activeFocus; }, 1000, "Enter finishes the search");
            tryCompare(historyView, "filterText", "4", 2000, "the search lands");
            var filter = historyView.filterText;
            tap(item("clearHistoryButton", screen));
            var sheet = item("clearHistoryConfirm", screen);
            tryCompare(sheet, "visible", true);
            tap(item("confirmCancelButton", sheet));
            tryCompare(sheet, "visible", false);
            wait(50);
            verify(!input.activeFocus, "the finished search does not get the keyboard back");
            keyClick(Qt.Key_7);
            wait(400);
            compare(historyView.filterText, filter, "typing changes no filter");
            historyView.filterText = "";
        }
        function dismiss(opened, method) {
            var tab = app.currentTab;
            var destination = app.sessionDestination;
            var stops = decoderHost.stopCalls();
            var backgrounds = decoderHost.backgroundCalls();
            if (method === "navigation")
                verify(Ui.Navigation.back(app), "Back consumes the modal");
            else if (method === "host")
                decoderHost.backRequested();
            else if (method === "escape")
                keyClick(Qt.Key_Escape);
            else if (method === "scrim")
                mouseClick(opened.sheet, 2, 2);
            else
                tap(item("confirmCancelButton", opened.sheet));
            tryCompare(opened.sheet, "visible", false);
            compare(app.currentTab, tab);
            compare(app.sessionDestination, destination);
            compare(decoderHost.stopCalls(), stops);
            compare(decoderHost.backgroundCalls(), backgrounds);
            tryCompare(opened.opener, "activeFocus", true);
        }
        // Issue #718: Android Back on the RadioReference screen goes through the
        // screen, which asks before a site selection goes; untouched, it closes.
        function test_radioreference_back_asks_about_a_selection() {
            var screen = item("radioReferenceScreen");
            screen.reset();
            app.radioReferenceOpen = true;
            tryCompare(screen, "opacity", 1);
            testContext.setRadioReference("systemDetails", {"sid": 6673, "name": "Test System", "typeDescr": "Project 25"});
            testContext.setRadioReference("sites", [
                {"siteNumber": 1, "descr": "Alpha", "freqCount": 1, "controlFreqMhz": "851.0125", "simulcast": false, "freqMhz": "851.0125", "colorCode": ""},
                {"siteNumber": 2, "descr": "Bravo", "freqCount": 1, "controlFreqMhz": "852.5", "simulcast": false, "freqMhz": "852.5", "colorCode": ""}
            ]);
            try {
                tryVerify(function () { return screen.systemLoaded; });
                screen.toggleSite(0);
                verify(Ui.Navigation.back(app));
                var question = findChild(screen, "radioReferenceLeaveDiscard");
                verify(question.visible, "Back asks before the selection goes");
                verify(app.radioReferenceOpen);
                findChild(question, "discardDialogDiscard").activate();
                tryCompare(app, "radioReferenceOpen", false);
                screen.reset();
                testContext.setRadioReference("sites", []);
                testContext.setRadioReference("sites", [
                    {"siteNumber": 1, "descr": "Alpha", "freqCount": 1, "controlFreqMhz": "851.0125", "simulcast": false, "freqMhz": "851.0125", "colorCode": ""},
                    {"siteNumber": 2, "descr": "Bravo", "freqCount": 1, "controlFreqMhz": "852.5", "simulcast": false, "freqMhz": "852.5", "colorCode": ""}
                ]);
                app.radioReferenceOpen = true;
                tryCompare(screen, "opacity", 1);
                verify(Ui.Navigation.back(app));
                verify(!question.visible);
                tryCompare(app, "radioReferenceOpen", false);
            } finally {
                app.radioReferenceOpen = false;
                testContext.setRadioReference("systemDetails", {});
                testContext.setRadioReference("sites", []);
            }
        }
        function test_home_back_data() {
            return [{tag: "Navigation.back", method: "navigation"},
                {tag: "Android host Back", method: "host"},
                {tag: "desktop Escape", method: "escape"},
                {tag: "scrim", method: "scrim"}];
        }
        function test_home_back(data) {
            dismiss(openManage(), data.method);
            compare(savedSystems.count, 1);
        }
        // Listen's Sort sheet goes with Back like every Home sheet, the keyboard back on the pill.
        function test_home_sort_back_data() {
            return test_home_back_data();
        }
        function test_home_sort_back(data) {
            var home = item("homeScreen");
            tryCompare(savedSystemCards, "totalCount", 1);
            var pill = item("systemsSortPill", home);
            pill.forceActiveFocus();
            tap(pill);
            var sheet = item("systemsSortSheet", home);
            tryCompare(sheet, "visible", true);
            verify(home.managementSheetOpen, "Home stays inert under it");
            dismiss({sheet: sheet, opener: pill}, data.method);
            compare(prefs.systemsSort, "added", "nothing chosen");
        }
        function test_home_edit_data() {
            return [{tag: "unchanged", change: "none"},
                {tag: "row shifted", change: "shift"},
                {tag: "system removed", change: "remove"}];
        }
        function test_home_edit(data) {
            if (data.change === "shift") {
                savedSystems.update(0, {name: "Earlier system"});
                savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "851.5"});
            } else {
                savedSystems.add({name: "Keep this system", sourceType: "usb", freqMhz: "852.5"});
            }
            var uid = savedSystems.get(data.change === "shift" ? 1 : 0).uid;
            var opened = openManage();
            if (data.change !== "none")
                savedSystems.remove(0);
            tap(item("editSavedSystemButton", opened.sheet));
            tryCompare(opened.sheet, "visible", false);
            compare(Ui.Navigation.modals.length, 0);
            compare(app.wizardOpen, data.change !== "remove");
            if (app.wizardOpen) {
                var wizard = item("wizardScreen");
                compare(wizard.editRow, savedSystems.rowForUid(uid));
                compare(wizard.nameText, "County radio");
            }
        }
        function test_remove_cancel_data() {
            return [{tag: "Cancel", method: "cancel"},
                {tag: "Back", method: "navigation"},
                {tag: "Escape", method: "escape"},
                {tag: "scrim", method: "scrim"}];
        }
        function test_remove_cancel(data) {
            var opened = openRemove();
            compare(opened.sheet.title, "Remove County radio?");
            compare(opened.sheet.message, "This deletes the saved system and its settings. Imported files stay in the library.");
            compare(item("confirmActionButton", opened.sheet).text, "Remove system");
            dismiss(opened, data.method);
            compare(savedSystems.count, 1);
            compare(confirmed.count, 0);
            compare(cancelled.count, 1);
        }
        function test_remove_confirm_once() {
            savedSystems.add({name: "Keep this system", sourceType: "usb", freqMhz: "852.5"});
            var removedUid = savedSystems.get(0).uid;
            var keptUid = savedSystems.get(1).uid;
            var opened = openRemove();
            var button = item("confirmActionButton", opened.sheet);
            compare(button.border.color, Ui.Theme.magenta);
            tap(button);
            compare(savedSystems.count, 1);
            compare(savedSystems.rowForUid(removedUid), -1);
            compare(savedSystems.get(0).uid, keptUid);
            compare(confirmed.count, 1);
            // Even a duplicate activation delivered after dismissal is inert.
            button.clicked();
            compare(confirmed.count, 1);
            compare(savedSystems.count, 1);
        }
        function test_grouped_removal_names_site_and_keeps_sibling() {
            savedSystems.update(0, {rrSid: 12, rrSiteId: 100, siteName: "North"});
            savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "852.5",
                rrSid: 12, rrSiteId: 101, siteName: "South"});
            var removedUid = savedSystems.get(0).uid;
            var keptUid = savedSystems.get(1).uid;
            compare(savedSystems.siblingRows(0).length, 2);
            var opened = openRemove();
            compare(opened.sheet.title, "Remove site North of County radio?");
            verify(opened.sheet.message.indexOf("Other sites remain.") >= 0);
            verify(opened.sheet.message.indexOf("Imported files stay in the library.") >= 0);
            compare(item("confirmActionButton", opened.sheet).text, "Remove site");
            tap(item("confirmActionButton", opened.sheet));
            compare(savedSystems.count, 1);
            compare(savedSystems.rowForUid(removedUid), -1);
            compare(savedSystems.get(0).uid, keptUid);
        }
        function test_remove_resolves_original_uid() {
            savedSystems.add({name: "Keep this system", sourceType: "usb", freqMhz: "852.5"});
            var keptUid = savedSystems.get(1).uid;
            var opened = openRemove();
            savedSystems.remove(0);
            tap(item("confirmActionButton", opened.sheet));
            compare(savedSystems.count, 1);
            compare(savedSystems.get(0).uid, keptUid);
        }
        function test_history_back_data() {
            var rows = [];
            for (var session of [false, true]) {
                for (var method of ["navigation", "host", "escape", "cancel", "scrim"])
                    rows.push({tag: (session ? "session-" : "idle-") + method, session: session, method: method});
            }
            return rows;
        }
        function test_history_back(data) {
            var opened = openHistory(data.session);
            compare(opened.sheet.title, "Clear call history?");
            dismiss(opened, data.method);
            compare(callHistory.count, 1);
            compare(historyCleared.count, 0);
            compare(confirmed.count, 0);
            compare(cancelled.count, 1);
        }
        function test_history_confirm_restores_focus_data() {
            return [{tag: "idle", session: false}, {tag: "session", session: true}];
        }
        // Clear history hides its own opener, so the sheet hands the keyboard to Main's one Escape and Back owner (its
        // safe area, issue #902), never to the History screen itself: the idle tab is anchored to the safe area, not
        // parented under it, so Escape from it reached nothing. Escape then goes back.
        function test_history_confirm_restores_focus(data) {
            var opened = openHistory(data.session);
            tap(item("confirmActionButton", opened.sheet));
            compare(callHistory.count, 0);
            verify(!opened.opener.visible);
            tryCompare(opened.sheet, "visible", false);
            tryVerify(function () {
                return app.activeFocusItem !== null && app.activeFocusItem.objectName === "safeArea";
            }, 1000, "clearing history hands the keyboard to Main's Back owner");
            keyClick(Qt.Key_Escape);
            if (data.session)
                compare(app.sessionDestination, "", "Escape leaves the session's History");
            else
                compare(app.currentTab, 0, "Escape goes back to Listen");
        }
        function test_history_confirm_once_data() {
            return [{tag: "idle", session: false}, {tag: "session", session: true}];
        }
        function test_history_confirm_once(data) {
            var opened = openHistory(data.session);
            var button = item("confirmActionButton", opened.sheet);
            compare(button.text, "Clear history");
            compare(button.border.color, Ui.Theme.magenta);
            tap(button);
            compare(callHistory.count, 0);
            compare(historyCleared.count, 1);
            compare(confirmed.count, 1);
            callHistory.push("TODAY");
            button.clicked();
            compare(callHistory.count, 1, "a late activation must not clear a newly logged call");
            compare(historyCleared.count, 1);
            compare(confirmed.count, 1);
        }
        // Issue #646: taps Home's Listen tab @p id, as a finger does.
        function showTab(id) {
            var tab = item("listenTab_" + id, item("homeScreen"));
            tap(tab);
            compare(item("homeScreen").section, id);
        }
        function openScanMenu() {
            scanLists.add({name: "First list", sourceType: "usb"});
            scanLists.add({name: "Keep list", sourceType: "usb"});
            showTab("scanLists");
            var menu = item("scanListManageSheet");
            var card = visualChild(item("homeScreen"), function (entry) {
                return entry.objectName === "scanListCard" && entry.listName === "First list";
            });
            verify(card !== null);
            var scroll = item("dongleScrollBody");
            verify(waitForPolish(app.contentItem));
            scroll.contentY = Math.min(card.mapToItem(scroll.contentItem, 0, 0).y, scroll.contentHeight - scroll.height);
            tap(item("scanListManageButton", card));
            tryCompare(menu, "visible", true);
            verify(!app.scanListOpen, "the more button opens the menu before the editor");
            return menu;
        }
        function test_home_menu_cancel_over_recent_activity_data() {
            return [{tag: "Add system", add: true}, {tag: "Saved system more", add: false}];
        }
        function test_home_menu_cancel_over_recent_activity(data) {
            // Leave a 1000 x 900 Home beside the desktop navigation rail.
            app.width = 1104;
            app.height = 900;
            for (var i = callHistory.count; i < 20; ++i)
                callHistory.push("TODAY");
            var home = item("homeScreen");
            verify(waitForPolish(app.contentItem));
            tryCompare(home, "width", 1000);
            tryCompare(home, "height", 900);
            verify(home.supportingPane);
            var recent = visualChild(home, function (entry) {
                return entry.model === callHistory && typeof entry.itemAt === "function";
            });
            verify(recent !== null);
            tryCompare(recent, "count", 20);
            var detail = item("homeRecentDetailSheet", home);
            verify(!detail.visible);
            compare(Ui.Navigation.modals.length, 0);

            var menu;
            if (data.add) {
                testContext.setRadioReference("available", true);
                tap(item("addSystemButton", home));
                menu = item("addSystemMenu", home);
            } else {
                menu = openManage().sheet;
            }
            tryCompare(menu, "visible", true);
            compare(Ui.Navigation.modals.length, 1);
            var cancel = item("actionMenuCancel", menu);
            verify(waitForPolish(app.contentItem));
            waitForRendering(cancel);
            // The right edge overlaps the supporting pane, beyond the cards.
            var x = cancel.width - 8;
            var y = cancel.height / 2;
            var point = cancel.mapToItem(recent.contentItem, x, y);
            var row = recent.itemAt(point.x, point.y);
            verify(row !== null && row.interactive, "Cancel overlaps an interactive history row");
            var rowPoint = cancel.mapToItem(row, x, y);
            mouseClick(cancel, x, y);
            tryCompare(menu, "visible", false);
            verify(!detail.visible, "Cancel must not open Activity details underneath");
            compare(Ui.Navigation.modals.length, 0);

            // The same history row remains usable once the menu is dismissed.
            mouseClick(row, rowPoint.x, rowPoint.y);
            tryCompare(detail, "visible", true);
            verify(Ui.Navigation.back(app));
            compare(Ui.Navigation.modals.length, 0);
        }
        // Issue #575: Home's recent activity opens the same details sheet as the
        // monitor and the log, and it names the call's access code and frequency
        // there too.
        function test_home_recent_details_name_the_code_and_frequency() {
            app.width = 1104;
            app.height = 900;
            var name = callHistory.pushTuned(4001, 7001, "Fire Dispatch", 851012500, "CC 1", "Color code 1");
            var home = item("homeScreen");
            verify(waitForPolish(app.contentItem));
            tryCompare(home, "width", 1000);
            verify(home.supportingPane);
            var recent = visualChild(home, function (entry) {
                return entry.model === callHistory && typeof entry.itemAt === "function";
            });
            verify(recent !== null);
            var row = null;
            tryVerify(function () { row = recent.itemAtIndex(0); return row !== null && row.name === name; });
            tap(row);
            var detail = item("homeRecentDetailSheet", home);
            tryCompare(detail, "visible", true);
            compare(detail.record.freqHz, 851012500);
            compare(detail.record.accessCode, "CC 1");
            verify(detail.detailLines.indexOf("Color code 1") >= 0, "no code line: " + detail.detailLines);
            verify(detail.detailLines.indexOf("Frequency 851.0125 MHz") >= 0, "no frequency line: " + detail.detailLines);
        }
        // Issue #799: Home's details carry what the log's do, the received tone
        // (#740) and the site line among them, and follow their row.
        function openHomeRecent(name) {
            app.width = 1104;
            app.height = 900;
            var home = item("homeScreen");
            verify(waitForPolish(app.contentItem));
            tryCompare(home, "width", 1000);
            verify(home.supportingPane);
            var recent = visualChild(home, function (entry) {
                return entry.model === callHistory && typeof entry.itemAt === "function";
            });
            verify(recent !== null);
            var row = null;
            tryVerify(function () { row = recent.itemAtIndex(0); return row !== null && row.name === name; });
            tap(row);
            var detail = item("homeRecentDetailSheet", home);
            tryCompare(detail, "visible", true);
            return detail;
        }
        // Issue #667: the tone is an analog reception's, spelled as the model
        // spells it, and read alone on the access code's line.
        function test_home_details_show_received_tone() {
            var name = callHistory.pushAnalog("Fire", "NFM", "", "Fire Dispatch", 151820000);
            verify(callHistory.updateRow(callHistory.newestUid(), {receivedTone: "CTCSS 100.0 Hz", serviceName: "Fire"}));
            var detail = openHomeRecent(name);
            compare(detail.record.receivedTone, "CTCSS 100.0 Hz");
            compare(detail.record.serviceName, "Fire");
            compare(detail.detailLines[7], "CTCSS 100.0 Hz");
            compare(detail.detailLines[11], "Analog NFM");
            detail.visible = false;
        }
        function test_home_details_show_site_line() {
            var name = callHistory.pushTuned(4001, 7001, "Fire Dispatch", 851012500, "CC 1", "Color code 1");
            verify(callHistory.updateRow(callHistory.newestUid(), {siteText: "NXDN · RAN 5 · SYS 12 · SITE 3001 · Global"}));
            var detail = openHomeRecent(name);
            compare(detail.detailLines[6], "Radio ID 7001");
            compare(detail.detailLines[8], "Frequency 851.0125 MHz");
            compare(detail.detailLines[9], "NXDN · RAN 5 · SYS 12 · SITE 3001 · Global");
            detail.visible = false;
        }
        function test_home_details_follow_row_update() {
            var name = callHistory.pushTuned(4001, 7001, "Fire Dispatch", 851012500, "CC 1", "Color code 1");
            var uid = callHistory.newestUid();
            var detail = openHomeRecent(name);
            verify(callHistory.updateRow(uid, {siteText: "DMR · LPCN 12", srcName: "Engine 5"}));
            tryVerify(function () { return detail.detailLines[9] === "DMR · LPCN 12"; }, 5000,
                      "the details did not follow the row: " + detail.detailLines);
            compare(detail.detailLines[5], "Engine 5");
            detail.visible = false;
        }
        function test_scan_remove_confirms_exact_uid_data() {
            return [{tag: "confirm", change: "none"}, {tag: "row shifted", change: "shift"},
                {tag: "already removed", change: "removed"}, {tag: "cancel", change: "cancel"}];
        }
        function test_scan_remove_confirms_exact_uid(data) {
            if (data.change === "shift")
                scanLists.add({name: "Earlier list", sourceType: "usb"});
            var menu = openScanMenu();
            var removedUid = scanLists.get(data.change === "shift" ? 1 : 0).uid;
            var keptUid = scanLists.get(data.change === "shift" ? 2 : 1).uid;
            var confirmation = item("removeScanListConfirm");
            tap(item("removeScanListButton", menu));
            verify(!menu.visible);
            tryCompare(confirmation, "visible", true);
            compare(scanLists.count, data.change === "shift" ? 3 : 2);
            compare(confirmation.title, "Remove First list?");
            compare(confirmation.confirmText, "Remove list");
            verify(item("homeScreen").managementSheetOpen);
            if (data.change === "cancel") {
                verify(Ui.Navigation.back(app));
                compare(scanLists.count, 2);
                return;
            }
            if (data.change === "shift" || data.change === "removed")
                scanLists.remove(0);
            var button = item("confirmActionButton", confirmation);
            tap(button);
            verify(!confirmation.visible);
            compare(scanLists.rowForUid(removedUid), -1);
            compare(scanLists.get(0).uid, keptUid);
            var count = scanLists.count;
            button.clicked();
            compare(scanLists.count, count);
        }
        function test_scan_edit_routes_to_editor() {
            var menu = openScanMenu();
            var uid = scanLists.get(0).uid;
            tap(item("editScanListButton", menu));
            verify(!menu.visible);
            verify(app.scanListOpen);
            compare(item("scanListScreen").editUid, uid);
        }
        function test_scan_removal_notice_data() {
            return [{tag: "OK"}, {tag: "Back"}, {tag: "Escape"}, {tag: "scrim"}];
        }
        function test_scan_removal_notice(data) {
            scanLists.add({name: "Keep list", sourceType: "usb"});
            var uid = scanLists.get(0).uid;
            var notice = item("scanListRemovalError");
            notice.open();
            compare(notice.title, "Scan list removal failed");
            compare(notice.message, "Could not remove the scan list.");
            verify(item("homeScreen").managementSheetOpen);
            verify(uiController.autoStartBlocked);
            var button = item("confirmActionButton", notice);
            compare(button.text, "OK");
            verify(!item("confirmCancelButton", notice).visible);
            confirmed.target = notice;
            confirmed.clear();
            if (data.tag === "OK")
                tap(button);
            else if (data.tag === "Back")
                verify(Ui.Navigation.back(app));
            else if (data.tag === "Escape")
                keyClick(Qt.Key_Escape);
            else
                mouseClick(notice, 2, 2);
            tryCompare(notice, "visible", false);
            compare(confirmed.count, data.tag === "OK" ? 1 : 0);
            button.clicked();
            compare(confirmed.count, data.tag === "OK" ? 1 : 0);
            compare(scanLists.count, 1);
            compare(scanLists.get(0).uid, uid);
            verify(!item("homeScreen").managementSheetOpen);
        }
        // Issue #801 B4: a removal that cannot be saved keeps the system and says so, as a scan list's does.
        function test_system_removal_failure_notice_data() {
            return [{tag: "system", grouped: false}, {tag: "site", grouped: true}];
        }
        function test_system_removal_failure_notice(data) {
            if (data.grouped) {
                savedSystems.update(0, {rrSid: 12, rrSiteId: 100, siteName: "North"});
                savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "852.5",
                    rrSid: 12, rrSiteId: 101, siteName: "South"});
            }
            var count = savedSystems.count;
            var uid = savedSystems.get(0).uid;
            var opened = openRemove();
            var store = testContext.storePath("saved_systems.json");
            verify(testContext.blockPath(store, true), "could not block the store");
            try {
                tap(item("confirmActionButton", opened.sheet));
            } finally {
                verify(testContext.blockPath(store, false), "could not unblock the store");
            }
            compare(savedSystems.count, count, "the system stays");
            compare(savedSystems.rowForUid(uid), 0);
            var notice = item("systemRemovalError");
            tryCompare(notice, "visible", true);
            compare(notice.title, data.grouped ? "Site removal failed" : "System removal failed");
            compare(notice.message, data.grouped
                ? "Could not remove site North of County radio. It is still saved. Try again."
                : "Could not remove County radio. It is still saved. Try again.");
            verify(item("homeScreen").managementSheetOpen);
            verify(uiController.autoStartBlocked);
            var button = item("confirmActionButton", notice);
            compare(button.text, "OK");
            verify(!item("confirmCancelButton", notice).visible);
            tap(button);
            tryCompare(notice, "visible", false);
            verify(!item("homeScreen").managementSheetOpen);
            // Once the store takes it, the same removal goes through.
            opened = openRemove();
            tap(item("confirmActionButton", opened.sheet));
            compare(savedSystems.rowForUid(uid), -1);
            verify(!notice.visible);
        }
        function test_grouped_menu_sites() {
            testContext.setRadioReference("available", true);
            var keys = function (menu) {
                return menu.actions.map(function (action) { return action.key; }).join();
            };
            var menu = openManage().sheet;
            // A card of one site on a dongle starts it recording I/Q and switches its receiver here; a card of several
            // does it per site.
            compare(keys(menu), "record,edit,receiver,pin,remove");
            menu.cancel();
            savedSystems.update(0, {rrSid: 12, rrSiteId: 100});
            savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "852.5",
                rrSid: 12, rrSiteId: 101});
            menu = openManage().sheet;
            // A RadioReference site group also offers Update from RadioReference.
            compare(keys(menu), "edit,sites,pin,rrUpdate,remove");
            tap(item("sitesSavedSystemButton", menu));
            verify(!menu.visible);
            tryCompare(item("siteChooserSheet"), "visible", true);
        }
        // B3: Edit on a card of several sites edits the site the card describes (the one it plays), named in the
        // editor's title; with several to play, it opens the sites to choose from.
        function test_card_edit_opens_the_site_it_describes() {
            savedSystems.update(0, {rrSid: 12, rrSiteId: 100, siteName: "North"});
            savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "852.5", rrSid: 12, rrSiteId: 101,
                siteName: "South"});
            verify(savedSystems.setAvoidSite(0, true));
            var southUid = savedSystems.get(1).uid;
            var opened = openManage();
            tap(item("editSavedSystemButton", opened.sheet));
            tryCompare(opened.sheet, "visible", false);
            verify(app.wizardOpen, "the editor opened");
            var wizard = item("wizardScreen");
            compare(wizard.editRow, savedSystems.rowForUid(southUid), "the site the card plays, not its avoided lead");
            compare(item("wizardTitle", wizard).text, "Edit site South");
            app.wizardOpen = false;
            verify(savedSystems.setAvoidSite(0, false));
            opened = openManage();
            tap(item("editSavedSystemButton", opened.sheet));
            tryCompare(opened.sheet, "visible", false);
            verify(!app.wizardOpen, "two sites to play: no site to edit");
            tryCompare(item("siteChooserSheet"), "visible", true);
        }
        // D6: a card of one site switches its receiver from More; Back asks before an edit goes, and a saved switch
        // keeps the site in its system.
        function test_one_site_card_receiver() {
            savedSystems.update(0, {rrSid: 12, rrSiteId: 100, siteName: "North", gainDb: 30});
            var uid = savedSystems.get(0).uid;
            var key = savedSystems.siteGroupKey(0);
            var opened = openManage();
            tap(item("receiverSavedSystemButton", opened.sheet));
            var sheet = item("listenReceiverSheet");
            tryCompare(sheet, "visible", true);
            verify(sheet.siteMode);
            verify(uiController.autoStartBlocked);
            compare(sheet.accessibleName, "Receiver for North");
            sheet.chooseKind("rtltcp");
            verify(Ui.Navigation.back(app), "Back consumes the sheet");
            var discard = item("appReceiverDiscard", sheet);
            tryCompare(discard, "visible", true);
            item("discardDialogDiscard", discard).clicked();
            tryCompare(sheet, "visible", false);
            compare(savedSystems.get(0).sourceType, "usb", "nothing saved");
            tryCompare(opened.opener, "activeFocus", true);

            opened = openManage();
            tap(item("receiverSavedSystemButton", opened.sheet));
            tryCompare(sheet, "visible", true);
            sheet.chooseKind("rtltcp");
            item("appReceiverHost", sheet).text = "192.0.2.10";
            tap(item("appReceiverSave", sheet));
            tryCompare(sheet, "visible", false);
            var row = savedSystems.get(savedSystems.rowForUid(uid));
            compare(row.sourceType, "rtltcp");
            compare(row.host, "192.0.2.10");
            compare(row.gainDb, 30);
            compare(savedSystems.siteGroupKey(savedSystems.rowForUid(uid)), key);
        }
        // B6/A3: Remove site… in the site list, over Main: Back leaves the site, and a removed site's pin goes.
        function test_chooser_removes_a_site() {
            savedSystems.update(0, {rrSid: 12, rrSiteId: 100, siteName: "North"});
            savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "852.5", rrSid: 12, rrSiteId: 101,
                siteName: "South"});
            var southUid = savedSystems.get(1).uid;
            compare(listenPins.pin("site", southUid), "");
            try {
                app.openSiteChooser(0);
                var chooser = item("siteChooserSheet");
                tryCompare(chooser, "visible", true);
                var remove = item("siteRemove1", chooser);
                remove.forceActiveFocus();
                tap(remove);
                var confirm = item("siteRemoveConfirm", chooser);
                tryCompare(confirm, "visible", true);
                verify(uiController.autoStartBlocked);
                verify(Ui.Navigation.back(app), "Back consumes the confirmation");
                tryCompare(confirm, "visible", false);
                verify(chooser.visible, "the site list stays");
                compare(savedSystems.rowForUid(southUid), 1, "Back removed nothing");
                tap(remove);
                tryCompare(confirm, "visible", true);
                tap(item("confirmActionButton", confirm));
                tryCompare(confirm, "visible", false);
                compare(savedSystems.rowForUid(southUid), -1);
                verify(!listenPins.isPinned("site", southUid), "its pin went with it");
                verify(chooser.visible);
            } finally {
                listenPins.unpin("site", southUid);
            }
        }
        function test_session_menu_routes_data() {
            var rows = [];
            for (var height of [900, 440]) {
                for (var text of ["Sites", "Radio", "Spectrum", "Talkgroups", "Hold talkgroup", "Activity", "Map", "History", "Turn on compact view", "Settings", "Diagnostics", "Edit saved system", "Cancel"])
                    rows.push({tag: text + "-" + height, text: text, height: height});
            }
            // Issue #901: Compact view starts past tier 1 on a tall phone too,
            // which leaves Sites and Spectrum to this menu.
            for (var moved of ["Sites", "Spectrum"])
                rows.push({tag: moved + "-900-compact", text: moved, height: 900, compact: true});
            return rows;
        }
        function test_session_menu_routes(data) {
            savedSystems.update(0, {rrSid: 12, rrSiteId: 100});
            savedSystems.add({name: "County radio", sourceType: "usb", freqMhz: "852.5", rrSid: 12, rrSiteId: 101});
            app.startSystem(0);
            testContext.setLifecyclePhase(2);
            testContext.setMetric("radioInput", true);
            app.height = data.height;
            var monitor = item("monitorScreen");
            if (data.compact) {
                prefs.compactView = true;
                tryVerify(function () { return monitor.tier >= 2; });
            }
            if (data.height < 500 || data.compact) {
                // A short phone moves Sites and Spectrum into this menu (#718).
                tryVerify(function () { return monitor.tier >= 1; });
                tryCompare(item("runningSiteChooserButton"), "visible", false);
                tryCompare(item("openSpectrumButton"), "visible", false);
            }
            var menu = item("sessionMenu");
            monitor.openSessionMenu();
            tryCompare(menu, "visible", true);
            compare(menu.actions.length, 12);
            var button = visualChild(menu, function (entry) {
                return entry.text === data.text && typeof entry.clicked === "function";
            });
            verify(button !== null);
            verify(waitForPolish(app.contentItem));
            var scroll = item("modalSheetScroll", menu);
            if (button.mapToItem(scroll, 0, button.height).y > scroll.height) {
                // Start on a destination row: its tap handler must let the sheet flick. The finger moves slowly and
                // rests before it lets go, so the sheet stops where the finger does, with no fling: just far enough
                // to bring the row into view (the middle of the range that shows it whole), never past it. A fling
                // ran a menu this tall (issue #901 added Compact view) past a row in its middle.
                var dragRow = item(menu.actions[3].objectName, menu);
                var previousY = scroll.contentY;
                var least = button.mapToItem(scroll, 0, button.height).y - scroll.height;
                var most = button.mapToItem(scroll, 0, 0).y;
                verify(least < most, "the row fits the sheet");
                var target = (least + most) / 2;
                var start = dragRow.mapToItem(scroll, dragRow.width / 2, dragRow.height / 2);
                var fingerY = start.y;
                mousePress(scroll, start.x, fingerY);
                for (var step = 0; step < 200 && scroll.contentY - previousY < target; ++step) {
                    fingerY -= 4;
                    mouseMove(scroll, start.x, fingerY, 16);
                }
                wait(300);
                mouseRelease(scroll, start.x, fingerY);
                tryCompare(scroll, "moving", false);
                verify(scroll.contentY > previousY, "the drag moved the sheet");
                var moved = scroll.contentY - previousY;
                verify(moved >= least && moved <= most, "the drag stopped at " + moved + ", outside " + least + " to " + most);
                verify(menu.visible, "dragging must not activate a destination");
            }
            verify(button.mapToItem(scroll, 0, 0).y >= 0);
            verify(button.mapToItem(scroll, 0, button.height).y <= scroll.height);
            tap(button);
            verify(!menu.visible);
            compare(decoderHost.sessionState, 2);
            if (data.text === "Sites")
                verify(item("siteChooserSheet").visible);
            if (data.text === "Radio")
                verify(item("radioSheet").visible);
            if (data.text === "Spectrum")
                verify(app.spectrumOpen);
            if (data.text === "Talkgroups")
                verify(app.talkgroupsOpen);
            // The form to type an ID to hold, over the monitor; closed again so the next row starts clean.
            if (data.text === "Hold talkgroup") {
                var holdSheet = item("tgHoldSheet");
                verify(holdSheet.visible);
                holdSheet.visible = false;
            }
            if (data.text === "Activity")
                compare(app.sessionDestination, "activity");
            if (data.text === "Map") {
                verify(app.mapOpen);
                app.closeMap(false);
            }
            if (data.text === "History")
                compare(app.sessionDestination, "history");
            if (data.text === "Turn on compact view") {
                verify(prefs.compactView, "Turn on compact view turns compact view on");
                prefs.compactView = false;
            }
            if (data.text === "Settings")
                compare(app.sessionDestination, "settings");
            if (data.text === "Diagnostics")
                verify(app.diagnosticsOpen);
            if (data.text === "Edit saved system")
                verify(app.wizardOpen);
        }
        function test_session_menu_conditions_and_back() {
            var menu = item("sessionMenu");
            app.sessionRow = -1;
            testContext.setMetric("radioInput", false);
            menu.open();
            // Talkgroups, Activity, Map (issue #800), History, Compact view (issue #901), Settings and Diagnostics:
            // none needs a radio or a saved system. Hold talkgroup needs a running session, which this case has not.
            verify(!decoderHost.running, "no session runs here");
            compare(menu.actions.length, 7);
            verify(Ui.Navigation.back(app));
            verify(!menu.visible);
        }
        function test_auto_start_consumed_data() {
            return [{tag: "Home", kind: "home"}, {tag: "Remove", kind: "remove"},
                {tag: "Scan menu", kind: "scan"}, {tag: "Scan remove", kind: "scanRemove"},
                {tag: "Explore menu", kind: "explore"}, {tag: "Signal search menu", kind: "search"},
                {tag: "Add system", kind: "add"}, {tag: "History", kind: "history"},
                {tag: "Licenses", kind: "licenses"}, {tag: "Account", kind: "account"}];
        }
        function test_auto_start_consumed(data) {
            prefs.autoStartOnAttach = true;
            prefs.lastStartedKind = "saved";
            prefs.lastStartedUid = savedSystems.get(0).uid;
            testContext.setScanTestUsb(true, true);
            tryCompare(uiController, "autoStartBlocked", false);
            var sheet;
            if (data.kind === "home")
                sheet = openManage().sheet;
            else if (data.kind === "remove")
                sheet = openRemove().sheet;
            else if (data.kind === "scan" || data.kind === "scanRemove") {
                sheet = openScanMenu();
                if (data.kind === "scanRemove") {
                    tap(item("removeScanListButton", sheet));
                    sheet = item("removeScanListConfirm");
                }
            } else if (data.kind === "explore" || data.kind === "search") {
                showTab("explore");
                var more = item(data.kind === "explore" ? "exploreManageButton" : "signalSearchManageButton");
                var scroll = item("dongleScrollBody");
                verify(waitForPolish(app.contentItem));
                scroll.contentY = Math.min(more.mapToItem(scroll.contentItem, 0, 0).y, scroll.contentHeight - scroll.height);
                tap(more);
                sheet = item(data.kind === "explore" ? "exploreManageSheet" : "signalSearchManageSheet");
                tryCompare(sheet, "visible", true);
                verify(item("homeScreen").managementSheetOpen);
            } else if (data.kind === "add") {
                testContext.setRadioReference("available", true);
                tap(item("addSystemButton"));
                sheet = item("addSystemMenu");
            } else if (data.kind === "history")
                sheet = openHistory(false).sheet;
            else {
                app.currentTab = 2;
                sheet = item(data.kind === "licenses" ? "licensesScreen" : "radioReferenceAccountScreen");
                if (data.kind === "licenses")
                    app.licensesOpen = true;
                else
                    app.radioReferenceAccountOpen = true;
            }
            tryCompare(uiController, "autoStartBlocked", true, 1000);
            testContext.emitLocalDeviceAttached();
            compare(decoderHost.sessionState, 0);
            verify(Ui.Navigation.back(app));
            tryCompare(sheet, "visible", false);
            tryCompare(uiController, "autoStartBlocked", false);
            wait(300);
            compare(decoderHost.sessionState, 0, "blocked attachment is consumed, never retried");
            compare(savedSystems.get(0).lastHeard, 0);
            testContext.emitLocalDeviceAttached();
            compare(decoderHost.sessionState, 1, "a fresh attachment can start after dismissal");
        }
    }
}
