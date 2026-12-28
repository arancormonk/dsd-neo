// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// What the app says and does as a window on a computer, beside what it says and does on a phone: Escape, the smallest
// size, the words, and the receivers it offers (Desktop.qml).
Item {
    id: root
    width: 420
    height: 900

    Loader {
        id: loader
        active: false
        anchors.fill: parent
    }

    TestCase {
        name: "DesktopFit"
        when: windowShown
        readonly property var item: loader.item
        property bool oldOnboarding: false

        function initTestCase() {
            oldOnboarding = prefs.onboardingDone;
        }
        function load(file) {
            loader.active = false;
            loader.source = uiDir + "/" + file;
            loader.active = true;
            tryCompare(loader, "status", Loader.Ready);
        }
        function loadMain(desktop) {
            loader.active = false;
            wait(0);
            testContext.useLifecycleHost(true);
            testContext.setDesktopHost(desktop);
            prefs.onboardingDone = true;
            load("Main.qml");
            item.visible = true;
            waitForRendering(item.contentItem);
        }
        // The fixture's own host, for one screen: a desktop or not, whose build opens @p kinds.
        function useHost(desktop, kinds) {
            testContext.setHostReading("closeQuits", desktop);
            testContext.setHostReading("receiverKinds", kinds);
        }
        function named(name) {
            var found = findChild(item, name);
            verify(found !== null, name + " exists");
            return found;
        }
        function cleanup() {
            loader.active = false;
            root.width = 420;
            root.height = 900;
            wait(0);
            // Main leaves its own surfaces behind: a screen loaded alone next is none of them.
            Ui.Navigation.rootSurfaces = [];
            testContext.setDesktopHost(false);
            testContext.useLifecycleHost(false);
            useHost(false, ["usb", "airspy", "rtltcp"]);
        }
        function cleanupTestCase() {
            prefs.onboardingDone = oldOnboarding;
        }

        // Escape and Back with nothing left to close: a desktop's window stays, a phone's app goes to the background.
        function test_escape_on_the_first_screen_data() {
            return [{tag: "desktop", desktop: true, background: 0}, {tag: "phone", desktop: false, background: 1}];
        }
        function test_escape_on_the_first_screen(data) {
            loadMain(data.desktop);
            var before = decoderHost.backgroundCalls();
            item.currentTab = 2;
            item.requestBack();
            compare(item.currentTab, 0, "from another tab to Listen first");
            compare(decoderHost.backgroundCalls(), before);
            item.requestBack();
            compare(decoderHost.backgroundCalls() - before, data.background);
            compare(testContext.closeCalls("quit"), 0, "never closed by it");
            if (data.desktop)
                verify(item.visible);
        }

        // The keys themselves: Escape goes on working after it had nothing to do.
        function pressEscape() {
            tryVerify(function () {
                return item.activeFocusItem !== null;
            }, 1000, "the keyboard is somewhere");
            keyClick(Qt.Key_Escape);
        }
        function test_escape_key_by_key() {
            loadMain(true);
            item.requestActivate();
            tryVerify(function () {
                return item.active;
            });
            pressEscape();
            compare(item.currentTab, 0);
            for (var i = 0; i < 2; ++i) {
                item.currentTab = 2;
                item.diagnosticsOpen = true;
                pressEscape();
                verify(!item.diagnosticsOpen, "the page first");
                compare(item.currentTab, 2);
                pressEscape();
                compare(item.currentTab, 0, "then the tab");
                pressEscape();
            }
            verify(item.visible);
        }

        // From a control the keyboard is on, too: the screens are beside what takes Escape, not in it.
        function test_escape_from_a_control_data() {
            return [
                {tag: "Explore", open: "exploreSetupOpen"},
                {tag: "Signal search", open: "signalSearchOpen"},
                {tag: "Diagnostics", open: "diagnosticsOpen"}
            ];
        }
        function test_escape_from_a_control(data) {
            loadMain(true);
            item.requestActivate();
            tryVerify(function () {
                return item.active;
            });
            item[data.open] = true;
            wait(300);
            keyClick(Qt.Key_Tab);
            verify(item.activeFocusItem !== null && item.activeFocusItem !== item.contentItem, "Tab reaches a control");
            pressEscape();
            verify(!item[data.open]);
        }

        // Another window in front takes the keyboard for a while; the field in use has it again afterwards.
        function test_the_field_keeps_the_keyboard_over_another_window() {
            loadMain(true);
            item.requestActivate();
            tryVerify(function () {
                return item.active;
            });
            item.currentTab = 1;
            var field = findChild(findChild(item, "idleHistoryScreen"), "historySearch").input;
            field.forceActiveFocus();
            var other = createTemporaryObject(otherWindow, root);
            other.requestActivate();
            tryVerify(function () {
                return other.active && !item.active;
            });
            wait(50);
            item.requestActivate();
            tryVerify(function () {
                return item.active;
            });
            tryCompare(field, "activeFocus", true);
        }
        Component {
            id: otherWindow
            Window {
                width: 100
                height: 100
                visible: true
                transientParent: null
            }
        }

        // At the smallest size Setup is taller than the window: Tab brings what it reaches into view.
        function test_setup_follows_the_keyboard() {
            useHost(true, ["usb", "airspy", "rtltcp"]);
            root.height = 560;
            load("OnboardingScreen.qml");
            var page = named("dongleScrollBody");
            tryVerify(function () {
                return page.contentHeight > page.height;
            });
            var last = named("onboardingNetworkSource");
            last.forceActiveFocus();
            tryVerify(function () {
                var y = last.mapToItem(item, 0, 0).y;
                return y >= 0 && y + last.height <= item.height;
            });
        }

        function test_smallest_size_data() {
            return [{tag: "desktop", desktop: true, width: 420, height: 560}, {tag: "phone", desktop: false, width: 0, height: 0}];
        }
        function test_smallest_size(data) {
            loadMain(data.desktop);
            compare(item.minimumWidth, data.width);
            compare(item.minimumHeight, data.height);
        }

        function test_setup_claims_no_receiver_data() {
            return [
                {tag: "both", kinds: ["usb", "airspy", "rtltcp"], title: "Plug in your receiver", detail: "An RTL-SDR, or an Airspy R2 or Mini. No receiver? Use one on the network, or replay a file."},
                {tag: "rtl", kinds: ["usb", "rtltcp"], title: "Plug in your receiver", detail: "An RTL-SDR. No receiver? Use one on the network, or replay a file."},
                {tag: "airspy", kinds: ["airspy", "rtltcp"], title: "Plug in your receiver", detail: "An Airspy R2 or Mini. No receiver? Use one on the network, or replay a file."},
                {tag: "neither", kinds: ["rtltcp"], title: "Use a receiver on the network", detail: "This version of DSD-neo was built without USB receivers."},
                {tag: "no radio parts", kinds: [], title: "Use network audio or a file", detail: "This version of DSD-neo was built without receivers. It can play audio from the network, or a file."}
            ];
        }
        function test_setup_claims_no_receiver(data) {
            useHost(true, data.kinds);
            load("OnboardingScreen.qml");
            compare(named("dongleStatusTitle").text, data.title);
            compare(named("dongleStatusText").text, data.detail);
            verify(!named("dongleRetry").visible);
            compare(named("onboardingLead").text, "Police, fire, EMS and ham digital radio — decoded live on your computer.");
            verify(!named("onboardingHubNote").visible, "no word of a phone's battery");
            compare(item.sourceStep.indexOf("USB") >= 0, data.kinds.length > 1, "the first step too");
        }
        function test_setup_on_a_phone_is_as_it_was() {
            load("OnboardingScreen.qml");
            compare(named("onboardingLead").text, "Police, fire, EMS and ham digital radio — decoded live on your phone.");
            verify(named("onboardingHubNote").visible);
        }

        // In a wide window the main button stays as wide as the form above it; on a phone it fills the screen.
        function test_the_main_button_in_a_wide_window_data() {
            return [
                {tag: "desktop, wide", desktop: true, width: 1100, button: 640},
                {tag: "desktop, narrow", desktop: true, width: 420, button: 384},
                {tag: "tablet", desktop: false, width: 1100, button: 1064}
            ];
        }
        function test_the_main_button_in_a_wide_window(data) {
            useHost(data.desktop, ["usb", "airspy", "rtltcp"]);
            root.width = data.width;
            for (var page of [["ExploreSetupScreen.qml", "exploreStartButton"], ["WizardScreen.qml", "wizardContinue"]]) {
                load(page[0]);
                var button = named(page[1]);
                compare(button.width, data.button, page[0]);
                compare(button.x, (data.width - data.button) / 2, page[0] + " in the middle");
            }
        }

        // Each chooser offers what the build opens, and starts on one of those.
        function test_choosers_offer_what_the_build_opens_data() {
            var rows = [];
            for (var file of ["WizardScreen.qml", "ExploreSetupScreen.qml", "SignalSearchScreen.qml"]) {
                rows.push({tag: file + " all", file: file, kinds: ["usb", "airspy", "rtltcp"], first: "usb"});
                rows.push({tag: file + " no RTL-SDR", file: file, kinds: ["airspy", "rtltcp"], first: "airspy"});
                rows.push({tag: file + " network only", file: file, kinds: ["rtltcp"], first: "rtltcp"});
            }
            return rows;
        }
        function test_choosers_offer_what_the_build_opens(data) {
            useHost(true, data.kinds);
            load(data.file);
            var prefix = "";
            if (data.file === "WizardScreen.qml") {
                prefix = "wizardSource_";
                item.openForAdd(false);
            } else if (data.file === "ExploreSetupScreen.qml") {
                prefix = "exploreSource_";
                item.reset("usb", "", 0, "");
            } else {
                prefix = "searchSource_";
                item.seed("usb", "192.168.1.10", 1234);
            }
            compare(item.sourceType, data.first);
            for (var kind of ["usb", "airspy", "rtltcp"])
                compare(named(prefix + kind).visible, data.kinds.indexOf(kind) >= 0, kind);
        }

        // Listen's receiver choice and a new scan list's, which start as the others do.
        function test_listen_and_scan_lists_offer_what_the_build_opens_data() {
            return [
                {tag: "all", kinds: ["usb", "airspy", "rtltcp"], listen: ["", "usb", "rtltcp", "airspy"], first: "usb"},
                {tag: "no RTL-SDR", kinds: ["airspy", "rtltcp"], listen: ["", "rtltcp", "airspy"], first: "airspy"},
                {tag: "network only", kinds: ["rtltcp"], listen: ["", "rtltcp"], first: "rtltcp"}
            ];
        }
        function test_listen_and_scan_lists_offer_what_the_build_opens(data) {
            useHost(true, data.kinds);
            load("HomeScreen.qml");
            compare(item.receiverKinds, data.listen);
            load("ScanListScreen.qml");
            item.openFor(-1);
            compare(item.draft.sourceType, data.first);
            if (data.first === "rtltcp")
                verify(String(item.draft.host).length > 0, "with a server to change");
            for (var kind of ["usb", "airspy", "rtltcp"])
                compare(named("scanSource_" + kind).visible, data.kinds.indexOf(kind) >= 0, kind);
        }

        // A build with no receiver at all: audio and files can be added, and what needs a tuner says why it cannot start.
        function test_a_build_without_receivers() {
            useHost(true, []);
            load("WizardScreen.qml");
            item.openForAdd(false);
            compare(item.sourceType, "udp");
            item.openForAdd(true);
            compare(item.sourceType, "udp");
            load("ExploreSetupScreen.qml");
            item.reset("usb", "", 0, "");
            verify(named("exploreNoReceiver").visible);
            verify(!item.ready());
            load("SignalSearchScreen.qml");
            item.seed("rtltcp", "192.168.1.10", 1234); // as Home opens it
            verify(!named("searchPort").visible);
            verify(named("searchNoReceiver").visible);
            verify(!named("searchSource_usb").visible, "nothing to choose");
            verify(!named("searchStartPause").enabled);
            load("ScanListScreen.qml");
            item.openFor(-1);
            verify(named("scanNoReceiver").visible);
            verify(!named("scanSource_usb").visible);
            item.setDraft("name", "Night");
            verify(!item.validate(), "nothing to scan with");
            compare(item.validationText, named("scanNoReceiver").text);
            // The same draft in a build with receivers: asked for one, not refused without a word.
            useHost(true, ["usb", "airspy", "rtltcp"]);
            item.validationText = "";
            verify(!item.validate());
            verify(item.validationText.length > 0);
        }

        // The app's receiver can come from another computer's backup: a new system does not start on one this build lacks.
        function test_an_app_receiver_this_build_lacks() {
            useHost(true, []);
            testContext.useAppPrefs(true);
            try {
                verify(prefs.setAppReceiver({kind: "usb"}));
                load("WizardScreen.qml");
                item.openForAdd(false);
                compare(item.sourceType, "udp");
            } finally {
                testContext.clearAppReceiver();
                testContext.useAppPrefs(false);
            }
        }

        // A detection is saved on the receiver it was found on, even where this build opens another.
        function test_a_detection_keeps_its_receiver() {
            useHost(true, ["rtltcp"]);
            load("WizardScreen.qml");
            var found = {sourceType: "usb", rtlSerial: "SDR1", gainDb: 0, decodeFlag: "", biasTee: true};
            item.openForFound(found, "851.0125", found);
            compare(item.sourceType, "usb");
            item.step = 0;
            verify(named("wizardSource_usb").visible);
        }

        // Back over a running search has nowhere to go on a desktop.
        function test_back_over_a_running_search_data() {
            return [{tag: "desktop", desktop: true}, {tag: "phone", desktop: false}];
        }
        function test_back_over_a_running_search(data) {
            useHost(data.desktop, ["usb", "airspy", "rtltcp"]);
            load("SignalSearchScreen.qml");
            verify(named("searchBack").visible);
            item.sessionActive = true;
            compare(named("searchBack").visible, !data.desktop);
        }

        // What a saved entry is on stays in sight, so it can be changed.
        function test_a_saved_kind_stays_shown() {
            useHost(true, ["rtltcp"]);
            load("SignalSearchScreen.qml");
            item.sourceType = "airspy";
            verify(named("searchSource_airspy").visible);
            verify(!named("searchSource_usb").visible);
        }

        function test_settings_words_data() {
            return [
                {tag: "desktop", desktop: true, note: "Follows your computer's light or dark mode."},
                {tag: "phone", desktop: false, note: "Follows your phone's dark mode schedule."}
            ];
        }
        function test_settings_words(data) {
            useHost(data.desktop, ["usb", "airspy", "rtltcp"]);
            load("SettingsScreen.qml");
            compare(named("settingsAppearanceNote").text, data.note);
            compare(named("backgroundListeningToggle").visible, !data.desktop, "a window that closes keeps nothing running");
        }
    }
}
