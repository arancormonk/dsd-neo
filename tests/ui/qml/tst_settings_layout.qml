// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

Item {
    width: 420
    height: 900
    Loader { id: appLoader; anchors.fill: parent }
    FakeRadioReference { id: fakeAccount }
    TextEdit { id: clipboardProbe; visible: false }

    TestCase {
        name: "SettingsLayout"
        when: windowShown
        property var app
        property var settings
        property bool previousBuildHasAppKey: false

        function init() {
            previousBuildHasAppKey = radioReference.buildHasAppKey;
            testContext.useLifecycleHost(true);
            prefs.onboardingDone = true;
            testContext.setRadioReference("available", true);
            appLoader.source = uiDir + "/Main.qml";
            app = appLoader.item;
            verify(app !== null);
            app.currentTab = 2;
            settings = findChild(app, "idleSettingsScreen");
            verify(settings !== null);
            tryVerify(function () { return settings.visible && settings.opacity > 0.9; });
        }

        function cleanup() {
            appLoader.source = "";
            Ui.Theme.resetFontScale();
            prefs.compactView = false;
            prefs.chooseFilesInApp = false;
            testContext.setFileBrowserSupported(false);
            testContext.useRadioReferenceModel(null);
            rrSavedPassword.reset();
            testContext.setRadioReference("accountState", 0);
            testContext.setRadioReference("accountMessage", "");
            testContext.setRadioReference("statusText", "");
            testContext.setRadioReference("hasPassword", false);
            testContext.setRadioReference("buildHasAppKey", previousBuildHasAppKey);
            testContext.setRadioReference("available", false);
            testContext.setRadioReference("credentialsReady", false);
            testContext.useLifecycleHost(false);
        }

        function test_group_order_and_disclosure() {
            var names = ["Appearance", "Units", "Listening", "Receiver · next start", "Decoding · next start",
                         "Radio defaults · next start", "Libraries", "Account", "Backup", "About & support"];
            var headers = ["Appearance", "Units", "Listening", "Receiver", "Decoding", "RadioDefaults", "Libraries", "Account", "Backup", "Support"];
            var previousY = -1;
            for (var i = 0; i < names.length; ++i) {
                var header = findChild(settings, "settings" + headers[i] + "Header");
                verify(header !== null, names[i]);
                compare(header.text, names[i]);
                var y = header.mapToItem(settings, 0, 0).y;
                verify(y > previousY, names[i] + " is out of order");
                previousY = y;
            }
            compare(settings.advancedOpen, false);
            var scroll = findChild(settings, "settingsScroll");
            var header = findChild(settings, "settingsRadioDefaultsHeader");
            scroll.contentY += header.mapToItem(scroll, 0, 0).y - 100;
            waitForRendering(settings);
            mouseClick(header);
            compare(settings.advancedOpen, true);
            compare(findChild(settings, "settingsImportsRow").subtitle,
                    "Channel maps, talkgroups, keys, band plans, radio IDs");
        }

        function test_destinations_data() {
            return [
                {tag: "imports", row: "settingsImportsRow", flag: "importsOpen", screen: "importsScreen"},
                {tag: "account", row: "settingsAccountRow", flag: "radioReferenceAccountOpen", screen: "radioReferenceAccountScreen"},
                {tag: "diagnostics", row: "settingsDiagnosticsRow", flag: "diagnosticsOpen", screen: "diagnosticsScreen"},
                {tag: "licenses", row: "settingsLicensesRow", flag: "licensesOpen", screen: "licensesScreen"},
                {tag: "call-recordings", row: "manageCallRecordingsRow", flag: "callRecordingsOpen", screen: "callRecordingsScreen"}
            ];
        }

        function test_destinations(data) {
            // Account management remains reachable after login.
            testContext.setRadioReference("credentialsReady", true);
            var row = findChild(settings, data.row);
            verify(row !== null);
            row.activate();
            compare(app[data.flag], true);
            tryVerify(function () { return findChild(app, data.screen).visible; });
            compare(uiController.autoStartBlocked, true);
            app.requestBack();
            compare(app[data.flag], false);
            compare(app.currentTab, 2);
        }

        function test_account_availability() {
            var row = findChild(settings, "settingsAccountRow");
            verify(row.visible);
            testContext.setRadioReference("available", false);
            tryCompare(row, "visible", false);
        }

        function test_import_companion_back_and_radioreference_route() {
            app.requestActivate();
            tryCompare(app, "active", true);
            findChild(settings, "settingsImportsRow").activate();
            var imports = findChild(app, "importsScreen");
            tryCompare(imports, "enabled", true);
            var flow = findChild(imports, "importsCsvImport");
            var source = testContext.writeFixtureCsv("settings-companion.csv",
                    "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,missing.csv\n");
            verify(source.length > 0);
            var count = importedFiles.count;
            flow.begin(source, "Map.csv", "chan", imports.importContext());
            var sheet = findChild(flow, "csvCompanionSheet");
            tryCompare(sheet, "visible", true);
            tryVerify(function () { return flow.requiredFiles.length > 0; }, 5000, "the companions are asked for");
            tryVerify(function () { return sheet.activeFocus; });
            compare(uiController.autoStartBlocked, true);
            keyClick(Qt.Key_Escape);
            tryCompare(sheet, "visible", false);
            compare(flow.active, false);
            compare(imports.pendingRow, -1);
            compare(imports.notice, "");
            compare(importedFiles.count, count);
            compare(app.importsOpen, true);
            findChild(imports, "importFromRadioReferenceButton").activate();
            tryCompare(app, "radioReferenceOpen", true);
            compare(app.radioReferenceAccountOpen, false);
            app.requestBack();
            compare(app.radioReferenceOpen, false);
            compare(app.importsOpen, true);
            app.requestBack();
            compare(app.importsOpen, false);
            compare(app.currentTab, 2);
        }

        // Issue #829: Back off Imported files clears importsOpen in Main
        // directly; a pick still out ends with the screen, and its late
        // answer imports nothing.
        function test_imports_back_ends_a_pick() {
            app.importsOpen = true;
            var imports = findChild(app, "importsScreen");
            tryCompare(imports, "visible", true);
            var flow = findChild(imports, "importsCsvImport");
            var count = importedFiles.count;
            imports.pendingRow = -1;
            imports.pendingType = "group";
            imports.importPickedFile();
            var id = testContext.lastDocumentRequest().id;
            verify(flow.active);
            app.requestBack();
            compare(app.importsOpen, false);
            tryCompare(imports, "visible", false);
            verify(!flow.active, "Back ended the pick");
            var path = testContext.writeFixtureCsv("late-back-groups.csv", "id,mode,name\n1,A,Late\n");
            testContext.answerDocumentPicked(id, testContext.fileUrl(path), "late.csv", false);
            compare(importedFiles.count, count, "nothing was imported");
            compare(imports.notice, "");
        }

        // Issue #829: Save clears wizardOpen in Main directly; a CSV pick
        // still out ends with the wizard, and its late answer fills nothing.
        function test_wizard_save_ends_a_csv_pick() {
            var wizard = findChild(app, "wizardScreen");
            wizard.openForAdd(false);
            app.wizardOpen = true;
            tryCompare(wizard, "visible", true);
            var flow = findChild(wizard, "wizardCsvImport");
            var systems = savedSystems.count;
            var count = importedFiles.count;
            wizard.nameText = "Save route";
            wizard.pickerTarget = "chan";
            wizard.importCsvFile();
            var id = testContext.lastDocumentRequest().id;
            verify(flow.active);
            try {
                wizard.commit();
                compare(savedSystems.count, systems + 1);
                compare(app.wizardOpen, false);
                tryCompare(wizard, "visible", false);
                verify(!flow.active, "Save ended the pick");
                var path = testContext.writeFixtureCsv("late-save-map.csv", "channel,frequency\n1,851012500\n");
                testContext.answerDocumentPicked(id, testContext.fileUrl(path), "late.csv", false);
                compare(importedFiles.count, count, "nothing was imported");
                compare(wizard.chanCsvPath, "");
            } finally {
                while (savedSystems.count > systems)
                    savedSystems.remove(savedSystems.count - 1);
            }
        }

        function test_account_edits_persist() {
            var oldUsername = prefs.rrUsername;
            var oldKey = prefs.rrAppKey;
            testContext.setRadioReference("buildHasAppKey", false);
            findChild(settings, "settingsAccountRow").activate();
            var account = findChild(app, "radioReferenceAccountScreen");
            var username = findChild(account, "radioReferenceUsernameField");
            var key = findChild(account, "radioReferenceAppKeyField");
            var password = findChild(account, "radioReferencePasswordField");
            verify(password !== null && password.visible, "Settings must ask for the password it signs in with");
            compare(username.label, "Username");
            compare(password.label, "Password");
            compare(key.label, "Application key");
            var checks = testContext.radioReferenceAccountChecks();
            username.text = "account-fixture";
            username.editingFinished();
            key.text = "fixture-key";
            key.editingFinished();
            compare(testContext.radioReferenceAccountChecks(), checks, "a check was sent with no password to send");
            app.requestBack();
            compare(prefs.rrUsername, "account-fixture");
            compare(prefs.rrAppKey, "fixture-key");
            findChild(settings, "settingsAccountRow").activate();
            compare(username.text, "account-fixture");
            compare(key.text, "fixture-key");
            prefs.rrUsername = oldUsername;
            prefs.rrAppKey = oldKey;
        }

        function openAccount() {
            findChild(settings, "settingsAccountRow").activate();
            var account = findChild(app, "radioReferenceAccountScreen");
            tryVerify(function () { return account.visible; });
            return account;
        }
        // Typed in, as a keyboard does, so the field keeps its prefs binding.
        function typeInto(field, value) {
            field.input.forceActiveFocus();
            field.input.remove(0, field.input.text.length);
            field.input.insert(0, value);
        }

        // Regression (B1, B2): the row named an application key a keyed build
        // never asks for, and the screen behind it was a sign-in form with no
        // password. Both now follow the build.
        function test_account_subtitle_and_fields_follow_the_build_data() {
            return [{tag: "keyed", keyed: true, subtitle: "Username and password"},
                    {tag: "keyless", keyed: false, subtitle: "Username, password and application key"}];
        }
        function test_account_subtitle_and_fields_follow_the_build(data) {
            testContext.setRadioReference("buildHasAppKey", data.keyed);
            var row = findChild(settings, "settingsAccountRow");
            tryCompare(row, "subtitle", data.subtitle);
            var account = openAccount();
            verify(findChild(account, "radioReferenceUsernameField").visible);
            verify(findChild(account, "radioReferencePasswordField").visible);
            verify(findChild(account, "radioReferencePasswordReveal").visible);
            compare(findChild(account, "radioReferenceAppKeyField").visible, !data.keyed);
            compare(findChild(account, "radioReferenceAppKeyLink").visible, !data.keyed);
            verify(findChild(account, "radioReferenceCheckAccountButton").visible);
            compare(findChild(account, "radioReferencePasswordHint").text,
                    "DSD-neo keeps your password only until the app closes and never saves it. A RadioReference premium subscription is required.");
        }

        // Remember password (issue #1160): offered only where the platform
        // keeps one, with the hint saying what becomes of the password.
        function test_remember_password_follows_the_platform_data() {
            var subscription = "A RadioReference premium subscription is required.";
            return [
                {tag: "not offered", state: {}, row: false, forget: false,
                    hint: "DSD-neo keeps your password only until the app closes and never saves it. " + subscription},
                {tag: "off", state: {supported: true}, row: true, forget: false,
                    hint: "DSD-neo keeps your password only until the app closes. " + subscription},
                {tag: "on, nothing accepted yet", state: {supported: true, remember: true}, row: true, forget: false, hint: subscription},
                {tag: "saved", state: {supported: true, remember: true, recordExists: true, inUse: true}, row: true, forget: true, hint: subscription},
                {tag: "saved but not read", state: {supported: true, recordExists: true, problemText: "Could not be read."}, row: true, forget: true,
                    hint: "A password saved earlier is still on this device. " + subscription},
                {tag: "settings on a scratch copy", state: {recordExists: true}, row: false, forget: true,
                    hint: "A password saved earlier is still on this device. " + subscription}
            ];
        }
        function test_remember_password_follows_the_platform(data) {
            rrSavedPassword.reset();
            rrSavedPassword.put(data.state);
            var account = openAccount();
            var row = findChild(account, "radioReferenceRememberRow");
            var problem = findChild(account, "radioReferenceSavedPasswordProblem");
            compare(row.visible, data.row);
            compare(row.checked, data.state.remember === true);
            compare(findChild(account, "radioReferenceForgetPasswordButton").visible, data.forget);
            compare(findChild(account, "radioReferencePasswordHint").text, data.hint);
            compare(problem.visible, data.state.problemText !== undefined);
            compare(problem.text, data.state.problemText !== undefined ? data.state.problemText : "");
            if (data.row) {
                // In line with the fields, inside the card, and as tall as a touch needs.
                var password = findChild(account, "radioReferencePasswordField");
                compare(row.mapToItem(account, Ui.Theme.cardPadding, 0).x, password.mapToItem(account, 0, 0).x);
                verify(row.height >= Ui.Theme.minimumTouchSize);
                compare(row.Accessible.name, "Remember password");
            }
            rrSavedPassword.reset();
        }

        // The answer to an earlier check empties the field, but not under a
        // word being composed in it since.
        function test_a_late_verdict_leaves_a_composing_word() {
            testContext.useLifecycleHost(true);
            fakeAccount.resetAccount();
            testContext.useRadioReferenceModel(fakeAccount);
            var account = openAccount();
            var password = findChild(account, "radioReferencePasswordField");
            tryVerify(function () {
                password.input.forceActiveFocus();
                return password.input.activeFocus;
            });
            typeInto(password, "session-secret");
            password.input.focus = false;
            compare(fakeAccount.sessionPassword, "session-secret");
            compare(fakeAccount.accountState, 1);
            password.input.forceActiveFocus();
            verify(testContext.composeText("next"), "the password field took no composing word");
            fakeAccount.settle(2);
            compare(password.input.preeditText, "next");
            compare(password.text, "session-secret");
            password.text = "";
        }

        // Regression: at 200 % text Show broke in two ("Sho/w").
        function test_show_password_keeps_its_word_whole() {
            var account = openAccount();
            var reveal = findChild(account, "radioReferencePasswordReveal");
            compare(reveal.width, 82);
            Ui.Theme.fontScale = 2;
            tryVerify(function () { return reveal.width >= reveal.implicitWidth + 10; });
            verify(reveal.width > 82, "the label got no more room");
            var password = findChild(account, "radioReferencePasswordField");
            verify(password.mapToItem(account, password.width, 0).x <= reveal.mapToItem(account, 0, 0).x, "the field runs under the button");
            Ui.Theme.resetFontScale();
        }

        // The switch acts through the saver, and finishes the field first.
        function test_remember_password_switch_and_forget() {
            fakeAccount.resetAccount();
            testContext.useRadioReferenceModel(fakeAccount);
            rrSavedPassword.reset();
            rrSavedPassword.put({supported: true});
            var account = openAccount();
            var password = findChild(account, "radioReferencePasswordField");
            var row = findChild(account, "radioReferenceRememberRow");
            // The screen takes the focus itself once its layer has settled.
            tryVerify(function () {
                password.input.forceActiveFocus();
                return password.input.activeFocus;
            });
            typeInto(password, "session-secret");
            verify(rrSavedPassword.calls().indexOf("touched") >= 0, "a field in use did not hold off a late load");
            compare(fakeAccount.accountChecks, 0);
            row.activate();
            compare(fakeAccount.sessionPassword, "session-secret", "the switch left the typed password behind");
            compare(fakeAccount.accountChecks, 1);
            verify(rrSavedPassword.remember);
            fakeAccount.settle(2);
            rrSavedPassword.put({recordExists: true, inUse: true});
            password.text = "";
            compare(password.placeholderText, "Saved on this device");

            // Forget commits nothing of a draft, and takes a session of its own.
            var commits = fakeAccount.passwordCommits;
            var checks = fakeAccount.accountChecks;
            var token = signInAutofill.liveToken();
            typeInto(password, "half-typed");
            findChild(account, "radioReferenceForgetPasswordButton").activate();
            compare(password.text, "");
            compare(password.input.echoMode, TextInput.Password);
            compare(fakeAccount.passwordCommits, commits, "forgetting committed the draft");
            compare(fakeAccount.accountChecks, checks, "forgetting checked the draft");
            compare(rrSavedPassword.calls().filter(function (c) { return c === "forget"; }).length, 1);
            verify(signInAutofill.liveToken() > token, "the password manager's session outlived the forget");
            verify(!row.checked);
            row.activate();
            row.activate();
            compare(rrSavedPassword.calls().slice(-1)[0], "off");
            rrSavedPassword.reset();
            testContext.useRadioReferenceModel(null);
        }

        // The Settings form's result line reads the account check alone: an
        // import screen status ("Loading states…") never lands there, and
        // every verdict is worded, a failure with no message included.
        function test_account_result_line_reads_only_the_account_data() {
            return [
                {tag: "none", state: 0, text: ""},
                {tag: "checking", state: 1, text: "Checking your RadioReference account…"},
                {tag: "verified", state: 2, text: "Account verified."},
                {tag: "rejected keyed", state: 3, keyed: true, text: "RadioReference did not accept that username or password."},
                {tag: "rejected keyless", state: 3, keyed: false, text: "RadioReference did not accept that username, password or application key."},
                {tag: "expired", state: 4, text: "This account's RadioReference premium subscription has expired."},
                {tag: "failed", state: 5, message: "RadioReference could not be reached.", text: "RadioReference could not be reached."},
                {tag: "failed, no message", state: 5, message: "", text: "The account could not be checked. Try again."}
            ];
        }
        function test_account_result_line_reads_only_the_account(data) {
            testContext.setRadioReference("buildHasAppKey", data.keyed !== false);
            testContext.setRadioReference("statusText", "Loading states…");
            testContext.setRadioReference("accountMessage", data.message !== undefined ? data.message : "");
            testContext.setRadioReference("accountState", data.state);
            var account = openAccount();
            var result = findChild(account, "radioReferenceAccountResult");
            verify(result !== null, "the Settings form has no result line");
            compare(result.text, data.text);
            compare(result.visible, data.text.length > 0);
            verify(result.text.indexOf("Loading") < 0);
        }

        // One password-manager session per visible form: Settings begins on
        // show and ends on Back, and the import screen then begins its own.
        // A fill there lands in prefs, which both forms' username fields keep
        // following after a Settings edit (the binding survives).
        function test_sign_in_token_moves_with_the_visible_form() {
            testContext.setRadioReference("buildHasAppKey", true);
            signInAutofill.clear();
            var account = openAccount();
            var begins = signInAutofill.calls().filter(function (c) { return c.op === "begin"; });
            compare(begins.length, 1, "Settings did not begin a session");
            var settingsToken = begins[0].token;
            compare(signInAutofill.liveToken(), settingsToken);
            var username = findChild(account, "radioReferenceUsernameField");
            var oldUsername = prefs.rrUsername;
            var checks = testContext.radioReferenceAccountChecks();
            typeInto(username, "settings-user");
            username.input.focus = false;
            compare(prefs.rrUsername, "settings-user");
            compare(testContext.radioReferenceAccountChecks(), checks, "a check was sent with the credentials incomplete");
            app.requestBack();
            tryVerify(function () { return !account.visible; });
            var ends = signInAutofill.calls().filter(function (c) { return c.op === "end"; });
            compare(ends.length, 1);
            compare(ends[0].token, settingsToken);
            compare(signInAutofill.liveToken(), 0);

            app.openRadioReference(false);
            var rr = findChild(app, "radioReferenceScreen");
            tryVerify(function () { return rr.visible; });
            var importToken = signInAutofill.liveToken();
            verify(importToken > settingsToken, "the import screen took no token of its own");
            var importUsername = findChild(rr, "radioReferenceUsernameField");
            compare(importUsername.text, "settings-user");
            // The relay applies the fill to prefs, then says so.
            prefs.rrUsername = "filled-user";
            signInAutofill.fill(importToken, true, false);
            compare(importUsername.text, "filled-user");
            app.radioReferenceOpen = false;
            tryVerify(function () { return !rr.visible; });
            compare(signInAutofill.liveToken(), 0);
            account = openAccount();
            compare(username.text, "filled-user", "the Settings username stopped following prefs");
            prefs.rrUsername = oldUsername;
            compare(username.text, oldUsername);
        }

        // A password entered on Settings is the session's: the import screen
        // opens past its credentials card, and Change shows an empty draft
        // that says a password is held.
        function test_settings_password_serves_the_import_screen() {
            fakeAccount.resetAccount();
            testContext.useRadioReferenceModel(fakeAccount);
            var account = openAccount();
            var password = findChild(account, "radioReferencePasswordField");
            typeInto(password, "session-secret");
            password.input.focus = false;
            compare(fakeAccount.sessionPassword, "session-secret");
            compare(fakeAccount.accountChecks, 1);
            var result = findChild(account, "radioReferenceAccountResult");
            compare(result.text, "Checking your RadioReference account…");
            fakeAccount.settle(2);
            compare(result.text, "Account verified.");
            app.requestBack();
            tryVerify(function () { return !account.visible; });
            compare(password.text, "", "the Settings draft outlived its screen");

            app.openRadioReference(false);
            var rr = findChild(app, "radioReferenceScreen");
            tryVerify(function () { return rr.visible; });
            var card = findChild(rr, "radioReferenceCredentials");
            verify(!card.visible, "the import screen asked again for credentials Settings already has");
            findChild(rr, "radioReferenceChangeAccount").activate();
            tryCompare(card, "visible", true);
            var importPassword = findChild(rr, "radioReferencePasswordField");
            compare(importPassword.text, "");
            compare(importPassword.placeholderText, "Entered for this session");
            app.radioReferenceOpen = false;
        }

        // Issue #830: the browser toggle, only where the host has the browser.
        function test_choose_files_row() {
            var row = findChild(settings, "settingsChooseFilesInApp");
            verify(row !== null);
            verify(!row.visible, "no file browser on this host");
            verify(!testContext.accessibleNode(row).inTree, "and nothing of it for a screen reader");
            compare(findChild(settings, "settingsImportsRow").showDivider, false, "Imported files ends the card");

            appLoader.source = "";
            testContext.setFileBrowserSupported(true);
            appLoader.source = uiDir + "/Main.qml";
            app = appLoader.item;
            app.currentTab = 2;
            settings = findChild(app, "idleSettingsScreen");
            tryVerify(function () { return settings.visible && settings.opacity > 0.9; });
            row = findChild(settings, "settingsChooseFilesInApp");
            verify(row.visible);
            verify(testContext.accessibleNode(row).inTree);
            compare(row.title, "Choose files in DSD-neo");
            compare(row.subtitle, "Restore, CSV imports and replay files open DSD-neo's file browser instead of Android's picker");
            var imports = findChild(settings, "settingsImportsRow");
            compare(imports.showDivider, true, "a divider between Imported files and the toggle");
            verify(row.mapToItem(settings, 0, 0).y > imports.mapToItem(settings, 0, 0).y, "under Imported files");
            compare(row.checked, false, "off by default");
            row.activate();
            compare(prefs.chooseFilesInApp, true);
            compare(row.checked, true);
            row.activate();
            compare(prefs.chooseFilesInApp, false);
            compare(row.checked, false);
        }

        // Issue #901: the Compact view switch closes the Appearance card, under the theme note, at every text size.
        function test_compact_view_row_data() {
            return [{tag: "1.0", scale: 1.0}, {tag: "2.0", scale: 2.0}];
        }
        function test_compact_view_row(data) {
            Ui.Theme.fontScale = data.scale;
            prefs.compactView = false;
            waitForRendering(settings);
            var card = findChild(settings, "settingsAppearanceCard");
            var note = findChild(settings, "settingsAppearanceNote");
            var row = findChild(settings, "settingsCompactView");
            verify(card !== null && note !== null && row !== null);
            verify(note.visible, "the theme follows the system, so its note is shown");
            verify(row.visible);
            compare(row.title, "Compact view");
            compare(row.subtitle, "Fit more systems, scan lists and calls on the screen.");
            var cardTop = card.mapToItem(settings, 0, 0).y;
            var noteBottom = note.mapToItem(settings, 0, note.height).y;
            var rowTop = row.mapToItem(settings, 0, 0).y;
            var rowBottom = row.mapToItem(settings, 0, row.height).y;
            var rowLeft = row.mapToItem(settings, 0, 0).x;
            var cardLeft = card.mapToItem(settings, 0, 0).x;
            verify(rowTop >= noteBottom, "the row " + rowTop + " starts below the note's bottom " + noteBottom);
            verify(rowTop > cardTop && rowBottom <= cardTop + card.height,
                   "the row " + rowTop + ".." + rowBottom + " inside the card " + cardTop + ".." + (cardTop + card.height));
            compare(rowLeft, cardLeft, "the row spans the card, as the Units card's does");
            compare(row.width, card.width);
            verify(row.height >= Ui.Theme.minimumTouchSize);
            var units = findChild(settings, "settingsUnitsHeader");
            verify(units.mapToItem(settings, 0, 0).y > rowBottom, "the Units card follows");
            compare(row.checked, false, "off by default");
            row.activate();
            compare(prefs.compactView, true);
            compare(row.checked, true);
            row.activate();
            compare(prefs.compactView, false);
            compare(row.checked, false);
        }

        function test_version_copy() {
            var row = findChild(settings, "settingsVersionRow");
            verify(row !== null);
            compare(row.showCaret, false);
            row.activate();
            clipboardProbe.text = "";
            clipboardProbe.paste();
            compare(clipboardProbe.text, "DSD-neo " + appVersionText.replace(/^v/, ""));
            compare(row.subtitle, "Version copied");
            tryCompare(row, "subtitle", "DSD-neo " + appVersionText.replace(/^v/, "") + " · GPL-3.0", 4000);
        }
    }
}
