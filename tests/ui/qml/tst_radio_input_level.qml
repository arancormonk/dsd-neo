// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #936: the Radio sheet shows the receiver's level live under the gain
// controls, so stepping the gain down shows CLIP clearing; only for a radio
// input, and only once the run has had a reading.
Item {
    width: 420
    height: 900

    Loader {
        id: loader
        anchors.fill: parent
        source: uiDir + "/RadioSheet.qml"
    }

    TestCase {
        name: "RadioInputLevel"
        when: windowShown

        readonly property var sheet: loader.item

        function init() {
            verify(sheet !== null, "RadioSheet must load");
            testContext.setHostRunning(true);
            sheet.open();
        }

        function cleanup() {
            testContext.setMetrics({inputLevelState: "none", inputLevelLabel: "", inputLevelStatus: "",
                inputLevelPeak: "", inputLevelClip: "", inputLevelAlert: false, inputLevelAdvice: "",
                inputLevelSeen: false});
            testContext.setMetric("radioInput", true);
            if (sheet)
                sheet.visible = false;
            testContext.setHostRunning(false);
        }

        function test_live_level_under_the_gain() {
            var block = findChild(sheet, "radioInputLevel");
            verify(block !== null);
            verify(!block.visible, "nothing before a reading");
            testContext.setMetrics({inputLevelState: "reading", inputLevelLabel: "RF Level", inputLevelStatus: "CLIP",
                inputLevelPeak: "0.0", inputLevelClip: "1.9", inputLevelAlert: true,
                inputLevelAdvice: "lower RF gain or add filtering/attenuation", inputLevelSeen: true});
            tryCompare(block, "visible", true);
            var text = findChild(sheet, "radioInputLevelText");
            compare(text.text, "RF Level CLIP · peak 0.0 dBFS · clip 1.9%");
            compare(text.color, Ui.Theme.alert);
            compare(findChild(sheet, "radioInputLevelAdvice").text, "lower RF gain or add filtering/attenuation");
            // The gain stepped down: OK, no advice, not in the alert colour.
            testContext.setMetrics({inputLevelStatus: "OK", inputLevelPeak: "-6.0", inputLevelClip: "0.0",
                inputLevelAlert: false, inputLevelAdvice: ""});
            tryCompare(text, "text", "RF Level OK · peak -6.0 dBFS · clip 0.0%");
            compare(text.color, Ui.Theme.textSecondary);
            verify(!findChild(sheet, "radioInputLevelAdvice").visible);
            // Stale.
            testContext.setMetric("inputLevelState", "noInput");
            tryCompare(text, "text", "RF Level · no recent samples");
            // Not a radio input: nothing, whatever the readings.
            testContext.setMetric("radioInput", false);
            tryCompare(block, "visible", false);
        }

        // Issue #963: a HOT reading the digital AGC set keeps its reading, with no
        // advice and not in the alert colour.
        function test_a_reading_the_digital_agc_set_has_no_advice() {
            var block = findChild(sheet, "radioInputLevel");
            testContext.setMetrics({inputLevelState: "reading", inputLevelLabel: "RF Level", inputLevelStatus: "HOT",
                inputLevelPeak: "-0.5", inputLevelClip: "0.0", inputLevelAlert: false, inputLevelAdvice: "",
                inputLevelSeen: true});
            tryCompare(block, "visible", true);
            var text = findChild(sheet, "radioInputLevelText");
            tryCompare(text, "text", "RF Level HOT · peak -0.5 dBFS · clip 0.0%");
            compare(text.color, Ui.Theme.textSecondary);
            verify(!findChild(sheet, "radioInputLevelAdvice").visible);
        }
    }
}
