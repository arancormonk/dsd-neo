// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Screens that are opened before the shared files were read for the first time. The other program has the lock from
// before the window is there until setBusy(false), so this file comes first of its folder, and its functions run in
// this order.
Item {
    id: root

    width: 420
    height: 900

    TestCase {
        id: tc

        name: "SharedFirstListing"
        when: windowShown

        readonly property string unread: "The imported files could not be read. Nothing was changed."

        function open(file) {
            var loader = createTemporaryQmlObject("import QtQuick; Loader { anchors.fill: parent }", root);
            loader.source = uiDir + "/" + file;
            verify(loader.item !== null, file + " failed to load");
            return loader.item;
        }

        function test_what_is_open_fills_when_the_files_are_known() {
            verify(!importedFiles.listed, "the files were listed while the lock was held");
            compare(importedFiles.count, 0);
            var imports = open("ImportsScreen.qml");
            var wizard = open("WizardScreen.qml");
            wizard.openForAdd(false);
            wizard.pickerTarget = "group";
            var sheet = findChild(wizard, "wizardCsvSheet");
            sheet.visible = true;
            var profile = open("DecryptionProfileEditor.qml");
            profile.open("", "p25");
            profile.chooseFile("Imported key collection", "keys", ["keysDec"], [], function () {});
            var list = open("ScanListScreen.qml");
            // As for a saved list: nothing is said of its file but that the files are not known.
            var targets = {targetSource: "csv", targetsCsvPath: sharedFolder.path("imports/t.csv")};
            list.draft = Object.assign({}, list.draft, targets);
            list.readTargets();
            compare(list.validationText, "");
            verify(!findChild(list, "scanTargetCount").visible, "a number is said that nobody knows");
            verify(!list.tetraTargets, "what the targets need is said before the files are known");
            list.draft = Object.assign({}, list.draft, {name: "L", sourceType: "rtltcp", host: "example.invalid", port: 1234});
            list.portText = "1234";
            verify(!list.validate());
            compare(list.validationText, "");
            compare(scanLists.entryCount(targets), -1);

            var lines = [findChild(imports, "importsNotice"), findChild(wizard, "wizardCsvReadError"),
                         findChild(profile, "choiceSheetNote"), findChild(list, "scanTargetReadError")];
            // That they are being read, until the lock was waited for; then that they cannot be.
            for (var i = 0; i < lines.length; i++)
                verify(lines[i].text.length > 0 && lines[i].text === importedFiles.listNote, "nothing is said: " + i);
            tryCompare(importedFiles, "readError", tc.unread, 20000);
            for (var j = 0; j < lines.length; j++)
                compare(lines[j].text, tc.unread);
            verify(!findChild(imports, "importsEmptyMessage").visible, "not known looks like none");
            compare(sheet.entries.length, 0);

            sharedFolder.setBusy(false);
            tryVerify(function () { return importedFiles.listed && importedFiles.count === 3; }, 20000);
            for (var k = 0; k < lines.length; k++)
                compare(lines[k].text, "");
            compare(sheet.entries.length, 1);
            compare(findChild(profile, "profileFileChoices").choices, ["k.csv"]);
            compare(list.targetRows.length, 1);
            compare(findChild(list, "scanTargetCount").text, "1 targets");
            verify(list.tetraTargets);
            compare(list.validationText, "");
            compare(scanLists.entryCount(targets), 1);
        }
    }
}
