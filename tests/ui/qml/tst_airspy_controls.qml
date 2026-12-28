// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest

Item {
    width: 480
    height: 900
    Loader { id: loader; width: 440; source: uiDir + "/AirspyControls.qml" }
    SignalSpy { id: edits; target: loader.item; signalName: "edited" }
    TestCase {
        name: "AirspyControls"
        when: windowShown
        function init() {
            verify(loader.item !== null);
            loader.item.settings = ({});
            edits.clear();
        }
        function test_native_gain_modes() {
            var mode = findChild(loader.item, "airspy_gain_mode");
            verify(mode !== null);
            compare(mode.currentIndex, 0);
            loader.item.settings = {gain_mode: "manual", lna_gain: 12, bias_tee: 0};
            compare(mode.currentIndex, 2);
            var gain = findChild(loader.item, "airspy_lna_gain");
            compare(gain.text, "12");
            gain.text = "15";
            gain.editingFinished();
            compare(edits.count, 1);
            compare(edits.signalArguments[0][0], "lna_gain");
            compare(edits.signalArguments[0][1], "15");
            // The display changes only when the owner publishes an applied setting.
            compare(loader.item.settings.lna_gain, 12);
        }
        // A-B6: a switch restored as the engine reads it (on/yes/true/1 in any case) shows On, as it powers the
        // tee; anything else shows Off.
        function test_restored_switch_values_data() {
            return [{tag: "on", value: "on", on: true}, {tag: "ON", value: "ON", on: true},
                    {tag: "Yes", value: "Yes", on: true}, {tag: "TRUE", value: "TRUE", on: true},
                    {tag: "true bool", value: true, on: true}, {tag: "1 number", value: 1, on: true},
                    {tag: "1 text", value: "1", on: true}, {tag: "padded on", value: " on ", on: true},
                    {tag: "off", value: "off", on: false}, {tag: "No", value: "No", on: false},
                    {tag: "false", value: "false", on: false}, {tag: "0 text", value: "0", on: false},
                    {tag: "0 number", value: 0, on: false}, {tag: "false bool", value: false, on: false},
                    // Gate r1 F5: the engine reads a decimal 1 with a sign or a leading zero as on.
                    {tag: "01 text", value: "01", on: true}, {tag: "+1 text", value: "+1", on: true},
                    {tag: "+0 text", value: "+0", on: false},
                    {tag: "2 text", value: "2", on: false}];
        }
        function test_restored_switch_values(data) {
            loader.item.settings = {gain_mode: "manual", bias_tee: data.value, lna_agc: data.value, mixer_agc: data.value};
            for (var key of ["bias_tee", "lna_agc", "mixer_agc"])
                compare(findChild(loader.item, "airspy_" + key).checked, data.on, key);
        }
        // The engine reads the gain mode in any case, so the selector and the fields shown do too.
        // Gate r4 K6: a gain the field's locale validator takes in other digits (Arabic-Indic "١٢") is saved in the
        // ASCII digits the decoder reads.
        function test_locale_digits_save_as_ascii() {
            loader.item.settings = {gain_mode: "manual", lna_gain: 3};
            var gain = findChild(loader.item, "airspy_lna_gain");
            var locale = gain.validator.locale;
            gain.validator.locale = "ar_EG";
            gain.forceActiveFocus();
            gain.text = "\u0661\u0662";
            verify(gain.acceptableInput, "the locale's validator takes it");
            compare(loader.item.pendingSettings().lna_gain, "12");
            edits.clear();
            gain.editingFinished();
            compare(edits.count, 1);
            compare(edits.signalArguments[0][1], "12");
            gain.validator.locale = locale;
            loader.item.resetText();
        }
        // Gate r5 L8: a stored gain in those digits, left untouched, is saved in ASCII too. A control of its own, so
        // no other test's focus decides it.
        function test_untouched_locale_gain_saves_as_ascii() {
            var component = Qt.createComponent(uiDir + "/AirspyControls.qml");
            compare(component.status, Component.Ready, component.errorString());
            var controls = createTemporaryObject(component, loader.parent, {width: 440});
            verify(controls !== null);
            var gain = findChild(controls, "airspy_lna_gain");
            gain.validator.locale = "ar_EG";
            controls.settings = {gain_mode: "manual", lna_gain: "\u0661\u0662"};
            compare(gain.text, "\u0661\u0662", "shown as stored");
            verify(gain.acceptableInput);
            verify(!gain.activeFocus, "never focused");
            compare(controls.pendingSettings().lna_gain, "12");
        }
        // Gate r5f: a serial stored as a JSON number shows as its digits, and Save takes them as text.
        function test_numeric_serial_saves_as_text() {
            loader.item.settings = {serial: 1234567890123456};
            loader.item.resetText();
            var serial = findChild(loader.item, "airspy_serial");
            compare(serial.text, "1234567890123456");
            verify(loader.item.valid);
            var saved = loader.item.pendingSettings().serial;
            compare(typeof saved, "string");
            compare(saved, "1234567890123456");
            loader.item.settings = {serial: "0123456789ABCDEF"};
            compare(typeof loader.item.pendingSettings().serial, "string", "a text serial stays as it is");
        }
        // Gate r5m: a serial no text names exactly (past 2^53, which JavaScript rounds; a list) is no serial and never
        // "any": the field holds Save, Save keeps what is stored, and a serial typed, or the field cleared, mends it.
        function test_serial_no_text_names_holds_save_data() {
            return [{tag: "past 2^53", serial: 9007199254740993}, {tag: "list", serial: []},
                    {tag: "object", serial: {}}, {tag: "fraction", serial: 1234567890123456.5}];
        }
        function test_serial_no_text_names_holds_save(data) {
            loader.item.settings = {serial: data.serial};
            loader.item.resetText();
            var serial = findChild(loader.item, "airspy_serial");
            verify(!loader.item.valid, "Save is held");
            compare(findChild(loader.item, "airspy_serialError").visible, true);
            compare(typeof loader.item.pendingSettings().serial, typeof data.serial, "kept as stored");
            serial.forceActiveFocus();
            serial.text = "0123456789ABCDEF";
            serial.textEdited();
            verify(loader.item.valid);
            compare(loader.item.pendingSettings().serial, "0123456789ABCDEF");
            serial.text = "";
            serial.textEdited();
            verify(loader.item.valid, "cleared: any Airspy, chosen");
            compare(loader.item.pendingSettings().serial, "");
            loader.item.resetText();
            verify(!loader.item.valid, "reset: the stored serial again");
            serial.focus = false;
        }
        // Gate r5z: focusing that field and leaving it without typing commits nothing; Save stays held.
        // PR follow-up: focus moving through untouched fields commits nothing.
        function test_focus_alone_commits_nothing() {
            loader.item.settings = {gain_mode: "manual"};
            loader.item.resetText();
            for (var name of ["airspy_serial", "airspy_sample_rate", "airspy_lna_gain", "airspy_mixer_gain"]) {
                findChild(loader.item, name).forceActiveFocus();
                verify(findChild(loader.item, name).activeFocus, name);
            }
            findChild(loader.item, "airspy_mixer_gain").focus = false;
            compare(edits.count, 0);
            compare(JSON.stringify(loader.item.pendingSettings()), JSON.stringify({gain_mode: "manual"}));
        }
        function test_serial_no_text_names_survives_focus() {
            loader.item.settings = {serial: []};
            loader.item.resetText();
            var serial = findChild(loader.item, "airspy_serial");
            serial.forceActiveFocus();
            verify(serial.activeFocus);
            findChild(loader.item, "airspy_sample_rate").forceActiveFocus();
            verify(!serial.activeFocus);
            compare(edits.count, 0, "nothing committed");
            verify(!loader.item.valid, "Save is held");
            findChild(loader.item, "airspy_sample_rate").focus = false;
        }
        function test_gain_mode_any_case() {
            loader.item.settings = {gain_mode: " Manual", lna_gain: 3};
            compare(findChild(loader.item, "airspy_gain_mode").currentIndex, 2);
            verify(findChild(loader.item, "airspy_lna_gain").visible, "the manual fields show");
            // PR follow-up: and Save takes the mode shown, which the decoder reads.
            compare(loader.item.pendingSettings().gain_mode, "manual");
            loader.item.settings = {gain_mode: "bogus"};
            compare(loader.item.pendingSettings().gain_mode, "bogus", "a mode the editor cannot show is left as stored");
        }
        // A-B6: the gain text shown is what a Save takes. A focused field emptied or out of range is no gain, so the
        // editor holds Save rather than keep the old gain without a word.
        function test_visible_gain_text_must_be_valid() {
            loader.item.settings = {gain_mode: "manual", lna_gain: 12};
            verify(loader.item.valid);
            var gain = findChild(loader.item, "airspy_lna_gain");
            gain.forceActiveFocus();
            gain.text = "";
            verify(!loader.item.valid, "an emptied gain is no gain");
            var error = findChild(loader.item, "airspy_lna_gainError");
            verify(error !== null && error.visible, "it says why");
            compare(error.text, "Enter an index from 0 to 15.");
            gain.text = "16";
            verify(!loader.item.valid, "above the stage's range");
            gain.text = "7";
            verify(loader.item.valid);
            verify(!error.visible);
            compare(loader.item.pendingSettings().lna_gain, "7");
            // Another mode's field is not shown, so it holds nothing.
            gain.text = "";
            loader.item.settings = {gain_mode: "sensitivity", lna_gain: 12};
            verify(loader.item.valid, "a hidden mode's field holds nothing");
        }
        // A-B4: the serial is empty (any Airspy) or exactly 16 hex digits, as the native grammar takes it.
        function test_serial_shape_data() {
            return [{tag: "empty", text: "", ok: true}, {tag: "16 hex", text: "0123456789abcDEF", ok: true},
                    {tag: "0x prefix", text: "0x1234", ok: false}, {tag: "5 digits", text: "12345", ok: false},
                    {tag: "17 digits", text: "0123456789ABCDEF0", ok: false},
                    {tag: "non-hex", text: "0123456789ABCDEG", ok: false}];
        }
        function test_serial_shape(data) {
            var serial = findChild(loader.item, "airspy_serial");
            serial.text = data.text;
            compare(loader.item.valid, data.ok);
            var error = findChild(loader.item, "airspy_serialError");
            verify(error !== null);
            compare(error.visible, !data.ok);
            if (!data.ok)
                compare(error.text, "Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy.");
            compare(findChild(loader.item, "airspy_serialLabel").text, "Serial (empty selects any available Airspy)");
            serial.text = "";
        }
        function test_gain_mode_is_named() {
            compare(findChild(loader.item, "airspy_gain_mode").accessibleName, "Airspy gain mode");
        }
        function test_rate_and_serial_persistence() {
            var airspySettings = {serial: "0123456789ABCDEF", sample_rate: "3000000", gain_mode: "linearity", linearity_gain: 17};
            var row = savedSystems.count;
            verify(savedSystems.add({name: "Airspy test", sourceType: "airspy", freqMhz: "851.375", airspy: airspySettings}));
            var saved = savedSystems.get(row);
            compare(saved.sourceType, "airspy");
            compare(saved.airspy.serial, airspySettings.serial);
            compare(saved.airspy.sample_rate, "3000000");
            compare(saved.airspy.linearity_gain, 17);
            savedSystems.remove(row);
        }
    }
}
