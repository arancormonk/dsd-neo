// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// On a desktop the window is the app: its close button and Ctrl+Q ask the host to close it, whatever is open. On
// Android the same event is Back, which closes the sheet first.
Item {
    width: 420
    height: 900

    Loader {
        id: loader
        active: false
        source: uiDir + "/Main.qml"
    }

    TestCase {
        name: "MainDesktopClose"
        when: windowShown
        readonly property var app: loader.item
        property bool oldOnboarding: false

        function load(desktop) {
            loader.active = false;
            wait(0);
            testContext.useLifecycleHost(true);
            testContext.setDesktopHost(desktop);
            prefs.onboardingDone = true;
            loader.active = true;
            tryCompare(loader, "status", Loader.Ready);
            // A desktop's program shows the window, once it has given it its place.
            compare(app.visible, !desktop);
            app.visible = true;
            waitForRendering(app.contentItem);
        }
        function named(name) {
            var found = findChild(app, name);
            verify(found !== null, name + " exists");
            return found;
        }
        function dialog() {
            return named("closingSlowlyDialog");
        }
        function press(name) {
            var button = findChild(dialog(), name);
            verify(button !== null, name + " exists");
            waitForRendering(button);
            mouseClick(button, button.width / 2, button.height / 2);
        }
        function initTestCase() {
            oldOnboarding = prefs.onboardingDone;
        }
        function cleanup() {
            testContext.setDesktopHost(false);
            loader.active = false;
            wait(0);
            testContext.useLifecycleHost(false);
        }
        function cleanupTestCase() {
            prefs.onboardingDone = oldOnboarding;
        }

        function test_close_asks_the_host_data() {
            return [{tag: "nothing open", open: false}, {tag: "a page open", open: true}];
        }
        function test_close_asks_the_host(data) {
            load(true);
            app.diagnosticsOpen = data.open;
            wait(0);
            app.close();
            compare(testContext.closeCalls("quit"), 1);
            verify(app.visible, "the window stays until the host quits");
            compare(app.diagnosticsOpen, data.open, "nothing is closed on the way");
            compare(decoderHost.backgroundCalls(), 0);
        }

        function test_android_goes_back_first() {
            load(false);
            app.diagnosticsOpen = true;
            wait(0);
            app.close();
            verify(!app.diagnosticsOpen, "Back closes the page");
            compare(testContext.closeCalls("quit"), 0);
        }

        // A start still waiting (for a receiver, or for a session to end) never begins once the window closes.
        function test_a_waiting_start_is_dropped() {
            load(true);
            app.pendingRestart = {kind: "saved", uid: "x"};
            app.awaitingUsbAccess = true;
            app.close();
            compare(app.pendingRestart, null);
            compare(app.awaitingUsbAccess, false);
            compare(testContext.closeCalls("quit"), 1);
        }

        // A source that never answers is given up with Stop while it starts; Android's Stop waits for the start.
        function test_stop_while_starting_data() {
            return [{tag: "desktop", desktop: true}, {tag: "android", desktop: false}];
        }
        function test_stop_while_starting(data) {
            load(data.desktop);
            var monitor = named("monitorScreen");
            monitor.visible = true;
            testContext.setLifecyclePhase(1);
            compare(decoderHost.sessionState, 1);
            compare(findChild(monitor, "stopListeningButton").enabled, data.desktop);
            testContext.setLifecyclePhase(3);
            verify(!findChild(monitor, "stopListeningButton").enabled, "once is enough");
            testContext.setLifecyclePhase(0);
        }

        // A start refused for an option the window owns says which to remove, not only that something is wrong.
        function test_an_owned_option_is_named() {
            load(true);
            compare(app.startErrorText({error: "window-option", errorText: "Remove -N."}, "County"), "Remove -N.");
        }

        function test_ctrl_q() {
            load(true);
            app.requestActivate();
            tryCompare(app, "active", true);
            keySequence("Ctrl+Q");
            tryVerify(function () { return testContext.closeCalls("quit") === 1; }, 1000, "Ctrl+Q closes the app");
        }

        function test_a_slow_close_asks_data() {
            return [{tag: "keep waiting", button: "confirmCancelButton", text: "Keep waiting", call: "keep"},
                    {tag: "close now", button: "confirmActionButton", text: "Close now", call: "now"}];
        }
        function test_a_slow_close_asks(data) {
            load(true);
            app.close();
            verify(!dialog().visible, "not at once");
            testContext.setSlowClose(true);
            tryCompare(dialog(), "visible", true);
            compare(findChild(dialog(), data.button).text, data.text);
            press(data.button);
            compare(testContext.closeCalls(data.call), 1);
            verify(!dialog().visible);
            // Still slow a while later: it asks again.
            testContext.setSlowClose(true);
            tryCompare(dialog(), "visible", true);
        }
    }
}
