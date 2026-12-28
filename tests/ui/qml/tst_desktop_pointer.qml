// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// What a mouse and a keyboard get in a desktop window, and a phone does not: scroll bars, a shade over the control
// under the pointer, the wheel on the spectrum, and shortcuts.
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
        name: "DesktopPointer"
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
            item.requestActivate();
            waitForRendering(item.contentItem);
        }
        function named(name) {
            var found = findChild(item, name);
            verify(found !== null, name + " exists");
            return found;
        }
        function all(node, name, found) {
            if (node.objectName === name)
                found.push(node);
            for (var i = 0; node.children && i < node.children.length; ++i)
                all(node.children[i], name, found);
            return found;
        }
        function shaded(node) {
            return all(node, "hoverShade", []).filter(function (shade) {
                return shade.visible;
            }).map(function (shade) {
                return shade.parent;
            });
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
            testContext.setHostReading("closeQuits", false);
        }
        function cleanupTestCase() {
            prefs.onboardingDone = oldOnboarding;
        }

        function test_scroll_bar_data() {
            return [{tag: "desktop", desktop: true}, {tag: "phone", desktop: false}];
        }
        function test_scroll_bar(data) {
            testContext.setHostReading("closeQuits", data.desktop);
            root.height = 500;
            load("SettingsScreen.qml");
            var page = named("settingsScroll");
            var bars = all(page, "desktopScrollBar", []);
            compare(bars.length, data.desktop ? 1 : 0);
            if (!data.desktop)
                return;
            var bar = bars[0];
            tryCompare(bar, "visible", true);
            verify(!bar.activeFocusOnTab, "no Tab stop");
            compare(page.contentY, 0);
            // Taking hold of it is the user's scroll, as a drag of the page is.
            var moves = createTemporaryObject(spy, root, {target: page, signalName: "movementStarted"});
            mousePress(bar, bar.width / 2, 10);
            compare(moves.count, 1);
            mouseMove(bar, bar.width / 2, 120);
            tryVerify(function () {
                return page.contentY > 100;
            });
            mouseRelease(bar, bar.width / 2, 120);
            // Nothing to scroll, no bar.
            root.height = 20000;
            tryCompare(bar, "visible", false);
        }
        Component {
            id: spy
            SignalSpy {}
        }

        function test_hover_data() {
            return [{tag: "desktop", desktop: true}, {tag: "phone", desktop: false}];
        }
        function test_hover(data) {
            testContext.setHostReading("closeQuits", data.desktop);
            load("SettingsScreen.qml");
            waitForRendering(item);
            var row = named("settingsCompactView");
            mouseMove(row, 40, row.height / 2);
            if (!data.desktop) {
                wait(50);
                compare(all(item, "hoverShade", []).length, 0);
                return;
            }
            tryVerify(function () {
                var on = shaded(item);
                return on.length === 1 && on[0] === row;
            }, 1000, "the row under the pointer alone");
            mouseMove(item, 2, item.height - 2);
            tryVerify(function () {
                return shaded(item).length === 0;
            }, 1000, "gone with the pointer");
        }

        // The parts a sheet covers show nothing under it.
        function test_no_hover_under_a_sheet() {
            loadMain(true);
            item.currentTab = 2;
            var row = findChild(item, "settingsCompactView");
            mouseMove(row, 40, row.height / 2);
            tryVerify(function () {
                return shaded(item.contentItem).indexOf(row) >= 0;
            });
            var sheet = named("closingSlowlyDialog");
            sheet.visible = true;
            tryVerify(function () {
                return shaded(item.contentItem).indexOf(row) < 0;
            });
            sheet.visible = false;
        }

        function test_shortcuts_data() {
            return [{tag: "desktop", desktop: true}, {tag: "phone", desktop: false}];
        }
        function test_shortcuts(data) {
            loadMain(data.desktop);
            tryVerify(function () {
                return item.active;
            });
            for (var step of [[Qt.Key_2, 1], [Qt.Key_3, 2], [Qt.Key_1, 0], [Qt.Key_Comma, 2]]) {
                keyClick(step[0], Qt.ControlModifier);
                compare(item.currentTab, data.desktop ? step[1] : 0);
            }
            // A page over the tabs keeps them where they are.
            item.diagnosticsOpen = true;
            keyClick(Qt.Key_1, Qt.ControlModifier);
            compare(item.currentTab, data.desktop ? 2 : 0);
            item.diagnosticsOpen = false;
            // Find goes to the search of the screen in use, with what it holds selected.
            item.currentTab = 1;
            var search = findChild(findChild(item, "idleHistoryScreen"), "historySearch");
            search.input.text = "851";
            verify(!search.input.activeFocus);
            keyClick(Qt.Key_F, Qt.ControlModifier);
            compare(search.input.activeFocus, data.desktop);
            compare(search.input.selectedText, data.desktop ? "851" : "");
            search.input.text = "";
            wait(300);
        }

        function test_full_screen() {
            if (Qt.platform.os === "osx")
                skip("macOS turns full screen on and off over an animation of its own");
            loadMain(true);
            tryVerify(function () {
                return item.active;
            });
            keyClick(Qt.Key_F11);
            tryCompare(item, "visibility", Window.FullScreen);
            keyClick(Qt.Key_F11);
            tryCompare(item, "visibility", Window.Windowed);
            item.showMaximized();
            tryCompare(item, "visibility", Window.Maximized);
            keyClick(Qt.Key_F11);
            tryCompare(item, "visibility", Window.FullScreen);
            keyClick(Qt.Key_F11);
            tryCompare(item, "visibility", Window.Maximized);
        }

        function test_settings_lists_the_shortcuts_data() {
            return [{tag: "desktop", desktop: true}, {tag: "phone", desktop: false}];
        }
        function test_settings_lists_the_shortcuts(data) {
            testContext.setHostReading("closeQuits", data.desktop);
            load("SettingsScreen.qml");
            compare(named("settingsShortcuts").visible, data.desktop);
        }

        function test_wheel_on_the_spectrum_data() {
            return [{tag: "desktop", desktop: true}, {tag: "phone", desktop: false}];
        }
        function test_wheel_on_the_spectrum(data) {
            testContext.resetCommands();
            testContext.setHostReading("closeQuits", data.desktop);
            load("SpectrumScreen.qml");
            item.exploring = true;
            tryVerify(function () {
                return spectrum.hasData;
            }, 5000);
            spectrum.resetView();
            var area = named("spectrumTapArea");
            var x = Math.round(area.width * 0.25);
            function under() {
                return spectrum.viewLowHz + spectrum.viewSpanHz * x / area.width;
            }
            var hz = under();
            mouseWheel(area, x, 60, 0, 240);
            if (!data.desktop) {
                compare(spectrum.zoom, 1.0);
                return;
            }
            fuzzyCompare(spectrum.zoom, 2.0, 0.001);
            fuzzyCompare(under(), hz, spectrum.viewSpanHz / area.width, "what is under the pointer stays there");
            // Sideways, or with Shift held, it moves the view.
            var low = spectrum.viewLowHz;
            mouseWheel(area, x, 60, -120, 0);
            fuzzyCompare(spectrum.viewLowHz - low, spectrum.viewSpanHz * 0.1, 1.0);
            mouseWheel(area, x, 60, 0, 120, Qt.NoButton, Qt.ShiftModifier);
            fuzzyCompare(spectrum.viewLowHz, low, 1.0);
            fuzzyCompare(spectrum.zoom, 2.0, 0.001);
            // At the end of what the receiver hears it stops, and never asks for another frequency.
            for (var i = 0; i < 30; ++i)
                mouseWheel(area, x, 60, -120, 0);
            compare(spectrum.edgeOvershootHz, 0);
            compare(testContext.manualTuneCalls(), 0);
            mouseWheel(area, x, 60, 0, -1200);
            compare(spectrum.zoom, 1.0);
        }
    }
}
