// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

Item {
    id: testRoot
    width: 420
    height: 900

    Ui.OutlineButton {
        id: behind
        anchors.fill: parent
        text: "Underlying action"
        enabled: !menu.visible
    }
    Ui.ActionMenu {
        id: menu
        title: "County radio"
        actions: [
            {text: "Edit", description: "Change this system"},
            {text: "Remove…", destructive: true},
            {text: "Unavailable", enabled: false}
        ]
    }
    // Issue #949: a row whose label follows a state the action list does not
    // read (the session menu's Turn on / Turn off compact view).
    QtObject {
        id: setting
        property bool on: false
    }
    Ui.ActionMenu {
        id: labelled
        title: "Session options"
        label: function (key) {
            return key === "toggle" ? (setting.on ? "Turn off the thing" : "Turn on the thing") : "";
        }
        actions: [
            {text: "Thing", key: "toggle", objectName: "labelledToggle"},
            {text: "Settings", key: "settings", objectName: "labelledSettings"}
        ]
    }
    SignalSpy { id: labelledTriggered; target: labelled; signalName: "triggered" }
    SignalSpy { id: triggered; target: menu; signalName: "triggered" }
    SignalSpy { id: cancelled; target: menu; signalName: "cancelled" }
    SignalSpy { id: underlying; target: behind; signalName: "clicked" }

    TestCase {
        name: "ActionMenu"
        when: windowShown

        function init() {
            menu.open();
            triggered.clear();
            cancelled.clear();
            underlying.clear();
            waitForRendering(menu);
        }
        function cleanup() {
            menu.visible = false;
            testRoot.height = 900;
        }
        function row(index) {
            var button = findChild(menu, "actionMenuAction" + index);
            verify(button !== null);
            return button;
        }
        function test_rows_and_tokens() {
            compare(menu.accessibleName, "County radio");
            compare(row(0).text, "Edit");
            compare(row(1).text, "Remove…");
            compare(row(1).textColor, Ui.Theme.magenta);
            compare(row(0).textColor, Ui.Theme.buttonSecondaryText);
            compare(findChild(menu, "actionMenuDescription0").text, "Change this system");
            verify(!row(2).enabled);
            mouseClick(row(2));
            row(2).clicked();
            menu.activate(-1);
            menu.activate(3);
            compare(triggered.count, 0);
            verify(menu.visible);
            compare(findChild(menu, "actionMenuCancel").text, "Cancel");
        }
        function test_activation_once() {
            var button = row(1);
            mouseClick(button);
            compare(triggered.count, 1);
            compare(triggered.signalArguments[0][0], 1);
            verify(!menu.visible);
            button.clicked();
            menu.activate(1);
            menu.cancel();
            compare(triggered.count, 1);
            compare(cancelled.count, 0);
            compare(underlying.count, 0);
        }
        function test_drag_from_action_row() {
            testRoot.height = 240;
            verify(waitForPolish(menu));
            var scroll = findChild(menu, "modalSheetScroll");
            verify(scroll.contentHeight > scroll.height);
            compare(scroll.contentY, 0);
            var button = row(0);
            mouseDrag(button, button.width / 2, button.height / 2, 0, -70, Qt.LeftButton);
            tryVerify(function () { return scroll.contentY > 0; });
            tryCompare(scroll, "moving", false);
            verify(menu.visible);
            compare(triggered.count, 0);
            compare(underlying.count, 0);
        }
        // Issue #949: label(key) names the row, in place of its text, with no
        // description line; "" keeps the action's own text. The list stays
        // plain data while the row follows the state.
        function test_label_replaces_text() {
            menu.visible = false;
            setting.on = false;
            labelledTriggered.clear();
            labelled.open();
            try {
                waitForRendering(labelled);
                var toggle = findChild(labelled, "labelledToggle");
                var settings = findChild(labelled, "labelledSettings");
                compare(toggle.text, "Turn on the thing");
                compare(toggle.accessibleName, "Turn on the thing");
                compare(toggle.Accessible.name, "Turn on the thing");
                compare(settings.text, "Settings", "an empty label keeps the text");
                for (var i = 0; i < 2; ++i) {
                    var line = findChild(labelled, "actionMenuDescription" + i);
                    compare(line.text, "");
                    verify(!line.visible);
                }
                setting.on = true;
                compare(toggle.text, "Turn off the thing", "the row follows the state in place");
                compare(toggle.Accessible.name, "Turn off the thing");
                compare(labelled.actions[0].text, "Thing", "the list never holds the label");
                mouseClick(toggle);
                compare(labelledTriggered.count, 1);
                compare(labelledTriggered.signalArguments[0][0], 0);
                verify(!labelled.visible);
                compare(toggle.Accessible.name, "", "no name while closed");
            } finally {
                labelled.visible = false;
                setting.on = false;
            }
        }
        // Issue #949: a press begun on one label and released on another acts
        // on neither; a fresh tap acts on the label it was made on.
        function test_label_change_during_press_drops_the_tap() {
            menu.visible = false;
            setting.on = false;
            labelledTriggered.clear();
            labelled.open();
            try {
                waitForRendering(labelled);
                var toggle = findChild(labelled, "labelledToggle");
                mousePress(toggle);
                setting.on = true;
                compare(toggle.text, "Turn off the thing");
                mouseRelease(toggle);
                compare(labelledTriggered.count, 0, "a tap begun on Turn on never turns it off");
                verify(labelled.visible);
                mouseClick(toggle);
                compare(labelledTriggered.count, 1, "a fresh tap acts");
                verify(!labelled.visible);
            } finally {
                labelled.visible = false;
                setting.on = false;
            }
        }
        function test_cancel_data() {
            return [{tag: "Cancel"}, {tag: "Back"}, {tag: "Escape"}, {tag: "scrim"}];
        }
        function test_cancel(data) {
            if (data.tag === "Cancel")
                mouseClick(findChild(menu, "actionMenuCancel"));
            else if (data.tag === "Back")
                keyClick(Qt.Key_Back);
            else if (data.tag === "Escape")
                keyClick(Qt.Key_Escape);
            else
                mouseClick(menu, 2, 2);
            tryCompare(menu, "visible", false);
            compare(triggered.count, 0);
            compare(cancelled.count, 1);
            compare(underlying.count, 0);
            menu.cancel();
            compare(cancelled.count, 1);
        }
    }
}
