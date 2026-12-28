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

    Loader {
        id: sheets
        active: false
        anchors.fill: parent
        sourceComponent: Ui.ModalSheet {
            ListView {
                id: inner
                objectName: "innerList"
                Component.onCompleted: Ui.Desktop.scrollBar(inner)
                width: parent.width
                height: 200
                clip: true
                model: 100
                delegate: Item {
                    width: 100
                    height: 30
                }
            }
            Item {
                width: 10
                height: 800
            }
        }
    }

    Loader {
        id: followers
        active: false
        anchors.fill: parent
        sourceComponent: Item {
            ListView {
                id: followed
                objectName: "followed"
                Component.onCompleted: Ui.Desktop.scrollBar(followed)
                anchors.fill: parent
                model: 200
                delegate: Item {
                    width: 100
                    height: 30
                }
            }
            Ui.FollowLatest {
                objectName: "follow"
                list: followed
            }
        }
    }

    Loader {
        id: besides
        active: false
        anchors.fill: parent
        sourceComponent: Item {
            id: ground
            property int under: 0
            WheelHandler {
                onWheel: ground.under++
            }
            ListView {
                id: beside
                objectName: "besideList"
                Component.onCompleted: Ui.Desktop.scrollBar(beside, true)
                width: 300
                height: parent.height
                model: 200
                delegate: Item {
                    width: 100
                    height: 30
                }
            }
        }
    }

    Loader {
        id: finders
        active: false
        anchors.fill: parent
        sourceComponent: Ui.PlexFlickable {
            contentHeight: 2000
            Ui.PlexTextField {
                objectName: "searchHere"
                takesFind: true
                y: 100
                width: 200
            }
        }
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
            // Again, in small moves: the page does not take the drag for its own.
            page.contentY = 0;
            var from = Math.round(bar.visualPosition * bar.height) + 10;
            mousePress(bar, bar.width / 2, from);
            var last = 0;
            for (var y = 4; y <= 80; y += 4) {
                mouseMove(bar, bar.width / 2, from + y);
                verify(page.contentY >= last, "on down, never back");
                last = page.contentY;
            }
            mouseRelease(bar, bar.width / 2, from + 80);
            verify(last > 100);
            compare(page.contentY, last, "and it stays there");
            // Taken hold of while the page still runs out from a flick, it stops it.
            page.contentY = 0;
            page.flick(0, -3000);
            tryVerify(function () {
                return page.contentY > 5;
            });
            mousePress(bar, bar.width / 2, Math.round(bar.visualPosition * bar.height) + 10);
            verify(!page.flicking);
            mouseRelease(bar, bar.width / 2, Math.round(bar.visualPosition * bar.height) + 10);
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
            compare(findChild(item, "settingsShortcuts") !== null, data.desktop);
        }

        // The switch in a row that is all one control leaves the row shaded.
        function test_hover_on_a_rows_switch() {
            testContext.setHostReading("closeQuits", true);
            load("SettingsScreen.qml");
            waitForRendering(item);
            var row = named("settingsCompactView");
            for (var x of [40, row.width - 40]) {
                mouseMove(row, x, row.height / 2);
                wait(50);
                compare(shaded(item).length, 1, "at " + x);
                compare(shaded(item)[0], row, "at " + x);
            }
        }

        // A shade is a child of what it lies over: never of a Row, Column or Flow, which would lay it out as one more.
        function test_no_shade_in_a_positioner_data() {
            return ["HomeScreen", "HistoryScreen", "SettingsScreen", "SpectrumScreen", "MonitorScreen", "WizardScreen", "ScanListScreen", "SignalSearchScreen", "ExploreSetupScreen", "RadioReferenceScreen", "ImportsScreen", "TalkgroupsScreen", "MapScreen", "OnboardingScreen", "CallRecordingsScreen", "CapturesScreen", "DiagnosticsScreen", "LicensesScreen"].map(function (name) {
                return {tag: name};
            });
        }
        function test_no_shade_in_a_positioner(data) {
            testContext.setHostReading("closeQuits", true);
            load(data.tag + ".qml");
            for (var shade of all(item, "hoverShade", []))
                verify(shade.parent.positioningComplete === undefined, String(shade.parent));
        }
        function test_hover_on_the_frequency() {
            testContext.setHostReading("closeQuits", true);
            load("SpectrumScreen.qml");
            item.exploring = true;
            tryVerify(function () {
                return spectrum.hasData;
            }, 5000);
            var readout = named("spectrumCenterReadout");
            var column = readout.parent.parent;
            var height = column.height;
            mouseMove(readout, 10, readout.height / 2);
            tryVerify(function () {
                return shaded(item).length === 1;
            });
            compare(column.height, height);
        }

        // Another list's bar in a sheet is one to take hold of, beside the sheet's own; and no control lies under one.
        function test_a_list_in_a_sheet() {
            testContext.setHostReading("closeQuits", true);
            root.height = 560;
            sheets.active = true;
            var sheet = sheets.item;
            sheet.visible = true;
            var list = findChild(sheet, "innerList");
            tryVerify(function () {
                return all(sheet, "desktopScrollBar", []).filter(function (bar) {
                    return bar.visible;
                }).length === 2;
            });
            var inner = all(list, "desktopScrollBar", [])[0];
            mousePress(inner, inner.width / 2, 8);
            mouseMove(inner, inner.width / 2, 80);
            tryVerify(function () {
                return list.contentY > 50;
            });
            mouseRelease(inner, inner.width / 2, 80);
            compare(findChild(sheet, "modalSheetScroll").contentY, 0, "the sheet stays");
            sheets.active = false;
        }

        // The wheel over a bar in the margin turns its own list, and nothing under it.
        function test_wheel_over_a_bar_beside_its_view() {
            testContext.setHostReading("closeQuits", true);
            besides.active = true;
            var list = findChild(besides.item, "besideList");
            var bar = all(besides.item, "desktopScrollBar", [])[0];
            tryCompare(bar, "visible", true);
            verify(bar.x >= list.x + list.width, "in the margin");
            mouseWheel(bar, bar.width / 2, 100, 0, -120);
            verify(list.contentY > 20, "down");
            mouseWheel(bar, bar.width / 2, 100, 0, 1200);
            compare(list.contentY, 0, "and up to its start");
            compare(besides.item.under, 0, "what lies under it hears nothing");
            testContext.scrollTouchpad(bar, bar.width / 2, 100, 0, -10, 4);
            compare(list.contentY, 40, "a touchpad's whole gesture");
            mousePress(bar, bar.width / 2, 10);
            verify(bar.pressed, "a press is still the bar's");
            mouseRelease(bar, bar.width / 2, 10);
            besides.active = false;
        }

        // A call that lands while the thumb is held waits for its release, as under a finger.
        function test_a_call_under_a_held_thumb() {
            testContext.setHostReading("closeQuits", true);
            callHistory.clearAll();
            callHistory.pushMany(40, "TODAY");
            load("HistoryScreen.qml");
            var list = named("callLogList");
            waitForRendering(list);
            list.positionViewAtBeginning();
            var bar = all(item, "desktopScrollBar", []).filter(function (one) {
                return one.view === list;
            })[0];
            tryCompare(bar, "visible", true);
            mousePress(bar, bar.width / 2, 10);
            verify(bar.pressed);
            list.contentY = list.originY + 20;
            callHistory.pushMany(1, "TODAY");
            wait(100);
            verify(list.contentY - list.originY > 5, "it holds still");
            mouseRelease(bar, bar.width / 2, 10);
            tryVerify(function () {
                return Math.abs(list.contentY - list.originY) < 1;
            });
            callHistory.clearAll();
        }

        // A thumb that moves is the reader choosing where to be: what was owed from under the press is dropped.
        function test_a_moved_thumb_drops_what_was_owed() {
            testContext.setHostReading("closeQuits", true);
            followers.active = true;
            var list = findChild(followers.item, "followed");
            var follow = findChild(followers.item, "follow");
            var bar = all(list, "desktopScrollBar", [])[0];
            tryCompare(bar, "visible", true);
            waitForRendering(list);
            mousePress(bar, bar.width / 2, 10);
            verify(follow.isHeld());
            follow.pendingShift = 60;
            mouseMove(bar, bar.width / 2 + 3, 10);
            compare(follow.pendingShift, 60, "a hand that only shakes sideways moves nothing");
            mouseMove(bar, bar.width / 2, 60);
            compare(follow.pendingShift, 0);
            var at = list.contentY;
            verify(at > 0);
            mouseRelease(bar, bar.width / 2, 60);
            compare(list.contentY, at);
            followers.active = false;
        }

        // Find brings its field into view each time, also when the keyboard is on it already.
        function test_find_shows_the_field() {
            testContext.setHostReading("closeQuits", true);
            root.height = 400;
            finders.active = true;
            var page = finders.item;
            var field = findChild(page, "searchHere");
            for (var i = 0; i < 2; ++i) {
                page.contentY = 1000;
                keyClick(Qt.Key_F, Qt.ControlModifier);
                verify(field.input.activeFocus);
                verify(page.contentY <= field.y, "shown, time " + (i + 1));
            }
            Ui.Desktop.openDialogs = 1;
            page.contentY = 1000;
            keyClick(Qt.Key_F, Qt.ControlModifier);
            compare(page.contentY, 1000, "a file dialog keeps the keys");
            Ui.Desktop.openDialogs = 0;
            finders.active = false;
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
            // A turn that is mostly sideways only moves the view.
            spectrum.zoom = 4.0;
            mouseWheel(area, x, 60, 120, 10);
            compare(spectrum.zoom, 4.0);
            // A touchpad that tells pixels alone is heard for its whole gesture, not its first move.
            spectrum.zoom = 1.0;
            testContext.scrollTouchpad(area, x, 60, 0, 20, 6);
            fuzzyCompare(spectrum.zoom, 2.0, 0.001);
            // In a drag it does nothing: what a drag leaves over at its end is a request to retune.
            spectrum.zoom = 2.0;
            spectrum.viewOffsetHz = 0;
            mousePress(area, area.width / 2, 60);
            mouseMove(area, area.width / 2 + 3, 60); // held, and no drag yet
            mouseWheel(area, area.width / 2 + 3, 60, 0, -240);
            compare(spectrum.zoom, 2.0);
            testContext.scrollTouchpad(area, area.width / 2 + 3, 60, 0, -20, 6); // another device, the same press
            compare(spectrum.zoom, 2.0);
            for (var step = 1; step <= 5; ++step)
                mouseMove(area, area.width / 2 + 8 * step, 60);
            mouseWheel(area, area.width / 2 + 40, 60, 0, -480);
            compare(spectrum.zoom, 2.0);
            mouseRelease(area, area.width / 2 + 40, 60);
            compare(testContext.manualTuneCalls(), 0);
            mouseWheel(area, x, 60, 0, -1200);
            compare(spectrum.zoom, 1.0);
        }
    }
}
