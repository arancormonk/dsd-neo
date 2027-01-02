// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// The decryption profile editor while the terminal program has the same profiles: what it cannot save stays in the form, and
// the form says why.
Item {
    width: 420
    height: 900

    Loader {
        id: loader
        anchors.fill: parent
    }
    SignalSpy {
        id: savedSpy
        target: loader.item
        signalName: "saved"
    }

    TestCase {
        name: "SharedProfiles"
        when: windowShown

        function init() {
            sharedFolder.setBusy(false);
            loader.source = uiDir + "/DecryptionProfileEditor.qml";
            savedSpy.clear();
        }
        function cleanup() {
            loader.source = "";
            sharedFolder.setBusy(false);
        }

        function stored() {
            return JSON.parse(sharedFolder.read("library/decryption_profiles.json") || "[]");
        }
        function save(label) {
            findChild(loader.item, "profileName").text = label;
            findChild(loader.item, "profileSave").clicked();
        }

        function test_a_refused_profile_stays_in_the_form() {
            // Nobody could read as the window started: the save reads first.
            var uid = "shared-profile";
            loader.item.open("", "dmr");
            loader.item.draft = Object.assign({}, loader.item.draft, {uid: uid, mode: "none"});
            save("First");
            compare(savedSpy.count, 1, loader.item.errorText);
            verify(!loader.item.visible);

            loader.item.open(uid, "");
            var theirs = stored();
            theirs[0].label = "Theirs";
            verify(sharedFolder.write("library/decryption_profiles.json", JSON.stringify(theirs)));
            save("Mine");
            verify(loader.item.visible);
            compare(findChild(loader.item, "profileError").text, "Another program changed this too. Nothing was changed here.");
            compare(findChild(loader.item, "profileName").text, "Mine");
            compare(stored()[0].label, "Theirs");
            // The question has no way to save over theirs, for a key that was kept is not in the form.
            var dialog = findChild(loader.item, "profileClashDialog");
            verify(dialog.visible);
            compare(findChild(dialog, "clashTitle").text, "Another program changed this too.");
            compare(findChild(dialog, "clashMessage").text, "Nothing was saved yet. “Open theirs” shows it as it is now.");
            verify(!findChild(dialog, "clashMine").visible);
            findChild(dialog, "clashTheirs").clicked();
            findChild(findChild(loader.item, "profileDiscardDialog"), "discardDialogDiscard").clicked();
            compare(findChild(loader.item, "profileName").text, "Theirs");
            verify(loader.item.visible && !loader.item.dirty);

            // Removed while the second question is there: the form stays, and says so.
            var again = stored();
            again[0].label = "Theirs again";
            verify(sharedFolder.write("library/decryption_profiles.json", JSON.stringify(again)));
            save("Mine");
            findChild(dialog, "clashTheirs").clicked();
            verify(sharedFolder.write("library/decryption_profiles.json", "[]"));
            findChild(findChild(loader.item, "profileDiscardDialog"), "discardDialogDiscard").clicked();
            compare(loader.item.errorText, "This was removed meanwhile.");
            compare(findChild(loader.item, "profileName").text, "Mine");
            verify(!dialog.visible);
            verify(sharedFolder.write("library/decryption_profiles.json", JSON.stringify(again)));
            sharedFolder.lookAgain();

            sharedFolder.setBusy(true);
            save("Mine");
            verify(loader.item.visible && loader.item.errorText.length > 0);
            sharedFolder.setBusy(false);
            compare(stored().length, 1);
            verify(decryptionProfiles.removeProfile(uid).ok !== undefined);
            verify(sharedFolder.write("library/decryption_profiles.json", "[]"));
        }
    }
}
