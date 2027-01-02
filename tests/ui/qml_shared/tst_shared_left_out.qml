// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// Settings while the window works on the lists that the programs share: how to have them in a terminal, where they are,
// and what was lost of them.
Item {
    id: root

    width: 420
    height: 900

    Loader { id: screenLoader; anchors.fill: parent }

    TestCase {
        name: "SharedLeftOut"
        when: windowShown

        property var screen: null

        function init() {
            sharedFolder.setBusy(false);
            verify(sharedFolder.clear());
            sharedFolder.lookAgain();
            testContext.useLifecycleHost(true);
            screenLoader.source = uiDir + "/SettingsScreen.qml";
            screen = screenLoader.item;
            verify(screen !== null);
            waitForRendering(screen);
        }
        function cleanup() {
            screenLoader.source = "";
            testContext.useLifecycleHost(false);
        }
        function row(name) {
            return findChild(screen, name);
        }
        // A store as another program left it, and the window reads it.
        function put(store, text) {
            verify(sharedFolder.write("library/" + store, text));
            sharedFolder.lookAgain();
        }

        function test_where_they_are() {
            verify(libraryNotices.shared);
            compare(row("settingsListsCommandRow").subtitle, "dsd-neo --systems lists the same saved systems and scan lists");
            compare(row("settingsListsFolderRow").subtitle, libraryNotices.folder);
            row("settingsListsCommandRow").tapped();
            compare(row("settingsListsCommandRow").subtitle, "Command copied");
            compare(row("settingsListsFolderRow").subtitle, libraryNotices.folder);
            tryCompare(row("settingsListsCommandRow"), "subtitle", "dsd-neo --systems lists the same saved systems and scan lists", 4000);
        }

        function test_what_was_lost() {
            verify(!row("settingsLeftOutRow").visible);
            put("scan_lists.json", "[7]");
            verify(row("settingsLeftOutRow").visible);
            compare(row("settingsLeftOutRow").subtitle, "Nothing is cleaned up until you have seen what was lost.");
            row("settingsLeftOutRow").tapped();
            var sheet = findChild(screen, "leftOutSheet");
            verify(sheet.visible);
            compare(findChild(sheet, "leftOutLost").text, "Scan lists: could not be read");
            var goOn = findChild(sheet, "leftOutGoOn");
            sheet.settlesAfter = 1;
            tryCompare(sheet, "settled", true);
            waitForRendering(goOn);
            mouseClick(goOn);
            compare(libraryNotices.refusal, "");
            verify(findChild(sheet, "leftOutNothing").visible);
            sheet.visible = false;
            verify(!row("settingsLeftOutRow").visible);
        }

        // Another program has the lists as the button is pressed, and by the time they are read again something else is lost.
        function test_lost_while_busy() {
            put("scan_lists.json", "[7]");
            row("settingsLeftOutRow").tapped();
            var sheet = findChild(screen, "leftOutSheet");
            var goOn = findChild(sheet, "leftOutGoOn");
            sheet.settlesAfter = 1;
            tryCompare(sheet, "settled", true);
            waitForRendering(goOn);
            sharedFolder.setBusy(true);
            mouseClick(goOn);
            compare(libraryNotices.refusal, "Another program is using your lists right now. Nothing was changed. Try again.");
            sharedFolder.setBusy(false);
            verify(sharedFolder.write("library/decryption_profiles.json", "[7]"));
            sheet.settlesAfter = 600000;
            goOn.forceActiveFocus();
            sharedFolder.lookAgain();
            compare(libraryNotices.lost.length, 2);
            compare(findChild(sheet, "leftOutRefusal").text, "Your lists have changed meanwhile. Nothing was changed here. Look again, then repeat it.");
            verify(findChild(sheet, "leftOutDone").activeFocus);
            mouseClick(goOn);
            compare(libraryNotices.lost.length, 2);
            sheet.settlesAfter = 1;
            sheet.visible = false;
        }

        // Profiles alone hold nothing up, so the row does not say that something is.
        function test_profiles_alone() {
            put("decryption_profiles.json", "[7]");
            compare(row("settingsLeftOutRow").subtitle, "Something of your lists was lost");
            verify(libraryNotices.goOn(libraryNotices.asked));
            verify(!row("settingsLeftOutRow").visible);
        }
    }
}
