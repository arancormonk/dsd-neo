// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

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
            wait(0);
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
                {tag: "neither", kinds: ["rtltcp"], title: "Use a receiver on the network", detail: "This version of DSD-neo was built without USB receivers."}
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
