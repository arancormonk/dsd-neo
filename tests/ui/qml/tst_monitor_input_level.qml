// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #936: the receiver's RF warning on the Monitor (an existing header line,
// never a new one), its readings in "Signal & site", and its speech.
Item {
    id: root
    width: 411
    height: 914
    Ui.MonitorScreen {
        id: monitor
        anchors.fill: parent
        detailsExpanded: true
    }
    TestCase {
        name: "MonitorInputLevel"
        when: windowShown

        readonly property var atRest: ({
                inputLevelState: "none", inputLevelLabel: "", inputLevelStatus: "", inputLevelRms: "",
                inputLevelPeak: "", inputLevelClip: "", inputLevelAlert: false, inputLevelAdvice: "",
                inputLevelAdviceKind: "", inputLevelSeen: false, inputLevelWarning: "",
                inputLevelWarningCurrent: false, inputLevelWarningClip: "", inputLevelWarningPeak: "",
                inputLevelWarningAdvice: "", inputLevelWarningAdviceKind: "", inputLevelWarningText: "",
                inputLevelSpeechSeq: 0, inputLevelSpeech: ""
            })
        function rest() {
            testContext.setMetrics(atRest);
        }
        function init() {
            rest();
            monitor.rfAppActive = true;
            testContext.setHostRunning(true);
        }
        function cleanup() {
            rest();
            testContext.setMetric("scanPaused", false);
            testContext.setMetric("scanRotationActive", false);
            testContext.setMetric("scanTimingVisible", false);
            testContext.setMetric("radioInput", true);
            Ui.Theme.fontScale = 1;
            root.width = 411;
            root.height = 914;
            testContext.setHostRunning(false);
        }
        function item(name) {
            var found = findChild(monitor, name);
            verify(found !== null, name + " exists");
            return found;
        }
        function clipping(current) {
            testContext.setMetrics({
                inputLevelState: "reading", inputLevelLabel: "RF Level", inputLevelStatus: current ? "CLIP" : "OK",
                inputLevelRms: "-12.3", inputLevelPeak: current ? "0.0" : "-6.0", inputLevelClip: current ? "1.9" : "0.0",
                inputLevelAlert: current, inputLevelAdvice: current ? "lower RF gain or add filtering/attenuation" : "",
                inputLevelAdviceKind: current ? "rf" : "", inputLevelSeen: true, inputLevelWarning: "CLIP",
                inputLevelWarningCurrent: current, inputLevelWarningClip: "1.9", inputLevelWarningPeak: "0.0",
                inputLevelWarningAdvice: "lower RF gain or add filtering/attenuation", inputLevelWarningAdviceKind: "rf",
                inputLevelWarningText: "RF Level CLIP 1.9%: lower RF gain or add filtering/attenuation"
            });
        }

        function test_a_warning_takes_the_metadata_line() {
            root.width = 1100;
            var line = item("scanTargetHeader");
            var before = line.text;
            var headerHeight = item("monitorHeader").height;
            var tier = monitor.tier;
            clipping(true);
            tryCompare(line, "textFormat", Text.StyledText);
            verify(line.text.indexOf("RF CLIP 1.9% · lower RF gain or add filtering/attenuation") >= 0, line.text);
            verify(line.text.indexOf(String(Ui.Theme.alert)) >= 0, "in the alert colour");
            compare(item("monitorHeader").height, headerHeight, "no new line: the header keeps its height");
            compare(monitor.tier, tier, "nor the tier");
            // Recent once the readings no longer have it.
            clipping(false);
            tryVerify(function () {
                return line.text.indexOf("Recent RF CLIP 1.9%") >= 0;
            });
            rest();
            tryCompare(line, "text", before);
            compare(line.textFormat, Text.PlainText);
        }
        function test_shorter_forms_where_the_line_is_narrow() {
            clipping(true);
            var line = item("scanTargetHeader");
            // A phone keeps the reading and the action.
            tryVerify(function () {
                return line.text.indexOf("RF CLIP 1.9% · lower gain") >= 0;
            }, 3000, line.text);
            // Each form at the width it needs, longest first, and the status alone below that.
            var fm = Qt.createQmlObject('import QtQuick; FontMetrics {}', line);
            fm.font = line.font;
            for (var form of [monitor.rfWarningFullText, monitor.rfWarningMidText, monitor.rfWarningShortText])
                compare(monitor.rfWarningFitting(fm.advanceWidth(form) + 1), form);
            compare(monitor.rfWarningFitting(fm.advanceWidth(monitor.rfWarningShortText) - 4), "RF CLIP");
            fm.destroy();
            // On screen, narrow with large text, the status still shows first.
            root.width = 320;
            Ui.Theme.fontScale = 2;
            tryVerify(function () {
                return line.text.indexOf(">RF CLIP") >= 0;
            }, 3000, line.text);
            clipping(false);
            tryVerify(function () {
                return line.text.indexOf("Recent CLIP") >= 0;
            }, 3000, line.text);
            // The words are heard whole, without the readings.
            compare(monitor.rfWarningSpoken, "Recent RF level clipping, lower RF gain or add filtering/attenuation");
        }
        function test_replay_and_sender_short_forms() {
            root.width = 320;
            clipping(true);
            testContext.setMetric("inputLevelWarningAdviceKind", "recording");
            compare(monitor.rfWarningShortText, "RF CLIP · recorded too strong");
            testContext.setMetric("inputLevelWarningAdviceKind", "sender");
            compare(monitor.rfWarningShortText, "RF CLIP · lower sender gain");
        }
        function test_a_paused_scan_keeps_its_state() {
            testContext.setMetric("scanResumable", true);
            testContext.setMetric("scanEntryCount", 12);
            testContext.setMetric("scanPaused", true);
            clipping(true);
            var line = item("scanTargetHeader");
            // The warning first, the scan state after it.
            tryVerify(function () {
                var warning = line.text.indexOf("RF CLIP 1.9% · lower gain");
                return warning >= 0 && line.text.indexOf("SCAN PAUSED") > warning;
            }, 3000, line.text);
            // Narrow and large text: the warning still fits whole; only the state's tail may be cut.
            root.width = 320;
            Ui.Theme.fontScale = 2;
            var fm = Qt.createQmlObject('import QtQuick; FontMetrics {}', line);
            fm.font = line.font;
            // Whatever form fits, it comes first and fits whole: the status is never cut.
            tryVerify(function () {
                var plain = line.text.replace(/<[^>]*>/g, "");
                var warning = plain.split(" · SCAN")[0];
                return plain.indexOf("RF CLIP") === 0 && fm.advanceWidth(warning) <= line.width + 0.5;
            }, 3000, line.text + " in " + line.width);
            fm.destroy();
        }
        function test_a_rotation_keeps_its_target_and_gives_up_the_timing() {
            testContext.setMetric("scanRotationActive", true);
            testContext.setMetric("scanTimingVisible", true);
            var timing = item("scanTimingRow");
            tryCompare(timing, "visible", true);
            var target = item("scanTargetHeader");
            clipping(true);
            tryVerify(function () {
                return timing.text.indexOf("RF CLIP 1.9% · lower") === 0;
            }, 3000, timing.text);
            compare(timing.color, Ui.Theme.alert);
            compare(target.textFormat, Text.PlainText, "the target line keeps its own words");
            rest();
            tryCompare(timing, "color", Ui.Theme.textSubdued);
        }
        function test_details_readings_and_advice() {
            var row = item("monitorInputLevel");
            verify(!row.visible, "nothing before the run's first reading");
            clipping(true);
            tryCompare(row, "visible", true);
            compare(item("monitorInputLevelStatus").text, "CLIP");
            compare(item("monitorInputLevelStatus").color, Ui.Theme.alert);
            var advice = item("monitorInputLevelAdvice");
            compare(advice.text, "lower RF gain or add filtering/attenuation");
            // On a clean channel the live reading says OK, and the recent warning's advice stays.
            clipping(false);
            tryCompare(item("monitorInputLevelStatus"), "text", "OK");
            compare(item("monitorInputLevelStatus").color, Ui.Theme.cyan);
            compare(advice.text, "Recent: lower RF gain or add filtering/attenuation");
            // A stale level.
            testContext.setMetrics({inputLevelState: "noInput", inputLevelWarning: ""});
            tryCompare(item("monitorInputLevelStatus"), "text", "No recent samples");
            verify(!advice.visible);
        }
        // Issue #963: a HOT reading the digital AGC set reads as measured, with no
        // warning line, no alert colour and no advice.
        function test_a_reading_the_digital_agc_set_warns_nothing() {
            root.width = 1100;
            var line = item("scanTargetHeader");
            var before = line.text;
            testContext.setMetrics({
                inputLevelState: "reading", inputLevelLabel: "RF Level", inputLevelStatus: "HOT",
                inputLevelRms: "-11.7", inputLevelPeak: "-0.5", inputLevelClip: "0.0", inputLevelAlert: false,
                inputLevelAdvice: "", inputLevelAdviceKind: "", inputLevelSeen: true
            });
            tryCompare(item("monitorInputLevel"), "visible", true);
            compare(item("monitorInputLevelStatus").text, "HOT");
            compare(item("monitorInputLevelStatus").color, Ui.Theme.textSubdued);
            verify(!item("monitorInputLevelAdvice").visible, "no advice");
            verify(!monitor.rfWarningShown, "no RF warning");
            compare(line.text, before, "the header line keeps its own words");
            compare(line.textFormat, Text.PlainText);
        }
        function test_audio_input_readings() {
            testContext.setMetric("radioInput", false);
            testContext.setMetrics({
                inputLevelState: "reading", inputLevelLabel: "Input Level", inputLevelStatus: "LOW",
                inputLevelRms: "-52.0", inputLevelPeak: "-30.0", inputLevelClip: "0.0", inputLevelAlert: true,
                inputLevelAdvice: "raise source/input volume if signal is present", inputLevelAdviceKind: "source",
                inputLevelSeen: true
            });
            var row = item("monitorInputLevel");
            tryCompare(row, "visible", true);
            compare(item("monitorInputLevelStatus").color, Ui.Theme.alert);
            compare(item("monitorInputLevelAdvice").text, "raise source/input volume if signal is present");
            verify(!monitor.rfWarningShown, "an audio input has no RF warning");
        }
        function test_speech_once_and_only_while_shown() {
            var speech = findChild(monitor, "rfLevelSpeech");
            verify(speech !== null);
            var said = speech.announcements;
            clipping(true);
            testContext.setMetrics({inputLevelSpeechSeq: 5, inputLevelSpeech: "RF level clipping, lower RF gain or add filtering/attenuation"});
            tryCompare(speech, "announcements", said + 1);
            compare(speech.announced, "RF level clipping, lower RF gain or add filtering/attenuation");
            // Readings moving, the same event: said once.
            testContext.setMetric("inputLevelWarningClip", "4.2");
            wait(50);
            compare(speech.announcements, said + 1);
            // An event that arrives while the app is away is not said, then or later,
            // even when the app returns at once.
            monitor.rfAppActive = false;
            testContext.setMetrics({inputLevelSpeechSeq: 6, inputLevelSpeech: "RF level OK"});
            monitor.rfAppActive = true;
            wait(800);
            testContext.setMetric("inputLevelWarningClip", "4.3");
            wait(50);
            compare(speech.announcements, said + 1, "an event that arrived while away is never said");
            // The next one, while shown, is.
            testContext.setMetrics({inputLevelSpeechSeq: 7, inputLevelSpeech: "RF level clipping, lower RF gain or add filtering/attenuation"});
            tryCompare(speech, "announcements", said + 2);
            // Off a running session, nothing.
            testContext.setHostRunning(false);
            testContext.setMetrics({inputLevelSpeechSeq: 8, inputLevelSpeech: "RF level OK"});
            wait(50);
            compare(speech.announcements, said + 2);
        }
        function test_tier_five_keeps_it_above_stop() {
            root.width = 640;
            root.height = 360;
            tryCompare(monitor, "scrollAll", true);
            var line = item("monitorRfWarningLine");
            verify(!line.visible);
            clipping(true);
            tryCompare(line, "visible", true);
            verify(item("monitorRfWarningText").text.indexOf("RF CLIP") === 0, item("monitorRfWarningText").text);
            compare(item("scanTargetHeader").textFormat, Text.PlainText, "one copy: the scrolling header keeps its own line");
            rest();
            tryCompare(line, "visible", false);
        }
    }
}
