// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml"

// Importing from RadioReference while the terminal program has the same files: the answer comes later, there is nothing
// but going back until then, and the sites are saved with the very files that went in, which stay when they cannot be.
Item {
    id: root

    width: 420
    height: 900

    Loader { id: appLoader; anchors.fill: parent }
    SharedRadioReference { id: fake }

    TestCase {
        name: "SharedRadioReference"
        when: windowShown

        readonly property string list: "id,mode,name\n1001,A,Dispatch\n"
        readonly property string map: "channel,frequency\n1,450000000\n"
        readonly property string changed: "This file changed meanwhile. Look at it again."
        readonly property string review: "The system changed while you were choosing sites. Review them again."
        property var app
        property var screen

        function record(kind, sites) {
            return "kind = " + kind + "\nsid = 7\nsite_ids = " + sites + "\nrows = 1 0\n";
        }
        function path(name) {
            return sharedFolder.path("imports/" + name);
        }
        function fileOf(name) {
            return importedFiles.pickNow(path(name));
        }

        function init() {
            sharedFolder.setBusy(false);
            verify(sharedFolder.clear());
            verify(sharedFolder.put("County group.csv", list, record("group", "70")) && sharedFolder.put("North chan.csv", map, record("chan", "71")));
            testContext.useLifecycleHost(true);
            prefs.onboardingDone = true;
            testContext.useRadioReferenceModel(fake);
            fake.credentialsReady = true;
            fake.busy = false;
            fake.savingRefresh = false;
            fake.cancelled = [];
            while (savedSystems.count)
                savedSystems.remove(0);
            verify(savedSystems.add({name: "County — Site 10", sourceType: "usb", freqMhz: "851.0125", decodeFlag: "-ft",
                                     trunking: true, rrSid: 7, rrSiteId: 70, siteName: "Site 10", groupCsvPath: path("County group.csv"),
                                     pickedFiles: {groupCsvPath: fileOf("County group.csv")}}));
            appLoader.source = uiDir + "/Main.qml";
            app = appLoader.item;
            verify(app !== null);
            app.requestActivate();
            tryVerify(function () { return app.active; }, 5000, "the window did not become active");
            importedFiles.rowStill("", "");
            tryVerify(function () { return importedFiles.rowForPath(path("County group.csv")) >= 0 && importedFiles.rowForPath(path("North chan.csv")) >= 0; }, 20000, "the files are not listed");
            screen = findChild(app, "radioReferenceScreen");
        }
        function cleanup() {
            appLoader.source = "";
            testContext.useRadioReferenceModel(null);
            testContext.useLifecycleHost(false);
            while (savedSystems.count)
                savedSystems.remove(0);
        }

        // One new site with the list that is there and a map of its own, as performImport() is answered.
        function answer(id) {
            var chan = fileOf("North chan.csv");
            return {ok: true, files: [chan],
                    rows: [{freqMhz: "852.5", decodeFlag: "-ft", trunking: true, groupCsvPath: path("County group.csv"),
                            chanCsvPath: chan.path, chanCsvMark: chan.mark, rrSid: 7, rrSiteId: id, siteName: "Site " + id,
                            siteLat: 0, siteLon: 0, hasSitePos: false, place: ({})}]};
        }
        function begin() {
            app.openAddSites(0);
            verify(app.radioReferenceOpen);
            tryVerify(function () { return screen.visible; });
            screen.selectedSites = [0];
            // Another answer than the one it opens with, so that leaving asks first.
            screen.encryptionPolicy = 2;
            verify(screen.planOk());
            var before = fake.imports;
            screen.doImport();
            compare(fake.imports, before + 1);
            verify(screen.importing);
        }

        function test_sites_are_saved_when_their_files_are_in() {
            begin();
            var button = findChild(screen, "radioReferenceImportButton");
            compare(button.text, "Importing…");
            verify(!button.enabled);
            var before = fake.imports;
            screen.doImport();
            compare(fake.imports, before, "imported twice");
            fake.importAnswered(fake.request + 1, {ok: false, error: "import"});
            verify(screen.importing, "the answer to another request was taken");
            fake.importAnswered(fake.request, answer(71));
            compare(savedSystems.count, 2, screen.notice);
            compare(savedSystems.get(1).chanCsvPath, path("North chan.csv"));
            verify(!app.radioReferenceOpen && !screen.importing);
        }

        function test_an_import_that_failed_says_why() {
            begin();
            fake.importAnswered(fake.request, {ok: false, error: "import", detail: "The file is locked by another program; try again."});
            compare(screen.notice, "The file is locked by another program; try again.");
            verify(screen.noticeIsProblem && !screen.importing);
            compare(screen.announced, screen.notice);
            verify(findChild(screen, "radioReferenceImportButton").activeFocus, "the keyboard is nowhere");
            screen.doImport();
            fake.importAnswered(fake.request, {ok: false, error: "import", detail: ""});
            compare(screen.notice, "The generated files could not be added to your library.");
        }

        // While it runs nothing but going back can be pressed.
        function test_only_going_back_is_left() {
            begin();
            verify(findChild(screen, "radioReferenceBack").activeFocus);
            for (var name of ["radioReferenceSiteSearch", "radioReferenceSelectAll", "radioReferenceClearSelection", "radioReferenceSimulcastRow"])
                verify(!findChild(screen, name).enabled, name + " is on");
            for (var row of ["radioReferencePartialEncRow", "radioReferenceSimulcastChoice"]) {
                verify(!findChild(screen, row).tapEnabled, row + " is on");
                findChild(screen, row).activate();
            }
            compare(Navigation.modals.length, 0, "a sheet came up");
            findChild(screen, "radioReferenceSiteNode").row.choose();
            compare(screen.selectedSites, [0]);
            // Asked whether to leave while it was through: the question goes with the screen.
            screen.requestClose();
            var question = findChild(screen, "radioReferenceLeaveDiscard");
            verify(question.visible);
            fake.importAnswered(fake.request, answer(71));
            compare(savedSystems.count, 2, screen.notice);
            verify(!question.visible);
        }

        // The account's form was open when the system was loaded.
        function test_the_account_cannot_be_changed_meanwhile() {
            app.openRadioReference(false);
            findChild(screen, "radioReferenceChangeAccount").activate();
            verify(screen.accountEditorOpen);
            fake.loadSystem(7);
            screen.selectedSites = [0];
            var check = findChild(screen, "radioReferenceCheckAccountButton");
            var name = findChild(screen, "radioReferenceUsernameField");
            verify(check.visible && check.enabled && name.enabled);
            screen.doImport();
            verify(screen.importing);
            verify(!check.enabled && !name.enabled, "the account can be changed");
            verify(findChild(screen, "radioReferenceBack").activeFocus);
            fake.importAnswered(fake.request, {ok: false, error: "import", detail: ""});
            verify(check.enabled && name.enabled);
        }

        // A refresh began in Imported files, and its file is going in when this screen opens: no request to cancel.
        function test_a_file_that_goes_in_is_no_request() {
            app.openRadioReference(false);
            var overlay = findChild(screen, "radioReferenceBusyOverlay");
            fake.busy = true;
            verify(overlay.visible, "a request can be cancelled");
            fake.busy = false;
            app.radioReferenceOpen = false;
            tryVerify(function () { return !screen.visible; });
            var said = screen.announcements;
            fake.savingRefresh = true;
            fake.busy = true;
            app.openRadioReference(false);
            tryCompare(screen, "announcements", said + 1);
            compare(screen.announced, "Saving the refreshed file…");
            compare(findChild(screen, "radioReferenceNotice").text, "Saving the refreshed file…");
            verify(!overlay.visible, "a file is written, and Cancel is offered");
            var back = findChild(screen, "radioReferenceBack");
            verify(back.enabled && Navigation.allows(back));
            back.clicked();
            verify(!app.radioReferenceOpen);
        }

        // A failure that comes while the question covers it is read out after that.
        function test_a_covered_failure_is_said_later() {
            begin();
            screen.requestClose();
            var question = findChild(screen, "radioReferenceLeaveDiscard");
            verify(question.visible);
            var said = screen.announcements;
            fake.importAnswered(fake.request, {ok: false, error: "import", detail: "The file is locked by another program; try again."});
            compare(screen.announcements, said);
            question.visible = false;
            tryCompare(screen, "announcements", said + 1);
            compare(screen.announced, "The file is locked by another program; try again.");
        }

        // What makes the save impossible, and what is said then: a site that is there, another list than the one that was
        // chosen, and another file in place of one that went in. What went in stays, and that is said if there is any.
        function test_sites_that_cannot_be_saved_data() {
            return [
                {tag: "site there", site: 70, file: "", said: "", files: true},
                {tag: "no files", site: 70, file: "", said: "", files: false},
                {tag: "other list", site: 71, file: "County group.csv", said: review, files: true},
                {tag: "other map", site: 71, file: "North chan.csv", said: changed, files: true}
            ];
        }
        function test_sites_that_cannot_be_saved(data) {
            begin();
            var result = answer(data.site);
            if (!data.files)
                result.files = [];
            if (data.file.length > 0)
                verify(sharedFolder.put(data.file, data.file.indexOf("group") > 0 ? list + "1002,A,Works\n" : map + "2,451000000\n", record(data.file.indexOf("group") > 0 ? "group" : "chan", "71")));
            fake.importAnswered(fake.request, result);
            compare(savedSystems.count, 1);
            compare(fake.discarded, []);
            verify(sharedFolder.exists("imports/North chan.csv"));
            verify(app.radioReferenceOpen && !screen.importing && screen.noticeIsProblem);
            if (data.said.length > 0)
                compare(screen.notice, data.said + " You can find the imported files in Imported files.");
            else
                compare(screen.notice.indexOf(" You can find the imported files in Imported files.") > 0, data.files, screen.notice);
            compare(screen.announced, screen.notice);
            // The screen has the card as it is now: the next try is through.
            screen.selectedSites = [0];
            screen.doImport();
            fake.importAnswered(fake.request, answer(72));
            compare(savedSystems.count, 2, screen.notice);
        }

        // A file that is no talkgroup list any more is not offered as one.
        function test_only_a_talkgroup_list_is_used_again() {
            compare(app.addSitesTarget(0).reuseGroupPath, path("County group.csv"));
            verify(sharedFolder.put("County group.csv", map, record("chan", "70")));
            compare(app.addSitesTarget(0).reuseGroupPath, "");
        }

        function test_leaving_gives_the_import_up_data() {
            return [{tag: "the screen", system: false}, {tag: "the system", system: true}];
        }
        function test_leaving_gives_the_import_up(data) {
            if (data.system) {
                app.openRadioReference(false);
                fake.loadSystem(7);
                screen.selectedSites = [0];
                screen.encryptionPolicy = 2;
                screen.doImport();
                verify(screen.importing);
                findChild(screen, "radioReferenceBackToResults").goBack();
                var question = findChild(screen, "radioReferenceLeaveDiscard");
                verify(question.visible);
                findChild(question, "discardDialogDiscard").clicked();
                compare(fake.sites.length, 0, "the system is still open");
            } else {
                begin();
                app.radioReferenceOpen = false;
                tryVerify(function () { return !screen.visible; });
            }
            compare(fake.cancelled, [fake.request]);
            verify(!screen.importing);
            fake.importAnswered(fake.request, answer(71));
            compare(savedSystems.count, 1, "saved after the user had left");
            verify(!app.wizardOpen, "the import went on without the user");
        }

        // The form saves the very files that went in.
        function test_the_form_keeps_the_marks_data() {
            return [{tag: "one system", batch: false}, {tag: "several sites", batch: true}];
        }
        function test_the_form_keeps_the_marks(data) {
            while (savedSystems.count)
                savedSystems.remove(0);
            var group = fileOf("County group.csv");
            var chan = fileOf("North chan.csv");
            var site = {name: "County — North", freqMhz: "852.5", decodeFlag: "-ft", trunking: true, rrSid: 7, rrSiteId: 71, siteName: "North",
                        groupCsvPath: group.path, groupCsvMark: group.mark, chanCsvPath: chan.path, chanCsvMark: chan.mark};
            var first = Object.assign({}, site, {name: "County — South", rrSiteId: 72, siteName: "South", chanCsvPath: "", chanCsvMark: ""});
            app.openRadioReference(false);
            screen.imported(data.batch ? {ok: true, rows: [first, site]} : site);
            var wizard = findChild(app, "wizardScreen");
            verify(wizard.visible || app.wizardOpen);
            verify(sharedFolder.put("North chan.csv", map + "2,451000000\n", record("chan", "71")));
            wizard.commit();
            compare(savedSystems.count, 0, "saved with another file");
            compare(wizard.saveProblem, data.batch ? "The files of these sites changed meanwhile. Import the sites from RadioReference again." : changed);
            var now = fileOf("North chan.csv");
            Object.assign(site, {chanCsvMark: now.mark});
            wizard.applyRadioReference(data.batch ? {ok: true, rows: [first, site]} : site);
            wizard.commit();
            compare(savedSystems.count, data.batch ? 2 : 1, wizard.saveProblem);
        }

        // A file of the edited system that an import made by now goes when another system's import has none.
        function test_a_generated_file_is_told_when_it_matters() {
            verify(sharedFolder.put("County group.csv", list, "kind = group\nsid = 0\nrows = 1 0\n"));
            var wizard = findChild(app, "wizardScreen");
            wizard.openForEdit(0);
            compare(wizard.groupCsvPath, path("County group.csv"));
            verify(sharedFolder.put("County group.csv", list, record("group", "70")));
            wizard.applyRadioReference({name: "Other", freqMhz: "853.5", decodeFlag: "-ft", trunking: true, rrSid: 8, rrSiteId: 80});
            compare(wizard.groupCsvPath, "");
            compare(wizard.pickedFiles, {});
        }

        // Another request can have been made since the text was handed on: why the file stays is in the answer.
        function test_a_refresh_says_why_the_file_stays() {
            app.importsOpen = true;
            var imports = findChild(app, "importsScreen");
            verify(imports !== null);
            fake.errorText = "";
            fake.refreshFinished(0, {ok: false, error: "busy", detail: "The file is in use by the terminal program."});
            compare(imports.notice, "The file is in use by the terminal program.");
            fake.errorText = "RadioReference has no data for this file any more.";
            fake.refreshFinished(0, {ok: false, error: "open"});
            compare(imports.notice, "RadioReference has no data for this file any more.");
            fake.errorText = "";
        }
    }
}
