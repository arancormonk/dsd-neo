// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest

// Add sites (#962): Main resolves a saved card's target from its first site, sends a signed-out user to the account
// screen, opens the import on the card's system, and saves the sites the import made through addSitesLike(), or takes
// the import's files back and keeps the screen open with the reason.
Item {
    width: 420
    height: 900
    Loader { id: appLoader; anchors.fill: parent }
    FakeRadioReference { id: fake }

    TestCase {
        name: "MainAddSites"
        when: windowShown
        property var app
        property string listPath: ""

        function init() {
            testContext.useLifecycleHost(true);
            prefs.onboardingDone = true;
            testContext.useRadioReferenceModel(fake);
            fake.credentialsReady = true;
            fake.busy = false;
            fake.discarded = [];
            fake.discardOk = true;
            fake.importFailure = null;
            while (savedSystems.count)
                savedSystems.remove(0);
            var csv = testContext.writeFixtureCsv("add-sites-groups.csv", "id,mode,name\n1001,A,Dispatch\n");
            var file = importedFiles.importGeneratedFile(csv, "County group.csv", "group",
                                                         {origin: "radioreference", rrSid: 7, rrSiteIds: "70", rrKind: "group", rrEncryptionPolicy: 1});
            verify(file.ok, "the fixture list did not import");
            listPath = file.path;
            verify(savedSystems.add({name: "County — Site 10", sourceType: "usb", freqMhz: "851.0125", decodeFlag: "-ft",
                                     trunking: true, rrSid: 7, rrSiteId: 70, siteName: "Site 10", groupCsvPath: listPath}));
            appLoader.source = uiDir + "/Main.qml";
            app = appLoader.item;
            verify(app !== null);
        }

        function cleanup() {
            appLoader.source = "";
            testContext.useRadioReferenceModel(null);
            testContext.useLifecycleHost(false);
            while (savedSystems.count)
                savedSystems.remove(0);
            var row = importedFiles.rowForPath(listPath);
            if (row >= 0)
                importedFiles.remove(row);
        }

        function newSite(id, name) {
            return {freqMhz: "852.5", decodeFlag: "-ft", trunking: true, chanCsvPath: "", groupCsvPath: listPath,
                    rrSid: 7, rrSiteId: id, siteName: name, siteLat: 0, siteLon: 0, hasSitePos: false, place: ({})};
        }

        function test_target_comes_from_the_first_site() {
            var target = app.addSitesTarget(0);
            verify(target !== null);
            compare(target.leadUid, savedSystems.get(0).uid);
            compare(target.rrSid, 7);
            compare(target.groupKey, savedSystems.siteGroupKey(0));
            compare(target.leadReceiver, savedSystems.receiverIdentity(0));
            compare(target.leadReceiverLabel, "USB");
            compare(target.leadName, "Site 10");
            compare(target.title, "County");
            compare(target.savedSiteIds, [70]);
            compare(target.reuseGroupPath, listPath);
            compare(target.reuseName, "Site 10");
            verify(savedSystems.add({name: "Manual", sourceType: "usb", freqMhz: "851.5", trunking: true}));
            compare(app.addSitesTarget(1), null, "a manual system has no target");
        }

        function test_signed_out_opens_the_account_screen() {
            fake.credentialsReady = false;
            app.openAddSites(0);
            verify(app.radioReferenceAccountOpen, "the account screen did not open");
            verify(!app.radioReferenceOpen, "the import opened while signed out");
            app.radioReferenceAccountOpen = false;
        }

        function test_added_sites_are_saved_and_the_chooser_opens() {
            app.openAddSites(0);
            verify(app.radioReferenceOpen);
            compare(fake.loadedSid, 7, "the import did not open on the card's system");
            var screen = findChild(app, "radioReferenceScreen");
            compare(screen.addTarget.leadUid, savedSystems.get(0).uid);
            app.saveAddedSites({ok: true, rows: [newSite(71, "Site 11"), newSite(72, "Site 12")], adoptedPaths: []});
            compare(savedSystems.count, 3, screen.notice);
            compare(savedSystems.get(1).name, "County — Site 11");
            compare(savedSystems.get(2).groupCsvPath, listPath);
            compare(savedSystems.siteGroupKey(2), savedSystems.siteGroupKey(0), "the sites did not join the card");
            verify(!app.radioReferenceOpen, "the import stayed open");
            var chooser = findChild(app, "siteChooserSheet");
            tryVerify(function () { return chooser.visible; });
            compare(chooser.notice, "Added 2 sites.");
        }

        // A file that may be in the library after all is named, whether sites are added or a system is imported.
        function test_an_import_that_cannot_be_told_names_the_file_data() {
            return [{tag: "add sites", add: true}, {tag: "import", add: false}];
        }

        function test_an_import_that_cannot_be_told_names_the_file(data) {
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            if (!data.add)
                screen.addTarget = null;
            compare(screen.addMode, data.add);
            screen.plan = {ok: true, freqMhz: "852.5", decodeFlag: "-ft", trunking: true, scanList: false, warnings: []};
            var text = "Test chan.csv may or may not have been replaced: look at it before you use it.";
            fake.importFailure = {ok: false, error: "untold", detail: text, cleanupFailed: false};
            screen.doImport();
            compare(screen.notice, text);
            verify(screen.noticeIsProblem);
            fake.importFailure = {ok: false, error: "import", cleanupFailed: false};
            screen.doImport();
            compare(screen.notice, "The generated files could not be added to your library.");
        }

        function test_a_refusal_keeps_the_screen_and_takes_the_files_back() {
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            app.saveAddedSites({ok: true, rows: [newSite(70, "Site 10")], adoptedPaths: ["/library/a chan.csv"]});
            compare(savedSystems.count, 1, "a site already on the card was added");
            verify(app.radioReferenceOpen);
            compare(fake.discarded, ["/library/a chan.csv"]);
            verify(screen.noticeIsProblem);
            verify(screen.notice.length > 0);
            fake.discardOk = false;
            app.saveAddedSites({ok: true, rows: [newSite(70, "Site 10")], adoptedPaths: ["/library/b chan.csv"]});
            verify(screen.notice.indexOf("Some imported files could not be removed; they are in Imports.") > 0, screen.notice);
        }

        // A site removed from the card while sites were chosen is offered again on review, not silently left out.
        function test_a_removed_sibling_is_reviewed_again() {
            verify(savedSystems.add({name: "County — Site 11", sourceType: "usb", freqMhz: "851.5", decodeFlag: "-ft",
                                     trunking: true, rrSid: 7, rrSiteId: 71, siteName: "Site 11", groupCsvPath: listPath}));
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            compare(screen.addTarget.savedSiteIds.length, 2);
            verify(savedSystems.remove(1));
            app.saveAddedSites({ok: true, rows: [newSite(72, "Site 12")], adoptedPaths: []});
            compare(savedSystems.count, 1, "saved against a card that lost a site");
            compare(screen.notice, "The system changed while you were choosing sites. Review them again.");
            compare(screen.addTarget.savedSiteIds, [70], "the removed site is not offered again");
        }

        // A site saved to the card while it was ticked leaves the selection when the screen takes the card again.
        function test_a_site_saved_meanwhile_leaves_the_selection() {
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            fake.sites = [{siteNumber: 1, siteId: 70, descr: "Site 10", freqCount: 1, controlFreqMhz: "851.0125", freqMhz: "851.0125", simulcast: false, colorCode: ""},
                          {siteNumber: 2, siteId: 71, descr: "Site 11", freqCount: 1, controlFreqMhz: "852.5", freqMhz: "852.5", simulcast: false, colorCode: ""},
                          {siteNumber: 3, siteId: 72, descr: "Site 12", freqCount: 1, controlFreqMhz: "853.5", freqMhz: "853.5", simulcast: false, colorCode: ""}];
            screen.selectedSites = [1, 2];
            verify(savedSystems.add({name: "County — Site 11", sourceType: "usb", freqMhz: "852.5", decodeFlag: "-ft",
                                     trunking: true, rrSid: 7, rrSiteId: 71, siteName: "Site 11", groupCsvPath: listPath}));
            app.saveAddedSites({ok: true, rows: [newSite(71, "Site 11"), newSite(72, "Site 12")], adoptedPaths: []});
            compare(savedSystems.count, 2, "saved a site already on the card");
            compare(screen.selectedSites, [2], "the site saved meanwhile is still ticked");
        }

        // The card's first site removed meanwhile: the card is found by its group and reviewed again with its new lead;
        // removed whole, the import is blocked.
        function test_a_removed_lead_is_reviewed_again() {
            verify(savedSystems.add({name: "County — Site 11", sourceType: "usb", freqMhz: "851.5", decodeFlag: "-ft",
                                     trunking: true, rrSid: 7, rrSiteId: 71, siteName: "Site 11", groupCsvPath: listPath}));
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            verify(savedSystems.remove(0));
            app.saveAddedSites({ok: true, rows: [newSite(72, "Site 12")], adoptedPaths: []});
            compare(savedSystems.count, 1);
            compare(screen.notice, "The system changed while you were choosing sites. Review them again.");
            compare(screen.addTarget.leadUid, savedSystems.get(0).uid, "the card's new lead is not the target");
            verify(savedSystems.remove(0));
            app.saveAddedSites({ok: true, rows: [newSite(72, "Site 12")], adoptedPaths: []});
            compare(screen.notice, "That system is no longer saved, so no sites were added.");
            verify(screen.cardGone, "the import is not blocked");
        }

        // The card's first site no longer in the group (an edit ended its RadioReference link): the card is found by its
        // group all the same and reviewed again with its new lead.
        function test_a_lead_that_left_the_group_is_reviewed_again() {
            verify(savedSystems.add({name: "County — Site 11", sourceType: "usb", freqMhz: "851.5", decodeFlag: "-ft",
                                     trunking: true, rrSid: 7, rrSiteId: 71, siteName: "Site 11", groupCsvPath: listPath}));
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            verify(savedSystems.update(0, {freqMhz: "851.9875"}));
            compare(savedSystems.siteGroupKey(0), "", "the edit did not end the lead's link");
            app.saveAddedSites({ok: true, rows: [newSite(72, "Site 12")], adoptedPaths: []});
            compare(screen.notice, "The system changed while you were choosing sites. Review them again.");
            compare(screen.addTarget.leadUid, savedSystems.get(1).uid, "the card's other site is not the target");
            verify(!screen.cardGone, "a card that still has a site was taken as gone");
        }

        // The talkgroup list the new sites reuse must still be readable when they are saved.
        function test_a_reused_list_that_went_is_reviewed_again() {
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            compare(screen.addTarget.reuseGroupPath, listPath);
            // A folder where the file was: the list can no longer be read.
            verify(testContext.blockPath(listPath, true), "could not take the list's file away");
            try {
                app.saveAddedSites({ok: true, rows: [newSite(71, "Site 11")], adoptedPaths: []});
                compare(savedSystems.count, 1, "saved with a list that is gone");
                compare(screen.notice, "The system changed while you were choosing sites. Review them again.");
                compare(screen.addTarget.reuseGroupPath, "", "a list that is gone is still reused");
            } finally {
                verify(testContext.blockPath(listPath, false), "could not put the list's file back");
            }
        }

        // The lead moved to another dongle while the sites were chosen: the card stays one group (its system), but the
        // new sites would copy another receiver than the one shown, so the save asks for review.
        function test_a_changed_card_is_reviewed_again() {
            app.openAddSites(0);
            var screen = findChild(app, "radioReferenceScreen");
            var before = screen.addTarget.groupKey;
            var receiver = screen.addTarget.leadReceiver;
            verify(savedSystems.update(0, {rtlSerial: "00000042"}), "could not move the card");
            compare(savedSystems.siteGroupKey(0), before, "a receiver edit moved the site out of its system");
            verify(savedSystems.receiverIdentity(0) !== receiver, "the lead's receiver did not change");
            app.saveAddedSites({ok: true, rows: [newSite(71, "Site 11")], adoptedPaths: ["/library/c chan.csv"]});
            compare(savedSystems.count, 1);
            compare(screen.notice, "The system changed while you were choosing sites. Review them again.");
            compare(screen.addTarget.leadReceiver, savedSystems.receiverIdentity(0), "the screen did not take the card as it is now");
            compare(screen.addTarget.leadReceiverLabel, "USB 00000042");
            compare(fake.discarded, ["/library/c chan.csv"]);
        }

        // The review names what the new sites copy: the lead site with its receiver, and the list's owner.
        function test_the_preview_names_the_template() {
            verify(savedSystems.add({name: "County — Site 11", sourceType: "rtltcp", host: "192.0.2.10", port: 1234,
                                     freqMhz: "851.5", decodeFlag: "-ft", trunking: true, rrSid: 7, rrSiteId: 71,
                                     siteName: "Site 11", groupCsvPath: listPath}));
            app.openAddSites(1);
            var screen = findChild(app, "radioReferenceScreen");
            compare(screen.addTarget.leadUid, savedSystems.get(0).uid, "the template is the card's lead");
            compare(screen.addTemplateText(), "Adds them to County. New sites use USB and the settings of Site 10.");
            compare(screen.addTarget.reuseName, "Site 10");
            // Two copies of the lead's site on two receivers: each named by its receiver.
            verify(savedSystems.update(1, {rrSiteId: 70, siteName: "Site 10"}));
            app.openAddSites(1);
            compare(screen.addTemplateText(), "Adds them to County. New sites use USB and the settings of Site 10 · USB.");
            compare(screen.addTarget.reuseName, "Site 10 · USB");
        }
    }
}
