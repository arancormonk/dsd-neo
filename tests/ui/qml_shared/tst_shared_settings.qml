// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Settings while the terminal program has the same ones: one that it changed too is not saved. The page says so above
// everything, shows what is stored, and leaves what was typed.
Item {
    id: root

    width: 420
    height: 900

    Loader { id: screenLoader; anchors.fill: parent }

    TestCase {
        name: "SharedSettings"
        when: windowShown

        property var screen: null

        function init() {
            sharedFolder.setBusy(false);
            testContext.useLifecycleHost(true);
            testContext.resetCommands();
            theirs({"tuner/gainDb": 30, "tuner/ppm": 0, "radio/squelch": "auto+9", "decode/autoPpm": false, "recording/recordCalls": false});
            screenLoader.source = uiDir + "/SettingsScreen.qml";
            screen = screenLoader.item;
            verify(screen !== null);
            screen.advancedOpen = true;
            waitForRendering(screen);
        }
        function cleanup() {
            screenLoader.source = "";
            sharedFolder.setBusy(false);
            testContext.setRadioReference("buildHasAppKey", false);
            testContext.setRadioReference("credentialsReady", false);
            testContext.setMetric("optionsKnown", false);
            testContext.setMetric("siteProtocol", "");
            testContext.setMetric("dmrRasDetected", false);
            testContext.setMetric("dmrRasNeedsRelaxed", false);
            testContext.useLifecycleHost(false);
            testContext.resetCommands();
        }

        // What the other program saves, and a save of this one, which takes it over.
        function change(settings) {
            var stored = JSON.parse(sharedFolder.read("library/settings.json") || "{}");
            verify(sharedFolder.write("library/settings.json", JSON.stringify(Object.assign(stored, settings))));
        }
        function theirs(settings) {
            change(settings);
            prefs.hangtimeSec = prefs.hangtimeSec === 3 ? 4 : 3;
            if (!prefs.lastSave().ok) // nobody could read as the window started: this one read
                prefs.hangtimeSec = prefs.hangtimeSec === 3 ? 4 : 3;
            compare(prefs.lastSave().ok, true, prefs.lastSave().text);
        }
        function line() {
            return findChild(screen, "settingsRefused");
        }

        function test_a_refused_choice() {
            change({"radio/squelch": "auto+12"});
            var said = screen.announcements;
            findChild(screen, "settingsSquelchMode").selected(2);
            verify(line().visible);
            compare(line().text, "Squelch was not saved: another program changed it too.");
            compare(line().Accessible.role, Accessible.AlertMessage);
            tryCompare(screen, "announcements", said + 1);
            compare(screen.announced, line().text);
            compare(findChild(screen, "settingsSquelchMargin").text, "+12 dB", "what is stored is not shown");
            waitForRendering(screen);
            verify(findChild(screen, "settingsScroll").y >= line().y + line().height, "the page lies over it");
            findChild(screen, "settingsSquelchMode").selected(2);
            compare(prefs.squelch, "noise+12");
            verify(!line().visible, "said of a setting that is saved");
        }

        // Nothing is another setting then, so nothing tells a control that moved by itself.
        function test_while_the_lists_are_busy() {
            theirs({"tuner/bandwidthKhz": 48});
            sharedFolder.setBusy(true);
            var bandwidth = findChild(screen, "settingsBandwidth");
            var shown = bandwidth.currentIndex;
            bandwidth.forceActiveFocus();
            keyClick(Qt.Key_Up);
            verify(line().visible && line().text.indexOf("Bandwidth was not saved. ") === 0, line().text);
            compare(prefs.bandwidthKhz, 48);
            compare(bandwidth.currentIndex, shown, "a bandwidth is shown that is not stored");
            var mode = findChild(screen, "settingsSquelchMode");
            var chosen = mode.currentIndex;
            mode.selected(2);
            compare(line().text.indexOf("Squelch was not saved. "), 0);
            compare(mode.currentIndex, chosen);
            var gain = findChild(screen, "settingsGainMode");
            chosen = gain.currentIndex;
            gain.selected(0);
            compare(line().text.indexOf("Tuner gain was not saved. "), 0);
            compare(gain.currentIndex, chosen);
            sharedFolder.setBusy(false);
            keyClick(Qt.Key_Up);
            compare(prefs.bandwidthKhz, 24, "the next try does not begin with what is stored");
            compare(bandwidth.currentIndex, shown - 1);
        }

        // The gain's editor has a mode of its own: it goes back with the setting.
        function test_a_refused_gain_mode() {
            change({"tuner/gainDb": 25});
            screen.chooseGainMode(1);
            compare(line().text, "Tuner gain was not saved: another program changed it too (now 25).");
            compare(findChild(screen, "settingsGainDb").text, "25");
            compare(prefs.gainDb, 25);
            verify(screen.chooseGainMode(1) === undefined && prefs.gainDb === 0 && !line().visible);
        }

        // Each field that is typed in; Enter, which ends an edit twice, saves nothing over what was just refused.
        function test_a_typed_text_stays_data() {
            return [
                {tag: "ppm", key: "tuner/ppm", field: "settingsPpm", property: "ppm", theirs: 5, typed: "17", value: 17, text: "PPM correction was not saved: another program changed it too."},
                {tag: "hang time", key: "decode/hangtimeSec", field: "hangtimePreferenceField", property: "hangtimeSec", theirs: 7.5, typed: "9.5", value: 9.5, text: ""},
                {tag: "gain", key: "tuner/gainDb", field: "settingsGainDb", property: "gainDb", theirs: 21, typed: "40", value: 40, text: "Tuner gain was not saved: another program changed it too (now 21)."},
                {tag: "arguments", key: "decode/extraArgs", field: "settingsExtraArgs", property: "extraArgs", theirs: "-X", typed: "-Z", value: "-Z", text: ""}
            ];
        }
        function test_a_typed_text_stays(row) {
            var field = findChild(screen, row.field);
            change({[row.key]: row.theirs});
            field.input.forceActiveFocus();
            field.input.selectAll();
            for (var key of row.typed)
                keyClick(key);
            keyClick(Qt.Key_Return);
            tryVerify(function () { return field.notSaved.length > 0; });
            if (row.text)
                compare(field.notSaved, row.text);
            compare(screen.announced, field.notSaved);
            verify(!line().visible, "said twice");
            compare(prefs[row.property], row.theirs);
            tryCompare(field, "text", row.typed);
            // Another setting that is saved, the page left, and the keyboard passing through change nothing.
            var said = field.notSaved;
            prefs.recordUnknownOnly = !prefs.recordUnknownOnly;
            screen.visible = false;
            screen.visible = true;
            field.input.forceActiveFocus();
            screen.forceActiveFocus();
            wait(0);
            compare(field.notSaved, said);
            compare(field.text, row.typed);
            compare(prefs[row.property], row.theirs, "the keyboard passed through and saved it");
            field.input.forceActiveFocus();
            keyClick(Qt.Key_Return);
            compare(prefs[row.property], row.value, "what was typed cannot be saved again");
            compare(field.notSaved, "");
            // The field still follows the setting.
            change({[row.key]: row.theirs});
            prefs.recordUnknownOnly = !prefs.recordUnknownOnly;
            compare(field.text, row.tag === "hang time" ? row.theirs.toFixed(1) : String(row.theirs));
        }

        // Automatic is what is stored by now: the gain that was typed stays in its field, with the sentence.
        function test_a_gain_that_automatic_took_over() {
            var field = findChild(screen, "settingsGainDb");
            change({"tuner/gainDb": 0});
            field.input.forceActiveFocus();
            field.input.selectAll();
            keyClick("4");
            keyClick("0");
            keyClick(Qt.Key_Return);
            tryVerify(function () { return field.notSaved.length > 0; });
            verify(field.visible, "nothing says it");
            compare(field.text, "40");
            compare(prefs.gainDb, 0);
            field.input.forceActiveFocus();
            keyClick(Qt.Key_Return);
            compare(prefs.gainDb, 40);
            compare(field.notSaved, "");
        }

        function test_a_text_that_is_set_back() {
            var field = findChild(screen, "settingsPpm");
            change({"tuner/ppm": 5});
            field.input.forceActiveFocus();
            field.input.selectAll();
            keyClick("7");
            keyClick(Qt.Key_Return);
            verify(field.notSaved.length > 0);
            field.input.forceActiveFocus();
            field.input.selectAll();
            keyClick("5");
            keyClick(Qt.Key_Return);
            compare(field.notSaved, "");
            compare(prefs.ppm, 5);
        }

        // The running session takes the choice all the same, and the line says so.
        function test_the_session_was_asked() {
            testContext.setMetric("optionsKnown", true);
            testContext.setMetric("relaxedCrcConfigured", false);
            testContext.setLifecyclePhase(2);
            theirs({"decode/relaxedCrc": false});
            sharedFolder.setBusy(true);
            screen.setRelaxedCrc(true);
            compare(commands.relaxedCrcRequests(), [true]);
            compare(prefs.relaxedCrc, false);
            compare(line().text, prefs.lastSave().text + " The running session was asked for your choice.");
            verify(line().text.indexOf("Relaxed CRC was not saved. ") === 0, line().text);
            screen.gainEdited = false;
            screen.chooseGainMode(1);
            compare(line().text, prefs.lastSave().text, "the session is not asked for the gain");
        }

        // What a refusal says of the running session is about its own choice, whatever is chosen after it.
        function test_the_session_refused_it() {
            testContext.setLifecyclePhase(2);
            theirs({"recording/recordCalls": true, "recording/recordUnknownOnly": false, "recording/analogMaxGapMs": 1000});
            commands.setRecordingAccepted(false);
            sharedFolder.setBusy(true);
            screen.setAnalogMaxGap(1500);
            var said = line().text;
            compare(said, prefs.lastSave().text);
            sharedFolder.setBusy(false);
            commands.setRecordingAccepted(true);
            screen.setRecordUnknownOnly(true);
            verify(prefs.recordUnknownOnly);
            compare(line().text, said);
        }

        // Settings that were never read show as their defaults, and the page says that they could not be read.
        function test_settings_that_were_never_read() {
            change({"tuner/ppm": 9});
            verify(sharedFolder.setSettingsAway(true));
            testContext.renewPrefs();
            screenLoader.source = "";
            screenLoader.source = uiDir + "/SettingsScreen.qml";
            screen = screenLoader.item;
            compare(line().text, "Your lists cannot be read now. Nothing was changed.");
            verify(line().visible);
            verify(sharedFolder.setSettingsAway(false));
            prefs.readSettings();
            verify(!line().visible);
            compare(prefs.ppm, 9);
            compare(findChild(screen, "settingsPpm").text, "9");
        }

        function test_site_sheet() {
            theirs({"decode/relaxedCrc": false});
            testContext.setMetric("siteProtocol", "DMR");
            testContext.setMetric("dmrRasDetected", true);
            testContext.setMetric("dmrRasNeedsRelaxed", true);
            testContext.setMetric("relaxedCrcConfigured", false);
            screenLoader.source = uiDir + "/SiteSheet.qml";
            sharedFolder.setBusy(true);
            screenLoader.item.turnOnRelaxedCrc();
            var sheet = screenLoader.item;
            var refusal = prefs.lastSave().text;
            var line = findChild(sheet, "siteRelaxedCrcNotSaved");
            verify(refusal.length > 0);
            compare(line.text, refusal);
            compare(sheet.announced, refusal);
            // The running session takes it: later ones do not have it all the same.
            testContext.setMetric("relaxedCrcConfigured", true);
            verify(!sheet.relaxedCrcPending);
            compare(line.text, refusal);
            sharedFolder.setBusy(false);
            prefs.relaxedCrc = true;
            compare(line.text, "", "said of a setting that is saved");
            theirs({"decode/relaxedCrc": false});
            testContext.setMetric("relaxedCrcConfigured", false);
            sharedFolder.setBusy(true);
            sheet.turnOnRelaxedCrc();
            verify(line.text.length > 0);
            sheet.visible = !sheet.visible;
            compare(line.text, "", "the sheet was closed");
        }

        // What was not saved does not apply at the next start.
        function test_recording_that_is_not_saved_data() {
            return [{tag: "record-calls", call: "setRecordCalls", value: true},
                    {tag: "unknown-only", call: "setRecordUnknownOnly", value: true},
                    {tag: "pause-hold", call: "setAnalogMaxGap", value: 1500},
                    {tag: "pre-roll", call: "setAnalogPreroll", value: 300}];
        }
        function test_recording_that_is_not_saved(row) {
            testContext.setLifecyclePhase(2);
            theirs({"recording/recordCalls": row.call !== "setRecordCalls", "recording/recordUnknownOnly": false,
                    "recording/analogMaxGapMs": 1000, "recording/analogPrerollMs": 200});
            commands.setRecordingAccepted(false);
            sharedFolder.setBusy(true);
            screen[row.call](row.value);
            compare(screen.recordingSessionNotices.map(function (note) { return note.text; }), ["Couldn't change the running session."]);
            sharedFolder.setBusy(false);
            screen[row.call](row.value);
            compare(screen.recordingSessionNotices.map(function (note) { return note.text; }),
                    ["Couldn't change the running session. Applies at the next start."]);
            commands.setRecordingAccepted(true);
        }

        // What the fields show is checked only once it is stored.
        function test_account() {
            theirs({"rr/username": "old", "rr/appKey": ""});
            testContext.setRadioReference("buildHasAppKey", false);
            testContext.setRadioReference("credentialsReady", true);
            screenLoader.source = uiDir + "/RadioReferenceAccountScreen.qml";
            var account = screenLoader.item;
            var field = findChild(account, "radioReferenceUsernameField");
            compare(field.text, "old");
            change({"rr/username": "theirs"});
            var checks = testContext.radioReferenceAccountChecks();
            field.input.forceActiveFocus();
            field.input.selectAll();
            for (var key of "mine")
                keyClick(key);
            keyClick(Qt.Key_Return);
            compare(field.notSaved, "RadioReference username was not saved: another program changed it too.");
            compare(field.text, "mine");
            compare(prefs.rrUsername, "theirs");
            // An application key that is saved does not make up for the username.
            var key = findChild(account, "radioReferenceAppKeyField");
            key.text = "0a0b";
            key.editingFinished();
            compare(prefs.rrAppKey, "0a0b");
            verify(field.notSaved.length > 0);
            // The password is for the account that is shown, and waits for it.
            var password = findChild(account, "radioReferencePasswordField");
            var handed = testContext.radioReferencePasswordsSet();
            password.input.forceActiveFocus();
            keyClick("p");
            keyClick(Qt.Key_Return);
            compare(testContext.radioReferencePasswordsSet(), handed, "the password went to another account");
            compare(testContext.radioReferenceAccountChecks(), checks, "another account was checked than is shown");
            field.input.forceActiveFocus();
            keyClick(Qt.Key_Return);
            compare(prefs.rrUsername, "mine");
            compare(field.notSaved, "");
            compare(password.text, "p");
            compare(testContext.radioReferencePasswordsSet(), handed + 1);
            compare(testContext.radioReferenceAccountChecks(), checks + 1);
        }

        // A password is for the name that the field showed as it was typed.
        function test_a_password_goes_with_its_name_data() {
            return [{tag: "another one is saved", first: "", then: "bob", passwords: 0},
                    {tag: "the stored one is set back", first: "old", then: "old", passwords: 0},
                    {tag: "its own is saved", first: "", then: "alice", passwords: 1}];
        }
        function test_a_password_goes_with_its_name(row) {
            theirs({"rr/username": row.first, "rr/appKey": "0a"});
            testContext.setRadioReference("buildHasAppKey", false);
            testContext.setRadioReference("credentialsReady", true);
            screenLoader.source = uiDir + "/RadioReferenceAccountScreen.qml";
            var field = findChild(screenLoader.item, "radioReferenceUsernameField");
            var password = findChild(screenLoader.item, "radioReferencePasswordField");
            function type(text) {
                field.input.forceActiveFocus();
                field.input.selectAll();
                for (var key of text)
                    keyClick(key);
                keyClick(Qt.Key_Return);
            }
            var handed = testContext.radioReferencePasswordsSet();
            sharedFolder.setBusy(true);
            type("alice");
            verify(field.notSaved.length > 0);
            password.input.forceActiveFocus();
            keyClick("p");
            keyClick(Qt.Key_Return);
            sharedFolder.setBusy(false);
            type(row.then);
            compare(prefs.rrUsername, row.then);
            compare(field.notSaved, "", "the refusal is of a name that was given up");
            compare(testContext.radioReferencePasswordsSet(), handed + row.passwords);
            compare(password.text, row.passwords ? "p" : "");
        }

        // Another name takes it away as soon as it is shown, also while that one is refused too.
        function test_a_password_is_not_for_the_next_name() {
            theirs({"rr/username": "", "rr/appKey": "0a"});
            testContext.setRadioReference("buildHasAppKey", false);
            testContext.setRadioReference("credentialsReady", true);
            screenLoader.source = uiDir + "/RadioReferenceAccountScreen.qml";
            var field = findChild(screenLoader.item, "radioReferenceUsernameField");
            var password = findChild(screenLoader.item, "radioReferencePasswordField");
            function type(into, text) {
                into.input.forceActiveFocus();
                into.input.selectAll();
                for (var key of text)
                    keyClick(key);
                keyClick(Qt.Key_Return);
            }
            sharedFolder.setBusy(true);
            type(field, "alice");
            type(password, "p");
            compare(password.text, "p");
            type(field, "bob");
            verify(field.notSaved.length > 0);
            compare(password.text, "");
            // Shown instead of one that was refused: what is stored by now.
            type(password, "q");
            compare(password.text, "q");
            sharedFolder.setBusy(false);
            theirs({"rr/username": "carol"});
            compare(field.text, "carol");
            compare(password.text, "");
        }

        // Typed before there was any username, it waits in the field for the first one that is stored, or goes.
        function test_a_password_typed_first() {
            theirs({"rr/username": "", "rr/appKey": "0a"});
            testContext.setRadioReference("buildHasAppKey", false);
            testContext.setRadioReference("credentialsReady", true);
            screenLoader.source = uiDir + "/RadioReferenceAccountScreen.qml";
            var field = findChild(screenLoader.item, "radioReferenceUsernameField");
            var password = findChild(screenLoader.item, "radioReferencePasswordField");
            function type(into, text) {
                into.input.forceActiveFocus();
                into.input.selectAll();
                for (var key of text)
                    keyClick(key);
                keyClick(Qt.Key_Return);
            }
            var handed = testContext.radioReferencePasswordsSet();
            type(password, "p");
            compare(testContext.radioReferencePasswordsSet(), handed, "it has no account yet");
            sharedFolder.setBusy(true);
            type(field, "alice");
            sharedFolder.setBusy(false);
            type(field, "bob");
            compare(prefs.rrUsername, "bob");
            compare(password.text, "");
            compare(testContext.radioReferencePasswordsSet(), handed, "it was for another account");

            theirs({"rr/username": ""});
            type(password, "q");
            compare(testContext.radioReferencePasswordsSet(), handed);
            type(field, "carol");
            compare(testContext.radioReferencePasswordsSet(), handed + 1);
        }

        // Check account hands over a password that waited for what its tap saves.
        function test_check_account_takes_what_waits() {
            theirs({"rr/username": "me", "rr/appKey": "0a"});
            testContext.setRadioReference("buildHasAppKey", false);
            testContext.setRadioReference("credentialsReady", true);
            screenLoader.source = uiDir + "/RadioReferenceAccountScreen.qml";
            var key = findChild(screenLoader.item, "radioReferenceAppKeyField");
            var password = findChild(screenLoader.item, "radioReferencePasswordField");
            sharedFolder.setBusy(true);
            key.input.forceActiveFocus();
            key.input.selectAll();
            keyClick("b");
            keyClick(Qt.Key_Return);
            verify(key.notSaved.length > 0);
            var handed = testContext.radioReferencePasswordsSet();
            var checks = testContext.radioReferenceAccountChecks();
            password.input.forceActiveFocus();
            keyClick("p");
            keyClick(Qt.Key_Return);
            compare(testContext.radioReferencePasswordsSet(), handed);
            sharedFolder.setBusy(false);
            key.input.forceActiveFocus();
            keyClick("c");
            findChild(screenLoader.item, "radioReferenceCheckAccountButton").clicked();
            compare(prefs.rrAppKey, "bc");
            compare(testContext.radioReferencePasswordsSet(), handed + 1, "the one before it was checked");
            compare(testContext.radioReferenceAccountChecks(), checks + 1);
        }

        // The choice of a receiver keeps its sheet open, with what the other program did.
        function test_receiver_sheet() {
            theirs({"receiver/choice": "{\"kind\":\"usb\",\"rtlSerial\":\"1\"}"});
            findChild(screen, "settingsReceiverRow").activate();
            var sheet = findChild(screen, "appReceiverSheet");
            verify(sheet.visible);
            findChild(sheet, "appReceiverKind_rtltcp").activate();
            findChild(sheet, "appReceiverHost").text = "radio.example";
            change({"receiver/choice": "{\"kind\":\"usb\",\"rtlSerial\":\"2\"}"});
            findChild(sheet, "appReceiverSave").clicked();
            verify(sheet.visible);
            compare(findChild(sheet, "appReceiverValidation").text, prefs.lastSave().text);
            verify(prefs.lastSave().text.indexOf("another program changed it too") > 0);
            compare(prefs.appReceiver.rtlSerial, "2");
            compare(findChild(sheet, "appReceiverHost").text, "radio.example");
            findChild(sheet, "appReceiverSave").clicked();
            verify(!sheet.visible);
            compare(prefs.appReceiver.host, "radio.example");
        }

        // A pin that is not saved says so where it was asked for: on Home, and in the sheets that pin.
        function test_a_refused_pin_data() {
            return [{tag: "home", page: "HomeScreen.qml"}, {tag: "sites", page: "SiteChooserSheet.qml"}, {tag: "pinned", page: "PinnedSheet.qml"}];
        }
        function test_a_refused_pin(row) {
            theirs({"listen/pinned": "[]"});
            screenLoader.source = uiDir + "/" + row.page;
            var page = screenLoader.item;
            page.visible = true;
            waitForRendering(page);
            var said = findChild(page, "pinRefusal");
            verify(!said.visible);
            sharedFolder.setBusy(true);
            listenPins.pin("explore", "");
            verify(said.visible);
            compare(said.text, "Pinned: " + prefs.lastSave().text);
            compare(said.announcements, 1);
            sharedFolder.setBusy(false);
            listenPins.pin("explore", "");
            verify(listenPins.isPinned("explore", "") && !said.visible);
            listenPins.unpin("explore", "");
            // No room for it: as many are stored as can be.
            theirs({"listen/pinned": JSON.stringify([1, 2, 3, 4, 5, 6].map(function (id) { return {kind: "scan", uid: "gone" + id}; }))});
            listenPins.pin("explore", "");
            verify(said.visible && said.text.length > "Pinned: ".length);
            theirs({"listen/pinned": "[]"});
        }

        // The keyboard stays on the row whose Unpin was refused.
        function test_a_refused_unpin_keeps_the_keyboard() {
            theirs({"listen/pinned": "[]"});
            listenPins.pin("explore", "");
            listenPins.pin("search", "");
            screenLoader.source = uiDir + "/PinnedSheet.qml";
            screenLoader.item.visible = true;
            waitForRendering(screenLoader.item);
            var buttons = [];
            (function walk(item) {
                for (var child of item.children) {
                    if (child.objectName === "pinnedSheetUnpin")
                        buttons.push(child);
                    walk(child);
                }
            })(screenLoader.item);
            compare(buttons.length, 2);
            buttons[0].forceActiveFocus();
            sharedFolder.setBusy(true);
            keyClick(Qt.Key_Return);
            compare(listenPins.count, 2);
            verify(buttons[0].activeFocus, "the keyboard is on another pin");
            sharedFolder.setBusy(false);
            keyClick(Qt.Key_Return);
            compare(listenPins.count, 1);
            verify(listenPins.isPinned("search", ""));
            listenPins.unpin("search", "");
        }

        function test_leaving_ends_it() {
            change({"radio/squelch": "off"});
            findChild(screen, "settingsSquelchMode").selected(2);
            verify(line().visible);
            screen.visible = false;
            screen.visible = true;
            verify(!line().visible);
        }
    }
}
