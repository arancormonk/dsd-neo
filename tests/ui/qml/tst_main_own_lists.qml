// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// The window on its own lists while another program may be sharing them: a start of Explore goes on as it was typed, the
// session says that it was not saved, and Retry and the form have what was typed.
Item {
    width: 420
    height: 900
    Loader {
        id: loader
        source: uiDir + "/Main.qml"
    }
    TestCase {
        name: "MainOwnLists"
        when: windowShown
        readonly property var app: loader.item
        property bool originalOnboarding: false
        readonly property string why: "This was not saved. Start DSD-neo again: your lists may be shared now."

        function init() {
            testContext.useLifecycleHost(true);
            testContext.setLifecycleFailure("");
            testContext.setLifecyclePhase(0);
            originalOnboarding = prefs.onboardingDone;
            prefs.onboardingDone = true;
            testContext.setListsMayChange(true);
            verify(prefs.saveExplore({sourceType: "rtltcp", host: "first.example", port: 1234}, "851.5"));
            app.requestActivate();
            tryCompare(app, "active", true);
        }
        function cleanup() {
            testContext.setListsMayChange(true);
            app.exploreSetupOpen = false;
            testContext.setLifecyclePhase(0);
            prefs.saveExplore({sourceType: "usb", host: "", port: 1234}, "");
            prefs.onboardingDone = originalOnboarding;
            testContext.useLifecycleHost(false);
        }
        function stop() {
            decoderHost.stop();
            testContext.setLifecyclePhase(0);
        }

        function test_explore_keeps_what_was_typed() {
            testContext.setListsMayChange(false);
            findChild(app, "exploreSetupScreen").start("rtltcp", "second.example", 1235, "852.5");
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.host, "second.example");
            compare(app.saveNotice, "Explore: " + why);
            compare(prefs.exploreHost, "first.example");
            testContext.setLifecycleFailure("The server did not answer.");
            stop();
            app.retrySource();
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.sessionSystem.host, "second.example", "Retry has what was typed");
            compare(app.sessionSystem.freqMhz, "852.5");
            compare(app.saveNotice, "Explore: " + why);
            stop();
            // Saved again, it says nothing, and the settings have it.
            testContext.setListsMayChange(true);
            findChild(app, "exploreSetupScreen").start("rtltcp", "third.example", 1236, "853.5");
            tryCompare(decoderHost, "sessionState", 1);
            compare(app.saveNotice, "");
            compare(prefs.exploreHost, "third.example");
            testContext.setLifecyclePhase(2);
            stop();
        }
    }
}
