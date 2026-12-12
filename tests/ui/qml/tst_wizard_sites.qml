// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest

Item {
    id: mainRoot
    property bool transitioning: false
    property bool showFailure: false
    width: 420
    height: 900
    Loader {
        id: loader
        source: uiDir + "/WizardScreen.qml"
    }
    Loader {
        id: home
        source: uiDir + "/HomeScreen.qml"
        active: false
    }
    Component {
        id: savedSpy
        SignalSpy {
            signalName: "saved"
        }
    }
    TestCase {
        name: "WizardSites"
        when: windowShown
        function init() {
            while (savedSystems.count)
                savedSystems.remove(0);
            loader.item.openForAdd(false);
        }
        property string libraryPath: ""
        property var libraryPaths: []
        function cleanup() {
            home.active = false;
            testContext.blockSystemsStoreAtPlaceFill(0);
            while (savedSystems.count)
                savedSystems.remove(0);
            if (libraryPath.length)
                importedFiles.remove(importedFiles.rowForPath(libraryPath));
            libraryPath = "";
            for (var path of libraryPaths)
                importedFiles.remove(importedFiles.rowForPath(path));
            libraryPaths = [];
        }
        function test_legacy_hint_and_manual_rows() {
            var path = testContext.writeFixtureCsv("site-provenance.csv", "Decimal,Mode,Alpha Tag\n123,A,Dispatch\n");
            var result = importedFiles.importGeneratedFile(path, "Site provenance.csv", "group", {
                origin: "radioreference",
                rrSid: 12,
                rrSiteIds: "16863",
                rrKind: "group"
            });
            verify(result.ok);
            libraryPath = result.path;
            savedSystems.add({
                name: "Legacy",
                trunking: true,
                groupCsvPath: libraryPath
            });
            savedSystems.add({
                name: "Manual"
            });
            home.active = true;
            verify(refreshHintOf("Legacy"));
            verify(!refreshHintOf("Manual"));
            compare(savedSystems.siteCount(0), 0);
            compare(savedSystems.siteCount(1), 0);
            savedSystems.add({
                name: "Conventional",
                trunking: false,
                groupCsvPath: libraryPath
            });
            verify(!refreshHintOf("Conventional"));
        }
        // Whether Home's card named @a name asks for a refresh, once the cards have followed the saved systems.
        function refreshHintOf(name) {
            var card = null;
            tryVerify(function () {
                for (var entry of findChild(home.item, "listenSystemsSection").children) {
                    var found = entry.objectName === "savedSystemEntry" ? findChild(entry, "savedSystemCard") : null;
                    if (found && found.name === name)
                        card = found;
                }
                return card !== null;
            }, 1000, name + "'s card");
            return card.refreshHint;
        }
        // A stored site, on the USB dongle a wizard save gives it (an edit of
        // one with no source holds until a source is picked, gate r2 G8).
        function site(id, freq) {
            return {
                name: "Site " + id,
                sourceType: "usb",
                rrSid: 12,
                rrSiteId: id,
                siteName: "Site " + id,
                freqMhz: freq,
                decodeFlag: "-f1",
                trunking: true,
                chanCsvPath: "",
                groupCsvPath: ""
            };
        }
        function test_batch_saves_all_sites_with_source() {
            loader.item.applyRadioReference({
                ok: true,
                rows: [site(16863, "851"), site(48391, "852")]
            });
            loader.item.commit();
            compare(savedSystems.count, 2);
            compare(savedSystems.get(0).rrSiteId, 16863);
            compare(savedSystems.get(1).rrSiteId, 48391);
            compare(savedSystems.get(1).freqMhz, "852");
            compare(savedSystems.get(0).sourceType, savedSystems.get(1).sourceType);
            verify(savedSystems.get(0).sourceType.length > 0);
        }
        function test_explore_after_batch_data() {
            return [
                {
                    tag: "abandoned",
                    save: false
                },
                {
                    tag: "saved",
                    save: true
                }
            ];
        }
        function test_explore_after_batch(data) {
            loader.item.applyRadioReference({
                ok: true,
                rows: [site(16863, "851"), site(48391, "852")]
            });
            if (data.save)
                loader.item.commit();
            var before = savedSystems.count;
            loader.item.openForFound({
                sourceType: "rtltcp",
                host: "127.0.0.1",
                port: 1234
            }, "853.25");
            loader.item.pickDecodeFlag("-f1");
            loader.item.commit();
            compare(savedSystems.count, before + 1);
            compare(savedSystems.get(before).freqMhz, "853.25");
            compare(savedSystems.get(before).rrSiteId, 0);
        }
        function openKeyedBatch() {
            savedSystems.add({
                name: "Earlier row"
            });
            var source = site(16863, "851");
            source.sourceType = "rtltcp";
            source.host = "127.0.0.1";
            source.port = 1234;
            source.encKeyType = "basic";
            source.encKeyValue = String(17 * 3);
            savedSystems.add(source);
            loader.item.openForEdit(1);
            // Capture the source UID before reindexing and before batch import clears editRow.
            savedSystems.remove(0);
            loader.item.applyRadioReference({
                ok: true,
                rows: [site(16863, "851"), site(48391, "852")]
            });
        }
        function test_batch_from_keyed_row_keeps_private_key() {
            openKeyedBatch();
            loader.item.commit();
            compare(savedSystems.count, 3);
            for (var row = 1; row < 3; ++row) {
                var sys = savedSystems.get(row);
                verify(!("encKeyValue" in sys));
                verify(!("encKeyValue" in savedSystems.getByUid(sys.uid)));
                verify(sys.uid !== savedSystems.get(0).uid);
                var built = sessionArgs.build(sys);
                verify(built.ok, "Imported site's retained key must build a valid session");
                verify(!("args" in built));
                verify(testContext.retainedKeyMatches(sys.uid, String(17 * 3)), "Imported site retains the source key");
            }
        }
        function test_batch_missing_key_source_requires_replace_or_clear() {
            openKeyedBatch();
            savedSystems.remove(0);
            loader.item.commit();
            compare(savedSystems.count, 0);
            compare(loader.item.csvNotice, "The retained key is unavailable. Choose Replace or Clear before saving.");
            verify(loader.item.csvNoticeIsProblem);
            var editor = findChild(loader.item, "wizardEncryptionEditor");
            editor.keyAction = "clear";
            loader.item.commit();
            compare(savedSystems.count, 2);
            verify(!savedSystems.get(0).encKeyConfigured && !savedSystems.get(1).encKeyConfigured);
        }
        function test_batch_replaces_key_when_requested() {
            openKeyedBatch();
            var editor = findChild(loader.item, "wizardEncryptionEditor");
            editor.keyAction = "replace";
            editor.keyType = "rc4";
            loader.item.encKeyValue = String(19 * 3);
            loader.item.commit();
            compare(savedSystems.count, 3);
            for (var row = 1; row < 3; ++row) {
                var sys = savedSystems.get(row);
                verify(!("encKeyValue" in sys));
                var built = sessionArgs.build(sys);
                verify(built.ok);
                verify(!("args" in built));
                verify(testContext.retainedKeyMatches(sys.uid, String(19 * 3)), "Batch honors Replace");
            }
        }
        function test_grouped_edit_clears_provenance() {
            savedSystems.add(site(16863, "851"));
            loader.item.openForEdit(0);
            loader.item.freqText = "853";
            loader.item.commit();
            compare(savedSystems.get(0).rrSid, 0);
            compare(savedSystems.get(0).rrSiteId, 0);
        }
        // #962 (B6): every site is checked as it will be saved, not only the
        // first one the tune step shows. Two TETRA sites on a TCP audio
        // source, the first switched to a decoder audio can run: the second
        // keeps -fT, which audio cannot decode, so nothing is saved.
        function test_batch_checks_every_site_as_saved() {
            savedSystems.add({
                name: "Audio",
                sourceType: "tcp",
                host: "127.0.0.1",
                port: 7355,
                decodeFlag: "-f1"
            });
            loader.item.openForEdit(0);
            var first = site(71001, "390.0125");
            var second = site(71002, "390.0375");
            first.decodeFlag = "-fT";
            second.decodeFlag = "-fT";
            // An import's rows carry no source: the wizard's applies to all.
            delete first.sourceType;
            delete second.sourceType;
            loader.item.applyRadioReference({
                ok: true,
                rows: [first, second]
            });
            loader.item.pickDecodeFlag("-f1");
            // Save from the name step, as the user does.
            loader.item.step = 2;
            var save = findChild(loader.item, "wizardContinue");
            verify(save.enabled, "Save is not offered");
            save.clicked();
            compare(savedSystems.count, 1, "a site that cannot start was saved");
            verify(loader.item.csvNotice.indexOf("Site 71002 cannot start as saved: ") === 0, loader.item.csvNotice);
            verify(loader.item.csvNoticeIsProblem);
            // Shown where Save is, on the name step.
            compare(loader.item.step, 2);
            var line = findChild(loader.item, "wizardSaveProblem");
            verify(line !== null && line.visible, "the refusal is not shown on the name step");
            compare(line.text, loader.item.csvNotice);
            loader.item.step = 1;
            verify(!line.visible, "the refusal outlived the step");
        }

        function test_batch_first_site_edit_is_not_lost() {
            loader.item.applyRadioReference({
                ok: true,
                rows: [site(16863, "851"), site(48391, "852")]
            });
            loader.item.freqText = "853";
            loader.item.commit();
            compare(savedSystems.get(0).freqMhz, "853");
            compare(savedSystems.get(0).rrSiteId, 0);
            compare(savedSystems.get(1).rrSiteId, 48391);
        }

        // A site's place, as a RadioReference import answers it.
        function placeOf(ctid) {
            return {
                states: [{
                        stid: 19
                    }],
                counties: [{
                        ctid: ctid,
                        stid: 19
                    }],
                candidateStates: [19]
            };
        }
        function placedSite(id, freq) {
            var placed = site(id, freq);
            placed.siteLat = 41.65;
            placed.siteLon = -91.6;
            placed.hasSitePos = true;
            placed.avoidSite = true;
            placed.place = placeOf(id);
            return placed;
        }
        function placeCounty(row) {
            var counties = savedSystems.get(row).place.counties || [];
            return counties.length === 1 ? counties[0].ctid : 0;
        }

        // A per-site import saves every site or none. A site the model
        // refused part way used to leave the sites before it saved, and a
        // second Save then added those again.
        function test_batch_refused_site_saves_nothing() {
            var refused = site(70001, "853");
            refused.radioSettings = {
                unknown: true
            };
            loader.item.applyRadioReference({
                ok: true,
                rows: [site(16863, "851"), site(48391, "852"), refused]
            });
            loader.item.commit();
            compare(savedSystems.count, 0, "the sites before the refused one stayed saved");
            // #962: the per-site start check names the site before the store refuses it.
            verify(loader.item.csvNotice.indexOf("Site 70001 cannot start as saved: ") === 0, loader.item.csvNotice);
            verify(loader.item.csvNoticeIsProblem);
        }

        // The store fails part way: blocked while the second site is built,
        // after the first one used to be saved on its own.
        function test_batch_failed_save_saves_nothing_and_retry_adds_once() {
            // The store file exists, so blockPath() can move it aside.
            savedSystems.add({
                name: "Store"
            });
            savedSystems.remove(savedSystems.count - 1);
            var store = testContext.storePath("saved_systems.json");
            loader.item.applyRadioReference({
                ok: true,
                rows: [placedSite(16863, "851"), placedSite(48391, "852"), placedSite(70001, "853")]
            });
            testContext.blockSystemsStoreAtPlaceFill(2);
            try {
                loader.item.commit();
                verify(!testContext.fileExists(store), "the store was not blocked part way");
            } finally {
                testContext.blockSystemsStoreAtPlaceFill(0);
                if (!testContext.fileExists(store))
                    verify(testContext.blockPath(store, false), "could not unblock the store");
            }
            compare(savedSystems.count, 0, "the sites saved before the failure stayed");
            compare(loader.item.csvNotice, "Could not save this imported system.");
            verify(loader.item.csvNoticeIsProblem);
            loader.item.commit();
            compare(savedSystems.count, 3, "the retry saved each site once");
            compare(savedSystems.get(0).rrSiteId, 16863);
            compare(savedSystems.get(1).rrSiteId, 48391);
            compare(savedSystems.get(2).rrSiteId, 70001);
        }

        function test_batch_reports_first_inserted_row() {
            savedSystems.add({
                name: "Earlier row"
            });
            var spy = savedSpy.createObject(null, {
                target: loader.item
            });
            loader.item.applyRadioReference({
                ok: true,
                rows: [site(16863, "851"), site(48391, "852")]
            });
            loader.item.commit();
            compare(savedSystems.count, 3);
            compare(spy.count, 1);
            compare(spy.signalArguments[0][0], 1, "saved() names the first site's row");
            spy.destroy();
        }

        // An edited draft site no longer describes the imported site: none of
        // its site's RadioReference details are saved (A1, "rejected"), only
        // the ids were before; the import's place stays, which says where the
        // system is, not which site.
        function test_batch_edited_site_drops_its_site_details() {
            loader.item.applyRadioReference({
                ok: true,
                rows: [placedSite(16863, "851"), placedSite(48391, "852")]
            });
            loader.item.freqText = "853";
            loader.item.commit();
            compare(savedSystems.count, 2);
            var edited = savedSystems.get(0);
            compare(edited.rrSid, 0);
            compare(edited.rrSiteId, 0);
            compare(edited.siteName, "", "the edited site kept its site name");
            verify(!edited.avoidSite, "the edited site kept its avoid");
            verify(!edited.hasSitePos, "the edited site kept its position");
            compare(edited.siteLat, 0);
            compare(edited.siteLon, 0);
            compare(placeCounty(0), 16863, "the import's place");
            var kept = savedSystems.get(1);
            compare(kept.rrSiteId, 48391);
            compare(kept.siteName, "Site 48391");
            verify(kept.hasSitePos);
            compare(placeCounty(1), 48391, "an unchanged site keeps its place");
        }

        // A single import's place is saved with it; its site only while its
        // tuning is what the import answered (A1); a conventional
        // multi-repeater import has a place and no site id.
        function test_single_import_place_data() {
            var conventional = {
                ok: true,
                name: "County fire",
                freqMhz: "154.43",
                decodeFlag: "-f1",
                trunking: false,
                place: placeOf(1201)
            };
            var trunked = placedSite(16863, "851");
            trunked.ok = true;
            return [
                {
                    tag: "conventional",
                    result: conventional,
                    edit: "",
                    county: 1201,
                    siteId: 0
                },
                {
                    tag: "conventional edited",
                    result: conventional,
                    edit: "154.44",
                    county: 1201,
                    siteId: 0
                },
                {
                    tag: "site",
                    result: trunked,
                    edit: "",
                    county: 16863,
                    siteId: 16863
                },
                {
                    tag: "site edited",
                    result: trunked,
                    edit: "852",
                    county: 16863,
                    siteId: 0
                }
            ];
        }
        function test_single_import_place(data) {
            loader.item.applyRadioReference(data.result);
            if (data.edit.length > 0)
                loader.item.freqText = data.edit;
            loader.item.commit();
            compare(savedSystems.count, 1);
            compare(placeCounty(0), data.county);
            compare(savedSystems.get(0).rrSiteId, data.siteId);
            compare(savedSystems.get(0).hasSitePos, data.siteId > 0);
        }

        // An edit-mode re-import of another site at the same tuning, with no
        // file, that RadioReference places nowhere: its result carries an
        // empty place, and the save clears the old site's place with it.
        function test_edit_reimport_empty_place_clears() {
            var old = placedSite(16863, "851");
            verify(savedSystems.add(old));
            compare(placeCounty(0), 16863);
            loader.item.openForEdit(0);
            var other = site(48391, "851");
            other.ok = true;
            other.place = {};
            loader.item.applyRadioReference(other);
            loader.item.commit();
            compare(savedSystems.count, 1);
            compare(savedSystems.get(0).rrSiteId, 48391, "the new site");
            compare(Object.keys(savedSystems.get(0).place).length, 0, "the old site's place stayed");
        }

        // An edit-mode re-import keeps its fresh RadioReference details only
        // while every field the model's provenance rule watches still matches:
        // the bandplan, source and key files change the site as much as the
        // frequency does. Then the old site's details go too, and only the
        // import's place is kept (A1, "rejected").
        function test_edit_reimport_unrelated_field_edit_data() {
            return [
                {tag: "unchanged", field: "", keeps: true},
                {tag: "bandplan", field: "p25BandplanCsvPath", value: "/tmp/other-bandplan.csv", keeps: false},
                {tag: "source", field: "srcCsvPath", value: "/tmp/other-src.csv", keeps: false},
                {tag: "key file", field: "keyCsvPath", value: "/tmp/other-keys.csv", keeps: false},
                {tag: "key hex", field: "keyCsvHex", value: true, keeps: false}
            ];
        }
        function test_edit_reimport_unrelated_field_edit(data) {
            verify(savedSystems.add(placedSite(16863, "851")));
            loader.item.openForEdit(0);
            var fresh = placedSite(48391, "851");
            fresh.ok = true;
            loader.item.applyRadioReference(fresh);
            if (data.field.length > 0)
                loader.item[data.field] = data.value;
            loader.item.commit();
            compare(savedSystems.count, 1);
            var row = savedSystems.get(0);
            if (data.keeps) {
                compare(row.rrSiteId, 48391);
                compare(row.siteName, "Site 48391");
                verify(row.hasSitePos);
                compare(placeCounty(0), 48391);
            } else {
                compare(row.rrSid, 0);
                compare(row.rrSiteId, 0);
                compare(row.siteName, "");
                verify(!row.hasSitePos);
                compare(placeCounty(0), 48391, "the import's place, not the old site's");
            }
        }

        // B4/A1: an edit-mode re-import of another site at the same tuning
        // replaces the old site as a unit: its avoid (the old site's) goes
        // with its ids, name and position. The same site re-imported keeps
        // its avoid.
        function test_edit_reimport_of_another_site_replaces_it() {
            verify(savedSystems.add(placedSite(16863, "851")));
            verify(savedSystems.get(0).avoidSite);
            loader.item.openForEdit(0);
            var other = site(48391, "851");
            other.ok = true;
            other.place = placeOf(48391);
            loader.item.applyRadioReference(other);
            loader.item.commit();
            var row = savedSystems.get(0);
            compare(row.rrSiteId, 48391);
            compare(row.siteName, "Site 48391");
            verify(!row.avoidSite, "the old site's avoid stayed");
            verify(!row.hasSitePos, "the old site's position stayed");
            compare(placeCounty(0), 48391);

            verify(savedSystems.setAvoidSite(0, true));
            loader.item.openForEdit(0);
            var same = site(48391, "851");
            same.ok = true;
            loader.item.applyRadioReference(same);
            loader.item.commit();
            verify(savedSystems.get(0).avoidSite, "the same site keeps its avoid");
        }
        // B4/A1: a re-import with no site (a conventional repeater list) at the
        // same tuning leaves none of the old site behind: ids, name, avoid and
        // position go, and the import's place is kept.
        function test_edit_reimport_without_a_site_clears_the_old_one() {
            verify(savedSystems.add(placedSite(16863, "851")));
            loader.item.openForEdit(0);
            loader.item.applyRadioReference({ok: true, name: "County fire", freqMhz: "851", decodeFlag: "-f1",
                                             trunking: true, place: placeOf(1201)});
            loader.item.commit();
            var row = savedSystems.get(0);
            compare(row.rrSid, 0);
            compare(row.rrSiteId, 0);
            compare(row.siteName, "");
            verify(!row.avoidSite);
            verify(!row.hasSitePos);
            compare(placeCounty(0), 1201);
        }
        // D8/B2: the wizard and the model judge an edit by one rule. The same
        // frequency spelled another way, or another frequency RadioReference
        // lists for the site, keeps the site; any other frequency ends it.
        // There and back (851 -> 852 -> 851) keeps it the whole way.
        function test_edit_retune_within_the_site_keeps_it() {
            var listed = placedSite(16863, "851");
            listed.rrSiteFreqsHz = [851000000, 852000000];
            verify(savedSystems.add(listed));
            for (var freq of ["851.0000", "852", "851"]) {
                loader.item.openForEdit(0);
                loader.item.freqText = freq;
                loader.item.commit();
                compare(savedSystems.get(0).rrSiteId, 16863, freq + " ended the site");
                verify(savedSystems.get(0).avoidSite, freq + " lost the avoid");
            }
            loader.item.openForEdit(0);
            loader.item.freqText = "853";
            loader.item.commit();
            compare(savedSystems.get(0).rrSiteId, 0, "a frequency the site does not list ends it");
        }
        // A1: an import draft is judged against the imported site's own
        // frequencies: a site of a batch tuned to another of its frequencies
        // keeps its site, one tuned off it loses it; untouched sites keep
        // theirs. A single import the same.
        function test_import_retune_within_the_site_keeps_it() {
            var first = placedSite(16863, "851");
            first.rrSiteFreqsHz = [851000000, 852000000];
            var second = placedSite(48391, "855");
            second.rrSiteFreqsHz = [855000000];
            loader.item.applyRadioReference({ok: true, rows: [first, second]});
            loader.item.freqText = "852";
            loader.item.commit();
            compare(savedSystems.count, 2);
            compare(savedSystems.get(0).rrSiteId, 16863, "the first site moved within its own list");
            compare(savedSystems.get(0).freqMhz, "852");
            compare(savedSystems.get(0).rrSiteFreqsHz, [851000000, 852000000]);
            compare(savedSystems.get(1).rrSiteId, 48391, "a later site keeps its site");

            while (savedSystems.count)
                savedSystems.remove(0);
            loader.item.openForAdd(false);
            var single = placedSite(16863, "851");
            single.rrSiteFreqsHz = [851000000, 852000000];
            single.ok = true;
            loader.item.applyRadioReference(single);
            loader.item.freqText = "852";
            loader.item.commit();
            compare(savedSystems.get(0).rrSiteId, 16863);
            loader.item.openForAdd(false);
            loader.item.applyRadioReference(single);
            loader.item.freqText = "853";
            loader.item.commit();
            compare(savedSystems.get(1).rrSiteId, 0, "off the site's list");
        }
        // B3: the editor names the site it edits in a group of two sites or
        // more, with its receiver where the card holds its name twice; a
        // system of one site keeps "Edit system".
        function test_edit_title_names_the_site() {
            verify(savedSystems.add(site(16863, "851")));
            var title = findChild(loader.item, "wizardTitle");
            loader.item.openForEdit(0);
            compare(title.text, "Edit system");
            verify(savedSystems.add(site(48391, "852")));
            loader.item.openForEdit(1);
            compare(title.text, "Edit site Site 48391");
            var copy = site(48391, "852");
            copy.sourceType = "rtltcp";
            copy.host = "192.0.2.10";
            copy.port = 1234;
            verify(savedSystems.add(copy));
            loader.item.openForEdit(2);
            compare(title.text, "Edit site Site 48391 · RTL-TCP 192.0.2.10:1234");
            loader.item.openForAdd(false);
            compare(title.text, "Add system");
        }

        // A new system keeps a server and port only for a source that uses
        // them, as the dongle serial only for USB: not the RTL-TCP prefill a
        // USB system never showed. An edit keeps what its row had, for a
        // switch back.
        function test_new_system_keeps_no_unused_endpoint() {
            var wizard = loader.item;
            compare(wizard.sourceType, "usb");
            wizard.nameText = "Dongle";
            wizard.commit();
            compare(savedSystems.count, 1);
            compare(savedSystems.get(0).host, "", "no server on a USB system");
            compare(savedSystems.get(0).port, 0, "no port either");
            wizard.openForAdd(true);
            compare(wizard.sourceType, "rtltcp");
            wizard.hostText = "192.0.2.10";
            wizard.nameText = "Server";
            wizard.commit();
            compare(savedSystems.get(1).host, "192.0.2.10");
            compare(savedSystems.get(1).port, 1234);
            wizard.openForAdd(false);
            wizard.sourceType = "udp";
            wizard.portText = "7355";
            wizard.nameText = "Audio";
            wizard.commit();
            compare(savedSystems.get(2).host, "", "UDP audio listens on a port alone");
            compare(savedSystems.get(2).port, 7355);
            verify(savedSystems.update(0, {host: "192.0.2.20", port: 1240}));
            wizard.openForEdit(0);
            wizard.nameText = "Dongle 2";
            wizard.commit();
            compare(savedSystems.get(0).host, "192.0.2.20", "an edit keeps the server kept for a switch back");
            compare(savedSystems.get(0).port, 1240);
        }

        // An edit opened before Update from RadioReference renamed the site
        // (and the generated name with it) saves without touching the name:
        // the refreshed name stays, not the one the editor opened with. A
        // name the user typed is theirs, before or after such an update.
        function test_edit_open_across_a_site_rename_keeps_the_new_name() {
            var row = site(16863, "851");
            row.name = "SARA — Old";
            row.siteName = "Old";
            verify(savedSystems.add(row));
            loader.item.openForEdit(0);
            compare(loader.item.nameText, "SARA — Old");
            verify(savedSystems.update(0, {rrSiteId: 16863, siteName: "New"}), "the update renames the site");
            compare(savedSystems.get(0).name, "SARA — New");
            loader.item.commit();
            compare(savedSystems.get(0).siteName, "New");
            compare(savedSystems.get(0).name, "SARA — New", "the editor's old name came back");

            loader.item.openForEdit(0);
            loader.item.nameText = "My SARA";
            loader.item.commit();
            compare(savedSystems.get(0).name, "My SARA", "a real rename");

            loader.item.openForEdit(0);
            loader.item.nameText = "Mine";
            verify(savedSystems.update(0, {rrSiteId: 16863, siteName: "Newer"}));
            compare(savedSystems.get(0).name, "My SARA", "a custom name is not generated");
            loader.item.commit();
            compare(savedSystems.get(0).name, "Mine", "typed during the update, it is saved");
            compare(savedSystems.get(0).siteName, "Newer");
        }

        // Issue #803: stale files on adoption. A library file the way a
        // RadioReference import adopts one, or the way the CSV picker does.
        function libraryFile(name, kind, generated) {
            // Distinct contents, so the library keeps every file as its own row.
            var n = libraryPaths.length + 1;
            var text = kind === "chan" ? "channel,frequency,mode,options\n" + n + ",85" + n + "012500,p25,\n" : "Decimal,Mode,Alpha Tag\n" + (100 + n) + ",A,Dispatch\n";
            var path = testContext.writeFixtureCsv(name, text);
            var result = generated ? importedFiles.importGeneratedFile(path, name, kind, {
                origin: "radioreference",
                rrSid: 6673,
                rrSiteIds: "16863",
                rrKind: kind
            }) : testContext.importNow(path, kind);
            verify(result.ok, "could not add " + name + " to the library");
            libraryPaths = libraryPaths.concat([result.path]);
            return result.path;
        }
        function p25Import() {
            return {
                name: "County radio",
                freqMhz: "851.0125",
                decodeFlag: "-f1",
                trunking: true,
                chanCsvPath: libraryFile("county-chan.csv", "chan", true),
                groupCsvPath: libraryFile("county-group.csv", "group", true),
                rrSid: 6673,
                rrSiteId: 16863,
                siteName: "Central"
            };
        }
        // performImport()'s answer for a TETRA system that lists no
        // talkgroups: no file at all, so neither path key is present.
        function tetraSite(id) {
            return {
                ok: true,
                name: "KorKor — Cell " + id,
                freqMhz: "390.0125",
                decodeFlag: "-fT",
                trunking: true,
                rrSid: 10880,
                rrSiteId: id,
                siteName: "Cell " + id
            };
        }
        function compareFiles(row, chan, group, why) {
            compare(savedSystems.get(row).chanCsvPath, chan, why + ": channel map");
            compare(savedSystems.get(row).groupCsvPath, group, why + ": talkgroup list");
        }

        // Regression (#803): adopting a no-file import after an earlier one in
        // the same wizard kept the earlier system's talkgroup list and channel
        // map, and the mismatch then dropped the new import's RadioReference
        // identity on save.
        function test_adoption_replaces_files_of_an_earlier_import() {
            loader.item.applyRadioReference(p25Import());
            verify(loader.item.groupCsvPath.length > 0);
            loader.item.applyRadioReference(tetraSite(5));
            compare(loader.item.chanCsvPath, "", "an earlier import's channel map stayed");
            compare(loader.item.groupCsvPath, "", "an earlier import's talkgroup list stayed");
            loader.item.commit();
            compare(savedSystems.count, 1);
            compareFiles(0, "", "", "the TETRA system was saved with another system's files");
            compare(savedSystems.get(0).decodeFlag, "-fT");
            compare(savedSystems.get(0).rrSid, 10880, "the import lost its RadioReference identity");
            compare(savedSystems.get(0).rrSiteId, 5);
        }

        // The same, as a per-site batch: every site's files are its own, and a
        // site with none must not take the wizard's (site 0) or the earlier
        // import's (the rest).
        function test_batch_adoption_replaces_files_of_an_earlier_import() {
            loader.item.applyRadioReference(p25Import());
            loader.item.applyRadioReference({
                ok: true,
                rows: [tetraSite(5), tetraSite(6)]
            });
            loader.item.commit();
            compare(savedSystems.count, 2);
            for (var row = 0; row < 2; ++row) {
                compareFiles(row, "", "", "site " + row + " was saved with another system's files");
                compare(savedSystems.get(row).rrSiteId, 5 + row, "site " + row + " lost its RadioReference identity");
            }
        }

        // Editing a saved system and importing it again: a file the user picked
        // for it stays when the import supplies none (the import does not know
        // about it), and a file an earlier import generated for it goes. A
        // stale bandwidth that cannot decode TETRA goes too: an empty field
        // runs it at 72 kHz.
        function test_editing_keeps_picked_files_and_drops_generated_ones() {
            savedSystems.add({
                name: "Mine",
                sourceType: "usb",
                freqMhz: "851.0125",
                decodeFlag: "-f1",
                trunking: true,
                bandwidthKhz: 48,
                chanCsvPath: libraryFile("old-chan.csv", "chan", true),
                groupCsvPath: libraryFile("picked-group.csv", "group", false)
            });
            var picked = savedSystems.get(0).groupCsvPath;
            loader.item.openForEdit(0);
            compare(loader.item.bwText, "48");
            loader.item.applyRadioReference(tetraSite(5));
            compare(loader.item.groupCsvPath, picked, "a file picked for the system being edited was dropped");
            compare(loader.item.chanCsvPath, "", "a file generated by an earlier import stayed");
            compare(loader.item.bwText, "", "a bandwidth TETRA cannot decode at stayed");
            verify(loader.item.stepValid());
            loader.item.commit();
            compare(savedSystems.count, 1);
            compareFiles(0, "", picked, "the edit");
            compare(savedSystems.get(0).bandwidthKhz, -1);
        }

        // Not the same system: a new one being added, or a per-site batch,
        // which saves new systems. A picked file is then the earlier answer to
        // a question the import has now answered.
        function test_picked_files_go_when_not_editing_the_same_system() {
            loader.item.assignCsvPath("group", libraryFile("picked-new.csv", "group", false), false);
            loader.item.applyRadioReference(tetraSite(5));
            compare(loader.item.groupCsvPath, "", "a new system kept a file the import replaced");

            savedSystems.add({
                name: "Mine",
                sourceType: "usb",
                freqMhz: "851.0125",
                decodeFlag: "-f1",
                trunking: true,
                groupCsvPath: libraryFile("picked-batch.csv", "group", false)
            });
            loader.item.openForEdit(0);
            loader.item.applyRadioReference({
                ok: true,
                rows: [tetraSite(5), tetraSite(6)]
            });
            loader.item.commit();
            compare(savedSystems.count, 3);
            compareFiles(1, "", "", "a batch site took the edited system's picked file");
            compareFiles(2, "", "", "a batch site took the edited system's picked file");
        }

        // A file the import does supply replaces whatever was there, picked or
        // not, and a later picker choice is the user's own again.
        function test_supplied_files_replace_and_a_pick_after_is_kept() {
            savedSystems.add({
                name: "Mine",
                sourceType: "usb",
                freqMhz: "851.0125",
                decodeFlag: "-f1",
                trunking: true,
                groupCsvPath: libraryFile("picked-replaced.csv", "group", false)
            });
            loader.item.openForEdit(0);
            var imported = p25Import();
            loader.item.applyRadioReference(imported);
            compare(loader.item.groupCsvPath, imported.groupCsvPath);
            var picked = libraryFile("picked-after.csv", "group", false);
            loader.item.assignCsvPath("group", picked, false);
            loader.item.applyRadioReference(tetraSite(5));
            compare(loader.item.groupCsvPath, picked, "a file picked after the first import was dropped");
            compare(loader.item.chanCsvPath, "", "the first import's channel map stayed");
        }
    }
}
