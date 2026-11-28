// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

Item {
    width: 480
    height: 900

    Loader {
        id: screenLoader
        anchors.fill: parent
    }

    TestCase {
        name: "AirspySourceUi"
        when: windowShown

        function cleanup() {
            screenLoader.source = "";
            // Main's root surfaces outlive it here (the app never unloads it): a screen loaded next would read as
            // covered, and its controls nameless (issue #902 B9).
            Ui.Navigation.rootSurfaces = [];
        }

        function test_wizard_shared_tuner_visibility() {
            screenLoader.source = uiDir + "/WizardScreen.qml";
            var wizard = screenLoader.item;
            verify(wizard !== null);
            wizard.openForAdd(false);
            wizard.step = 1;
            wizard.advancedOpen = true;
            wizard.gainMode = 2;
            var controls = ["systemGainMode", "systemGainField", "systemPpmField", "systemBiasTee"];
            for (var source of ["airspy", "usb", "rtltcp", "airspy"]) {
                wizard.sourceType = source;
                for (var name of controls) {
                    var control = findChild(wizard, name);
                    verify(control !== null, name);
                    compare(control.visible, source !== "airspy", source + ": " + name);
                }
                // The DSP bandwidth is every radio's (issue #806): TETRA and
                // AM hold step 1 on an Airspy until it fits, so it is shown.
                verify(findChild(wizard, "systemBandwidthField").visible, source + ": systemBandwidthField");
            }
        }

        // Issue #806: on an Airspy the Advanced pane names only what it shows
        // (its own gain controls and bias tee, no PPM). The PPM field and the
        // bandwidth choice each take the whole width, the bandwidth under the
        // PPM on an RTL, so neither's words or notes are squeezed into half a
        // phone (B9); each names itself, with no caption over the PPM field.
        // An RTL's gain has its own row above them.
        function test_wizard_airspy_advanced_pane() {
            screenLoader.source = uiDir + "/WizardScreen.qml";
            var wizard = screenLoader.item;
            verify(wizard !== null);
            wizard.openForAdd(false);
            wizard.step = 1;
            wizard.advancedOpen = true;
            var subtitle = findChild(wizard, "wizardAdvancedSubtitle");
            var bw = findChild(wizard, "systemBandwidthField");
            var ppm = findChild(wizard, "systemPpmField");
            verify(subtitle !== null && bw !== null && ppm !== null);
            compare(findChild(wizard, "wizardBandwidthCaption"), null, "no caption repeats the field's label");
            compare(findChild(wizard, "wizardPpmCaption"), null, "no caption repeats the field's label");
            var pane = ppm.parent;
            for (var source of ["airspy", "usb", "rtltcp", "airspy"]) {
                wizard.sourceType = source;
                var airspy = source === "airspy";
                compare(subtitle.text, airspy ? "Gain, bandwidth, bias tee — defaults work" : "Gain, PPM, bandwidth, bias tee — defaults work", source);
                compare(bw.width, pane.width, source + ": the bandwidth takes the row");
                compare(bw.Accessible.name, "Bandwidth", source);
                if (!airspy) {
                    compare(ppm.width, pane.width, source + ": the PPM takes the row");
                    verify(bw.mapToItem(pane, 0, 0).y >= ppm.mapToItem(pane, 0, 0).y + ppm.height, source + ": the bandwidth under the PPM");
                }
            }
        }

        function test_wizard_network_port_visibility() {
            screenLoader.source = uiDir + "/WizardScreen.qml";
            var wizard = screenLoader.item;
            verify(wizard !== null);
            wizard.openForAdd(false);
            var port = findChild(wizard, "wizardPortField");
            verify(port !== null);
            for (var source of ["airspy", "rtltcp", "udp", "tcp", "usb", "file", "airspy"]) {
                wizard.sourceType = source;
                compare(port.visible, ["rtltcp", "udp", "tcp"].indexOf(source) >= 0, source);
            }
        }

        function test_scan_list_shared_tuner_visibility() {
            screenLoader.source = uiDir + "/ScanListScreen.qml";
            var screen = screenLoader.item;
            verify(screen !== null);
            screen.openFor(-1);
            screen.advancedOpen = true;
            screen.gainMode = 2;
            screen.ppmSet = true;
            screen.bandwidthSet = true;
            for (var source of ["airspy", "usb", "rtltcp", "airspy"]) {
                screen.draft = Object.assign({}, screen.draft, {sourceType: source});
                for (var name of ["scanTuner_gainDb", "scanTuner_ppm", "scanBiasTee"]) {
                    var control = findChild(screen, name);
                    verify(control !== null, name);
                    compare(control.visible, source !== "airspy", source + ": " + name);
                }
                // Bandwidth and scan timing still apply to Airspy.
                for (var key of ["bandwidthKhz", "defaultDwellMs", "defaultHoldMs"])
                    verify(findChild(screen, "scanTuner_" + key).visible, key);
            }
        }

        // Issue #924 (A-B2): Save as system from a session on an Airspy keeps
        // that Airspy, by its serial only (its other settings start at the
        // defaults); a detection names its own receiver settings.
        function test_found_session_keeps_its_airspy_serial_data() {
            return [
                {tag: "spectrum Airspy", sys: {sourceType: "airspy", airspy: {serial: "00000000000000AB", lna_gain: "9"}},
                    want: {serial: "00000000000000AB"}},
                {tag: "spectrum any Airspy", sys: {sourceType: "airspy", airspy: {}}, want: {}},
                {tag: "spectrum dongle", sys: {sourceType: "usb", airspy: {serial: "00000000000000AB"}}, want: {}},
                {tag: "detection", sys: {sourceType: "airspy", airspy: {serial: "00000000000000AB"}},
                    detection: {sourceType: "airspy", airspy: {serial: "00000000000000CD", lna_gain: "4"}},
                    want: {serial: "00000000000000CD", lna_gain: "4"}}
            ];
        }
        function test_found_session_keeps_its_airspy_serial(data) {
            screenLoader.source = uiDir + "/WizardScreen.qml";
            var wizard = screenLoader.item;
            verify(wizard !== null);
            wizard.openForFound(data.sys, "851.5000", data.detection);
            compare(JSON.stringify(wizard.airspySettings), JSON.stringify(data.want));
            verify(!wizard.hasUnsavedDraft(), "what the session names is the draft's start, not an edit");
        }

        function test_failure_source_label() {
            screenLoader.source = uiDir + "/Main.qml";
            var app = screenLoader.item;
            verify(app !== null);
            app.attemptedSource = {system: {sourceType: "airspy"}};
            compare(app.sourceLabel(), "Airspy R2 / Mini");
            app.attemptedSource = {system: {sourceType: "airspy", extraArgs: "-F"}};
            compare(app.sourceLabel(), "Configured source: Airspy R2 / Mini (Advanced arguments are also in use)");
            app.attemptedSource = {system: {sourceType: "usb"}};
            compare(app.sourceLabel(), "USB RTL-SDR");
        }
    }
}
