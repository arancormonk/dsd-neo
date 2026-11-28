// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

Item {
    width: 420
    height: 900

    Loader {
        id: appLoader

        source: uiDir + "/Main.qml"
    }

    SignalSpy {
        id: autoStartSpy

        signalName: "autoStartRequested"
        target: uiController
    }

    TestCase {
        function init() {
            // A session map without a name used to bind undefined to the monitor header.
            failOnWarning(/MonitorScreen.qml.*Unable to assign/);
            // Issue #890: the Scan with other lists sheet's reasons follow its choice without a loop.
            failOnWarning(/ScanTogetherSheet.*Binding loop/);
            testContext.useLifecycleHost(true);
            while (scanLists.count)
                scanLists.remove(0);
            prefs.lastStartedKind = "";
            prefs.lastStartedUid = "";
            scanLists.add({
                "name": "Scan",
                "sourceType": "rtltcp",
                "host": "127.0.0.1",
                "port": 1234,
                "entries": [
                    {
                        "kind": "freq",
                        "name": "Simplex",
                        "protocol": "p25",
                        "freqMhz": "851.5",
                        "enabled": true
                    }
                ]
            });
            // Issue #646: the scan lists are on their own Listen tab.
            findChild(appLoader.item, "homeScreen").showSection("scanLists");
        }

        function cleanup() {
            findChild(appLoader.item, "homeScreen").showSection("systems");
            testContext.setScanTestUsb(false, false);
            testContext.useLifecycleHost(false);
            while (scanLists.count)
                scanLists.remove(0);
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
        // The saved system's card named @a name, once the cards have followed the saved systems.
        function savedCard(name) {
            var card = null;
            tryVerify(function () {
                card = visualChild(appLoader.item, function (item) {
                    return item.objectName === "savedSystemCard" && item.name === name;
                });
                return card !== null;
            }, 1000, name + "'s card");
            return card;
        }

        function test_readiness_updates_without_count_change() {
            var card = visualChild(appLoader.item, "scanListCard");
            verify(card !== null);
            var oldOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            var count = scanLists.count;
            var manualEntries = scanLists.get(0).entries;
            scanLists.update(0, {isDraft: true});
            tryCompare(card, "isDraft", true);
            verify(!findChild(card, "scanListPlay").enabled);
            var source = testContext.writeFixtureCsv("ready-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-conventional,851500000,,,,\ntwo,p25-conventional,852500000,,,,\n");
            var result = testContext.importNow(source, "trunkTargets");
            verify(result.ok);
            try {
                scanLists.update(0, {isDraft: false, targetSource: "csv", targetsCsvPath: result.path});
                compare(scanLists.count, count);
                tryCompare(card, "isDraft", false);
                tryCompare(card, "entryCount", 2);
                tryCompare(findChild(card, "scanListPlay"), "enabled", true);
                scanLists.update(0, {targetsCsvPath: ""});
                tryCompare(card, "entryCount", 0);
                scanLists.update(0, {targetSource: "entries", entries: manualEntries});
                tryCompare(card, "entryCount", 1);
                scanLists.update(0, {entries: []});
                tryCompare(card, "entryCount", 0);
                compare(scanLists.count, count);
            } finally {
                prefs.onboardingDone = oldOnboarding;
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        function test_csv_draft_without_target_path() {
            failOnWarning(/HomeScreen.qml.*Unable to assign/);
            scanLists.add({name: "CSV draft", sourceType: "usb", targetSource: "csv", isDraft: true});
            var card = visualChild(appLoader.item, function (entry) {
                return entry.objectName === "scanListCard" && entry.listName === "CSV draft";
            });
            verify(card !== null);
            compare(card.entryCount, 0);
            verify(card.isDraft);
            verify(!findChild(card, "scanListPlay").enabled);
        }

        function test_add_system_routes_data() {
            return [{tag: "unavailable", available: false, choice: ""},
                {tag: "manual", available: true, choice: "manual"},
                {tag: "RadioReference Back", available: true, choice: "import", back: true},
                {tag: "RadioReference", available: true, choice: "import"}];
        }
        function test_add_system_routes(data) {
            var app = appLoader.item;
            var oldOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            testContext.setRadioReference("available", data.available);
            var home = findChild(app, "homeScreen");
            var menu = findChild(home, "addSystemMenu");
            try {
                verify(menu !== null);
                findChild(home, "addSystemButton").clicked();
                compare(menu.visible, data.available);
                compare(app.wizardOpen, !data.available);
                if (data.available) {
                    compare(menu.actions.length, 2);
                    compare(menu.actions[0].text, "Set up manually");
                    compare(menu.actions[1].text, "Import from RadioReference");
                    menu.activate(data.choice === "manual" ? 0 : 1);
                }
                compare(app.wizardOpen, data.choice !== "import");
                compare(app.radioReferenceOpen, data.choice === "import");
                compare(app.awaitingUsbAccess, false);
                var wizard = findChild(app, "wizardScreen");
                compare(wizard.sourceType, "usb");
                if (data.choice === "import") {
                    if (data.back) {
                        verify(Ui.Navigation.back(app));
                        verify(!app.radioReferenceOpen);
                        verify(!app.wizardOpen);
                        compare(app.currentTab, 0);
                        tryCompare(home, "enabled", true);
                        compare(Ui.Navigation.modals.length, 0);
                        return;
                    }
                    findChild(app, "radioReferenceScreen").imported({
                        name: "County import", freqMhz: "852.5", decodeFlag: "-f1", trunking: true,
                        chanCsvPath: "/tmp/channels.csv", groupCsvPath: "/tmp/groups.csv"
                    });
                    verify(!app.radioReferenceOpen);
                    verify(app.wizardOpen);
                    compare(wizard.nameText, "County import");
                    compare(wizard.freqText, "852.5");
                }
            } finally {
                if (menu) menu.visible = false;
                app.radioReferenceOpen = false;
                app.wizardOpen = false;
                prefs.onboardingDone = oldOnboarding;
                testContext.setRadioReference("available", false);
            }
        }

        function test_add_scan_list_opens_clean_editor() {
            var app = appLoader.item;
            findChild(app, "homeScreen").addScanList();
            var editor = findChild(app, "scanListScreen");
            verify(app.scanListOpen);
            compare(editor.editUid, "");
            compare(editor.fingerprint(), editor.initialDraft);
            compare(Ui.Navigation.modals.length, 0);
            editor.requestClose();
            verify(!app.scanListOpen);
        }

        function test_single_site_has_listen_and_management() {
            var row = savedSystems.count;
            var oldOnboarding = prefs.onboardingDone;
            try {
                prefs.onboardingDone = true;
                Ui.Theme.fontScale = 1.6;
                savedSystems.add({
                    name: "Grouped system",
                    sourceType: "usb",
                    freqMhz: "851.5",
                    rrSid: 12,
                    rrSiteId: 100
                });
                var card = savedCard("Grouped system");
                findChild(appLoader.item, "homeScreen").showSection("systems");
                var sites = findChild(card, "homeSiteChooserButton");
                var play = findChild(card, "savedSystemPlay");
                var title = findChild(card, "savedSystemTitle");
                tryCompare(sites, "visible", true);
                compare(play.visible, true);
                verify(!play.featured);
                var more = findChild(card, "savedSystemManageButton");
                compare(more.accessibleName, "More options for Grouped system");
                verify(more.y + more.height <= play.y, "menu is above Listen");
                // The scan card on its own tab shares the system card's action column, and the system card hidden
                // behind it keeps its layout: the site button stays clear of Play (issue #646).
                findChild(appLoader.item, "homeScreen").showSection("scanLists");
                var scanCard = visualChild(appLoader.item, "scanListCard");
                tryCompare(scanCard, "visible", true);
                var scanMore = findChild(scanCard, "scanListManageButton");
                compare(scanMore.accessibleName, "More options for Scan");
                compare(scanMore.y, more.y);
                compare(scanCard.width - scanMore.x, card.width - more.x);
                compare(more.x + more.width / 2, play.x + play.width / 2);
                var scanPlay = findChild(scanCard, "scanListPlay");
                compare(scanMore.x + scanMore.width / 2, scanPlay.x + scanPlay.width / 2);
                verify(scanMore.y + scanMore.height <= findChild(scanCard, "scanListPlay").y);
                verify(sites.x + sites.width <= play.x, "site management and Listen do not overlap");
                var start = title.mapToItem(card, 0, 0);
                verify(start.x + title.width <= sites.x, "title and site action do not overlap");
                verify(sites.y >= 0 && sites.y + sites.height <= card.height, "site action fits card");
            } finally {
                savedSystems.remove(row);
                prefs.onboardingDone = oldOnboarding;
                Ui.Theme.resetFontScale();
            }
        }

        // Issue #802 B12: a saved system's or a scan list's name is typed or
        // imported, so a "<b>" in it is drawn and measured as written, never
        // as markup.
        function verifyDrawnAsWritten(text, tag) {
            verify(text !== null, tag + " is missing");
            var mirror = Qt.createQmlObject("import QtQuick; Text { visible: false; textFormat: Text.PlainText }", appLoader);
            mirror.font = text.font;
            mirror.text = text.text;
            var plainWidth = mirror.implicitWidth;
            mirror.destroy();
            verify(Math.abs(text.implicitWidth - plainWidth) <= 0.5, tag + " draws as written: " + text.implicitWidth + " vs " + plainWidth);
            compare(text.textFormat, Text.PlainText, tag + " is plain text");
        }
        function test_saved_and_list_names_draw_as_written() {
            var row = savedSystems.count;
            var oldOnboarding = prefs.onboardingDone;
            try {
                prefs.onboardingDone = true;
                savedSystems.add({name: "<b>Dock</b>", sourceType: "usb", freqMhz: "851.5"});
                scanLists.update(0, {name: "<b>Yard</b> &lt;2&gt;"});
                var card = savedCard("<b>Dock</b>");
                var title = findChild(card, "savedSystemTitle");
                compare(title.text, "<b>Dock</b>");
                verifyDrawnAsWritten(title, "the saved system's name");
                // Issue #901 B11: Play is named only while it is shown, so on the Systems tab.
                findChild(appLoader.item, "homeScreen").showSection("systems");
                tryCompare(findChild(card, "savedSystemPlay"), "visible", true);
                compare(findChild(card, "savedSystemPlay").accessibleName, "Listen to <b>Dock</b>");
                var listCard = visualChild(appLoader.item, "scanListCard");
                tryCompare(listCard, "listName", "<b>Yard</b> &lt;2&gt;");
                verifyDrawnAsWritten(visualChild(listCard, function (item) {
                    return item.text === "<b>Yard</b> &lt;2&gt;";
                }), "the scan list's name");
            } finally {
                savedSystems.remove(row);
                prefs.onboardingDone = oldOnboarding;
            }
        }

        function test_scan_target_uses_names_including_reattachment() {
            var app = appLoader.item;
            var previousSystem = app.sessionSystem;
            var row = savedSystems.count;
            try {
                var list = scanLists.get(0);
                var entry = list.entries[0];
                testContext.setMetric("scanTargetCount", 1);
                testContext.setMetric("scanTargetOrdinal", 1);
                testContext.setMetric("scanTargetId", entry.uid);
                app.sessionSystem = list;
                var monitor = visualChild(app, "monitorScreen");
                tryCompare(monitor, "scanTargetName", "Simplex");
                entry.name = "";
                app.sessionSystem = {
                    entries: [entry]
                };
                tryCompare(monitor, "scanTargetName", "851.5 MHz");
                savedSystems.add({
                    name: "Benton Simulcast",
                    sourceType: "usb",
                    freqMhz: "769.76875"
                });
                app.sessionSystem = {
                    entries: [
                        {
                            uid: entry.uid,
                            kind: "system",
                            systemUid: savedSystems.get(row).uid
                        }
                    ]
                };
                tryCompare(monitor, "scanTargetName", "Benton Simulcast");
                // Issue #782: the engine's label (what the generated list gave the target, and what its calls are
                // named) comes first, so the header and the calls agree.
                testContext.setMetric("scanTargetLabel", "P25 · 769.76875 MHz");
                tryCompare(monitor, "scanTargetName", "P25 · 769.76875 MHz");
                testContext.setMetric("scanTargetLabel", "");
                // A recreated Activity can recover the label from the last confirmed list.
                prefs.lastStartedKind = "scan";
                prefs.lastStartedUid = list.uid;
                app.sessionSystem = null;
                tryCompare(monitor, "scanTargetName", "Simplex");
                testContext.setMetric("scanTargetId", "unknown-uid");
                tryCompare(monitor, "scanTargetName", "Target 1");
                verify(visualChild(monitor, "scanTargetHeader").text.indexOf("unknown-uid") < 0);
            } finally {
                savedSystems.remove(row);
                app.sessionSystem = previousSystem;
                testContext.setMetric("scanTargetId", "");
                testContext.setMetric("scanTargetLabel", "");
                testContext.setMetric("scanTargetOrdinal", 0);
                testContext.setMetric("scanTargetCount", 0);
            }
        }

        // Issue #697: a ready list's More menu offers Scan with other lists while another ready list exists, and the
        // sheet it opens starts the card's list with the ones switched on there.
        function test_scan_with_other_lists_menu() {
            var app = appLoader.item;
            var oldOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            app.currentTab = 0;
            var home = findChild(app, "homeScreen");
            tryCompare(home, "visible", true);
            var menu = findChild(home, "scanListManageSheet");
            var keys = function () {
                return menu.actions.map(function (action) { return action.key; }).join();
            };
            menu.openFor(0);
            compare(keys(), "edit,pin,remove", "one list has no others to scan with");
            menu.visible = false;
            scanLists.add({name: "Draft", sourceType: "rtltcp", host: "127.0.0.1", port: 1234, isDraft: true});
            menu.openFor(0);
            compare(keys(), "edit,pin,remove", "a draft is not a list to scan with");
            menu.visible = false;
            scanLists.add({name: "Hospital", sourceType: "rtltcp", host: "127.0.0.1", port: 1234,
                entries: [{kind: "freq", name: "ER", protocol: "p25", freqMhz: "852.5", enabled: true}]});
            var hospital = scanLists.get(scanLists.count - 1);
            menu.openFor(0);
            compare(keys(), "edit,together,pin,remove");
            compare(menu.actions[1].text, "Scan with other lists…");
            compare(menu.actions[2].text, "Pin to Listen", "#801: every list's menu pins it");
            menu.openFor(1);
            compare(keys(), "edit,pin,remove", "a draft's own menu offers no scan");
            menu.openFor(0);
            menu.activate(1);
            var sheet = findChild(home, "scanTogetherSheet");
            tryCompare(sheet, "visible", true);
            findChild(sheet, "scanTogetherRow_" + hospital.uid).activate();
            findChild(sheet, "scanTogetherStart").clicked();
            tryCompare(sheet, "visible", false);
            var paths = testContext.lastStartArgs().filter(function (arg, i, all) {
                return i > 0 && all[i - 1] === "--trunk-scan";
            }).map(function (path) { return path.substring(path.lastIndexOf("/") + 1); });
            compare(paths.join(), "Scan.csv,Hospital.csv");
            compare(app.sessionStartCompanions.join(), hospital.uid);
            decoderHost.stop();
            prefs.onboardingDone = oldOnboarding;
        }

        // Issue #890: the sheet judges a list with the ones already switched on, as the start
        // would: a TETRA DMO list runs the session at 72 kHz, so an explicit 48 kHz list and it
        // join the card's App default list each alone, not together, whichever comes first.
        // Opens the card's More menu on Scan with other lists, after adding @a lists, and returns
        // the sheet.
        function openScanTogether(lists) {
            var app = appLoader.item;
            app.currentTab = 0;
            var home = findChild(app, "homeScreen");
            tryCompare(home, "visible", true);
            for (var list of lists)
                scanLists.add(list);
            var menu = findChild(home, "scanListManageSheet");
            menu.openFor(0);
            menu.activate(1);
            var sheet = findChild(home, "scanTogetherSheet");
            tryCompare(sheet, "visible", true);
            return sheet;
        }
        function p25List(name, extra) {
            return Object.assign({name: name, sourceType: "rtltcp", host: "127.0.0.1", port: 1234,
                entries: [{kind: "freq", name: "Ops", protocol: "p25", freqMhz: "852.5", enabled: true}]}, extra || {});
        }

        // Issue #890: the sheet judges a list with the ones already switched on, as the start
        // would: a TETRA DMO list runs the session at 72 kHz, so an explicit 48 kHz list and it
        // join the card's App default list each alone, not together, whichever comes first.
        function test_scan_with_other_lists_judges_the_set() {
            var oldOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            testContext.setPrefs("bandwidthKhz", 48);
            try {
                var sheet = openScanTogether([p25List("Narrow", {bandwidthKhz: 48}), {name: "Direct", sourceType: "rtltcp", host: "127.0.0.1", port: 1234,
                    entries: [{kind: "freq", name: "DMO", protocol: "tetra_dmo", freqMhz: "430.5", enabled: true}]}]);
                var narrow = scanLists.get(scanLists.count - 2);
                var direct = scanLists.get(scanLists.count - 1);
                verify(findChild(sheet, "scanTogetherRow_" + narrow.uid).enabled && findChild(sheet, "scanTogetherRow_" + direct.uid).enabled);
                findChild(sheet, "scanTogetherRow_" + narrow.uid).activate();
                compare(sheet.chosen.join(), narrow.uid);
                tryCompare(findChild(sheet, "scanTogetherRow_" + direct.uid), "enabled", false);
                compare(findChild(sheet, "scanTogetherRow_" + direct.uid).subtitle, "Different bandwidth");
                findChild(sheet, "scanTogetherRow_" + narrow.uid).activate();
                compare(sheet.chosen.length, 0);
                findChild(sheet, "scanTogetherRow_" + direct.uid).activate();
                compare(sheet.chosen.join(), direct.uid);
                tryCompare(findChild(sheet, "scanTogetherRow_" + narrow.uid), "enabled", false);
                compare(findChild(sheet, "scanTogetherRow_" + narrow.uid).subtitle, "Different bandwidth");
                findChild(sheet, "scanTogetherCancel").clicked();
            } finally {
                prefs.onboardingDone = oldOnboarding;
            }
        }

        // Issue #890: switching the TETRA DMO list off takes the session back to the app's 48 kHz, so
        // a list fixed at 72 kHz leaves the choice; a Default list beside it stays switched on.
        function test_scan_with_other_lists_keeps_compatible_lists_when_tetra_goes() {
            var oldOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            testContext.setPrefs("bandwidthKhz", 48);
            try {
                var sheet = openScanTogether([p25List("Wide", {bandwidthKhz: 72}), p25List("Beside"), {name: "Direct", sourceType: "rtltcp", host: "127.0.0.1", port: 1234,
                    entries: [{kind: "freq", name: "DMO", protocol: "tetra_dmo", freqMhz: "430.5", enabled: true}]}]);
                var wide = scanLists.get(scanLists.count - 3);
                var beside = scanLists.get(scanLists.count - 2);
                var direct = scanLists.get(scanLists.count - 1);
                findChild(sheet, "scanTogetherRow_" + direct.uid).activate();
                tryCompare(findChild(sheet, "scanTogetherRow_" + wide.uid), "enabled", true);
                findChild(sheet, "scanTogetherRow_" + wide.uid).activate();
                findChild(sheet, "scanTogetherRow_" + beside.uid).activate();
                compare(sheet.chosen.join(), [wide.uid, beside.uid, direct.uid].join());
                findChild(sheet, "scanTogetherRow_" + direct.uid).activate();
                tryCompare(sheet, "chosen", [beside.uid]);
                var besideRow = findChild(sheet, "scanTogetherRow_" + beside.uid);
                verify(besideRow.enabled && besideRow.checked, besideRow.subtitle);
                tryCompare(findChild(sheet, "scanTogetherRow_" + wide.uid), "enabled", false);
                compare(findChild(sheet, "scanTogetherRow_" + wide.uid).subtitle, "Different bandwidth");
                findChild(sheet, "scanTogetherCancel").clicked();
            } finally {
                prefs.onboardingDone = oldOnboarding;
            }
        }

        // A list removed while the sheet is open leaves the choice alone; the others it held stay
        // switched on and joinable, rather than every row being judged against a list that is gone.
        function test_scan_with_other_lists_keeps_choice_when_one_is_removed() {
            var oldOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            try {
                var sheet = openScanTogether([p25List("Spare A"), p25List("Spare B")]);
                var a = scanLists.get(scanLists.count - 2);
                var b = scanLists.get(scanLists.count - 1);
                findChild(sheet, "scanTogetherRow_" + a.uid).activate();
                findChild(sheet, "scanTogetherRow_" + b.uid).activate();
                compare(sheet.chosen.join(), [a.uid, b.uid].join());
                verify(scanLists.remove(scanLists.rowForUid(b.uid)));
                tryCompare(sheet, "chosen", [a.uid]);
                compare(sheet.chosenLists().length, 1);
                var row = findChild(sheet, "scanTogetherRow_" + a.uid);
                verify(row.enabled && row.checked, row.subtitle);
                compare(findChild(sheet, "scanTogetherRow_" + b.uid), null);
                compare(findChild(sheet, "scanTogetherStart").text, "Start 2 lists");
                findChild(sheet, "scanTogetherCancel").clicked();
            } finally {
                prefs.onboardingDone = oldOnboarding;
            }
        }

        function test_home_card_and_confirmed_start() {
            tryVerify(function () {
                return visualChild(appLoader.item, "scanListCard") !== null;
            });
            appLoader.item.startScanList(0);
            compare(prefs.lastStartedUid, "");
            compare(scanLists.get(0).lastHeard, 0);
            testContext.emitSessionInitialized();
            compare(prefs.lastStartedKind, "scan");
            compare(prefs.lastStartedUid, scanLists.get(0).uid);
            verify(scanLists.get(0).lastHeard > 0);
        }

        function test_csv_list_play_and_label() {
            var source = testContext.writeFixtureCsv("home-targets.csv",
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\nCSV target,p25-conventional,851500000,,,,\n");
            var result = testContext.importNow(source, "trunkTargets");
            verify(result.ok, result.detail || "Import failed");
            var app = appLoader.item;
            try {
                scanLists.update(0, {targetSource: "csv", targetsCsvPath: result.path});
                app.startScanList(0);
                compare(prefs.lastStartedUid, "");
                testContext.emitSessionInitialized();
                compare(prefs.lastStartedUid, scanLists.get(0).uid);
                testContext.setMetric("scanTargetId", "CSV target");
                compare(app.scanTargetLabel(), "CSV target");
                app.sessionSystem = null;
                compare(app.scanTargetLabel(), "CSV target");
                // Issue #782: a target CSV with a `label` column names the target by it, as its calls are named.
                testContext.setMetric("scanTargetLabel", "County P25, north");
                compare(app.scanTargetLabel(), "County P25, north");
                var monitor = visualChild(app, "monitorScreen");
                tryCompare(monitor, "scanTargetName", "County P25, north");
                var card = visualChild(app, "scanListCard");
                verify(card !== null);
                compare(card.entryCount, 1);
            } finally {
                testContext.setMetric("scanTargetId", "");
                testContext.setMetric("scanTargetLabel", "");
                decoderHost.stop();
                importedFiles.remove(importedFiles.rowForPath(result.path));
            }
        }

        // WP-S2: signal routing reuses permission handling and initialization recency.
        function test_auto_start_scan_request() {
            scanLists.update(0, {
                "sourceType": "usb"
            });
            testContext.setScanTestUsb(true, false);
            uiController.requestAutoStart("scan", scanLists.get(0).uid);
            compare(appLoader.item.awaitingUsbAccess, true);
            compare(uiController.autoStartBlocked, true);
            compare(prefs.lastStartedUid, "");
            testContext.setScanTestUsb(true, true);
            testContext.emitSessionInitialized();
            compare(prefs.lastStartedKind, "scan");
            compare(prefs.lastStartedUid, scanLists.get(0).uid);
        }

        function test_auto_start_overlay_gate() {
            var overlays = ["wizardOpen", "scanListOpen", "exploreSetupOpen", "diagnosticsOpen", "importsOpen", "radioReferenceOpen", "spectrumOpen", "talkgroupsOpen"];
            for (var i = 0; i < overlays.length; ++i) {
                appLoader.item[overlays[i]] = true;
                compare(uiController.autoStartBlocked, true);
                appLoader.item[overlays[i]] = false;
            }
            compare(uiController.autoStartBlocked, false);
        }

        function test_auto_start_site_chooser() {
            var onboardingDone = prefs.onboardingDone;
            prefs.onboardingDone = true;
            var enabled = prefs.autoStartOnAttach;
            var row = savedSystems.count;
            savedSystems.add({
                name: "Site",
                sourceType: "usb",
                freqMhz: "851.5",
                rrSid: 12,
                rrSiteId: 100
            });
            var chooser = findChild(appLoader.item, "siteChooserSheet");
            try {
                prefs.autoStartOnAttach = true;
                prefs.lastStartedKind = "saved";
                prefs.lastStartedUid = savedSystems.get(row).uid;
                testContext.setScanTestUsb(true, true);
                chooser.openFor(row);
                testContext.emitLocalDeviceAttached();
                compare(decoderHost.sessionState, 0);
                chooser.visible = false;
                wait(300);
                compare(decoderHost.sessionState, 0);
                testContext.emitLocalDeviceAttached();
                compare(decoderHost.sessionState, 1);
            } finally {
                chooser.visible = false;
                prefs.autoStartOnAttach = enabled;
                prefs.onboardingDone = onboardingDone;
                savedSystems.remove(row);
            }
        }

        function test_auto_start_card_sheet_data() {
            return [
                {
                    tag: "saved management menu",
                    kind: "saved"
                },
                {
                    tag: "scan list management menu",
                    kind: "scan"
                }
            ];
        }

        function test_auto_start_card_sheet(data) {
            var onboardingDone = prefs.onboardingDone;
            var enabled = prefs.autoStartOnAttach;
            var targetModel = data.kind === "saved" ? savedSystems : scanLists;
            var row = data.kind === "saved" ? savedSystems.count : 0;
            if (data.kind === "saved")
                savedSystems.add({
                    "name": "Manage attached system",
                    "sourceType": "usb",
                    "freqMhz": "851.5"
                });
            else
                scanLists.update(row, {
                    "sourceType": "usb"
                });
            var uid = targetModel.get(row).uid;
            var sheet = null;
            try {
                prefs.onboardingDone = true;
                prefs.autoStartOnAttach = true;
                prefs.lastStartedKind = data.kind;
                prefs.lastStartedUid = uid;
                testContext.setScanTestUsb(true, true);
                appLoader.item.currentTab = 0;
                findChild(appLoader.item, "homeScreen").showSection(data.kind === "scan" ? "scanLists" : "systems");
                compare(decoderHost.sessionState, 0);
                tryCompare(uiController, "autoStartBlocked", false);
                var card = data.kind === "scan" ? visualChild(appLoader.item, "scanListCard") : savedCard("Manage attached system");
                verify(card !== null);
                wait(200); // Let the shell's onboarding transition finish before the gesture.
                mousePress(card, card.width / 4, card.height / 2);
                wait(1000);
                mouseRelease(card, card.width / 4, card.height / 2);
                sheet = visualChild(appLoader.item, function (item) {
                    return data.kind === "saved" ? item.systemName === "Manage attached system" : item.listUid === uid && item.objectName === "scanListManageSheet";
                });
                verify(sheet !== null);
                tryCompare(sheet, "visible", true);
                testContext.emitLocalDeviceAttached();
                compare(decoderHost.sessionState, 0, "attachment must be consumed while a card sheet is open");
                compare(uiController.autoStartBlocked, true);
                compare(targetModel.getByUid(uid).lastHeard, 0);
                var cancel = visualChild(sheet, function (item) {
                    return item.text === "Cancel" && typeof item.clicked === "function";
                });
                verify(cancel !== null);
                mouseClick(cancel, cancel.width / 2, cancel.height / 2);
                tryCompare(sheet, "visible", false);
                tryCompare(uiController, "autoStartBlocked", false);
                wait(300); // A dismissed sheet must not retry the consumed attachment.
                compare(decoderHost.sessionState, 0);
                compare(targetModel.getByUid(uid).lastHeard, 0);
                // Positive control: a fresh attachment after dismissal is still actionable.
                testContext.emitLocalDeviceAttached();
                compare(decoderHost.sessionState, 1);
            } finally {
                if (sheet)
                    sheet.visible = false;
                appLoader.item.scanListOpen = false;
                prefs.autoStartOnAttach = enabled;
                prefs.onboardingDone = onboardingDone;
                if (data.kind === "saved")
                    savedSystems.remove(savedSystems.rowForUid(uid));
            }
        }

        // Issue #924 (C3): a readable attached serial starts only the target whose start names it, on the app receiver
        // while one is set; an unreadable one leaves the kind decision.
        function test_auto_start_attached_serial_data() {
            return [
                {
                    tag: "as saved",
                    receiver: {
                        "kind": ""
                    },
                    named: "00000002",
                    other: "00000001"
                },
                {
                    tag: "app receiver",
                    receiver: {
                        "kind": "usb",
                        "rtlSerial": "00000001"
                    },
                    named: "00000001",
                    other: "00000002"
                }
            ];
        }

        function test_auto_start_attached_serial(data) {
            var onboardingDone = prefs.onboardingDone;
            var enabled = prefs.autoStartOnAttach;
            var row = savedSystems.count;
            savedSystems.add({
                "name": "Attached serial system",
                "sourceType": "usb",
                "rtlSerial": "00000002",
                "freqMhz": "851.5"
            });
            var uid = savedSystems.get(row).uid;
            try {
                verify(prefs.setAppReceiver(data.receiver));
                prefs.onboardingDone = true;
                prefs.autoStartOnAttach = true;
                prefs.lastStartedKind = "saved";
                prefs.lastStartedUid = uid;
                testContext.setScanTestUsb(true, true);
                tryCompare(uiController, "autoStartBlocked", false);
                autoStartSpy.clear();
                testContext.emitLocalDeviceAttached("usb", data.other);
                compare(autoStartSpy.count, 0, "another dongle's serial starts nothing");
                testContext.emitLocalDeviceAttached("airspy", data.named);
                compare(autoStartSpy.count, 0);
                testContext.setLocalDeviceSerial(data.named);
                testContext.emitLocalDeviceAttached("usb", data.named);
                compare(autoStartSpy.count, 1);
                compare(decoderHost.sessionState, 1);
            } finally {
                testContext.setLocalDeviceSerial("");
                verify(prefs.setAppReceiver({
                    "kind": ""
                }));
                prefs.autoStartOnAttach = enabled;
                prefs.onboardingDone = onboardingDone;
                savedSystems.remove(savedSystems.rowForUid(uid));
            }
        }

        function test_auto_start_unreadable_serial() {
            var onboardingDone = prefs.onboardingDone;
            var enabled = prefs.autoStartOnAttach;
            var row = savedSystems.count;
            savedSystems.add({
                "name": "Unreadable serial system",
                "sourceType": "usb",
                "rtlSerial": "00000002",
                "freqMhz": "851.5"
            });
            var uid = savedSystems.get(row).uid;
            try {
                prefs.onboardingDone = true;
                prefs.autoStartOnAttach = true;
                prefs.lastStartedKind = "saved";
                prefs.lastStartedUid = uid;
                testContext.setScanTestUsb(true, true);
                tryCompare(uiController, "autoStartBlocked", false);
                testContext.setLocalDeviceSerial("00000002");
                autoStartSpy.clear();
                testContext.emitLocalDeviceAttached("usb", "");
                compare(autoStartSpy.count, 1);
                compare(decoderHost.sessionState, 1);
            } finally {
                testContext.setLocalDeviceSerial("");
                prefs.autoStartOnAttach = enabled;
                prefs.onboardingDone = onboardingDone;
                savedSystems.remove(savedSystems.rowForUid(uid));
            }
        }

        function test_auto_start_saved_request() {
            var row = savedSystems.count;
            savedSystems.add({
                "name": "Attached saved system",
                "sourceType": "usb",
                "freqMhz": "851.5"
            });
            var uid = savedSystems.get(row).uid;
            try {
                testContext.setScanTestUsb(true, true);
                uiController.requestAutoStart("saved", uid);
                compare(prefs.lastStartedUid, "");
                testContext.emitSessionInitialized();
                compare(prefs.lastStartedKind, "saved");
                compare(prefs.lastStartedUid, uid);
            } finally {
                savedSystems.remove(savedSystems.rowForUid(uid));
            }
        }

        function test_auto_start_failure_banner() {
            testContext.setScanTestAcceptStart(false);
            uiController.requestAutoStart("scan", scanLists.get(0).uid);
            verify(appLoader.item.startError.length > 0);
            verify(appLoader.item.showFailure);
            testContext.emitSessionInitialized();
            compare(prefs.lastStartedUid, "");
        }

        function test_auto_start_deleted_target() {
            uiController.requestAutoStart("scan", "deleted");
            compare(prefs.lastStartedUid, "");
            compare(scanLists.get(0).lastHeard, 0);
        }

        function test_usb_grant_resumes_scan_list() {
            scanLists.update(0, {
                "sourceType": "usb"
            });
            testContext.setScanTestUsb(true, false);
            appLoader.item.startScanList(0);
            compare(appLoader.item.awaitingUsbAccess, true);
            compare(prefs.lastStartedUid, "");
            testContext.setScanTestUsb(true, true);
            compare(appLoader.item.awaitingUsbAccess, false);
            compare(appLoader.item.sessionScanList, true);
            testContext.emitSessionInitialized();
            compare(prefs.lastStartedKind, "scan");
            compare(prefs.lastStartedUid, scanLists.get(0).uid);
        }

        function test_refused_host_start_does_not_touch() {
            testContext.setScanTestAcceptStart(false);
            appLoader.item.startScanList(0);
            testContext.emitSessionInitialized();
            compare(scanLists.get(0).lastHeard, 0);
            compare(prefs.lastStartedUid, "");
        }

        function test_recency_follows_uid_after_reorder() {
            scanLists.add(scanLists.get(0));
            var uid = scanLists.get(1).uid;
            appLoader.item.startScanList(1);
            scanLists.remove(0);
            testContext.emitSessionInitialized();
            compare(prefs.lastStartedUid, uid);
            verify(scanLists.getByUid(uid).lastHeard > 0);
        }

        function test_failed_start_does_not_touch() {
            appLoader.item.startScanList(0);
            decoderHost.stop();
            // INT-4: an unconfirmed stop has no initialization edge.
            compare(scanLists.get(0).lastHeard, 0);
            compare(prefs.lastStartedUid, "");
        }

        function test_late_initialization_after_idle_updates_recency() {
            appLoader.item.startScanList(0);
            decoderHost.stop();
            // Preserve INT-4: a delayed initialization confirmation is still authoritative.
            testContext.emitSessionInitialized();
            compare(prefs.lastStartedKind, "scan");
            compare(prefs.lastStartedUid, scanLists.get(0).uid);
            verify(scanLists.get(0).lastHeard > 0);
        }

        function test_running_fallback_follows_scan_uid() {
            scanLists.add(scanLists.get(0));
            var uid = scanLists.get(1).uid;
            appLoader.item.startScanList(1);
            compare(appLoader.item.sessionRow, -1);
            scanLists.remove(0);
            testContext.setLifecyclePhase(2);
            compare(prefs.lastStartedKind, "scan");
            compare(prefs.lastStartedUid, uid);
            verify(scanLists.getByUid(uid).lastHeard > 0);
        }

        name: "HomeScanLists"
        when: windowShown
    }
}
