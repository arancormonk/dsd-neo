// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick

Column {
    id: panel
    property bool gainsOnly: false

    property var settings: ({
    })
    // As the engine reads it (dsd_airspy_config_set()): the mode's name in any case.
    readonly property string gainMode: String(setting("gain_mode", "sensitivity")).trim().toLowerCase()
    // A-B4, A-B6: what a Save would take is what the engine runs. The serial,
    // as typed, is empty (any Airspy) or exactly 16 hexadecimal digits, and
    // every gain field the mode shows holds an index in its stage's range: an
    // emptied or refused field is no gain, never the old one kept unsaid. The
    // editors that save these settings hold Save on it.
    readonly property bool valid: serialValid && gainsValid
    readonly property bool serialValid: {
        for (var i = 0; i < textFields.count; ++i) {
            var row = textFields.itemAt(i) as SettingRow;
            if (row && row.key === "serial" && !row.fieldValid)
                return false;
        }
        return true;
    }
    readonly property bool gainsValid: {
        for (var i = 0; i < gainFields.count; ++i) {
            var row = gainFields.itemAt(i) as GainRow;
            if (row && row.shown && !row.input.acceptableInput)
                return false;
        }
        return true;
    }

    /** The first field that holds Save (see valid), or null. */
    function invalidInput() {
        for (var repeater of [textFields, gainFields]) {
            for (var i = 0; i < repeater.count; ++i) {
                var row = repeater.itemAt(i);
                if (row && row.error.length > 0)
                    return row.input;
            }
        }
        return null;
    }
    /** Why that field holds Save, in its own words, or empty. */
    function invalidText() {
        for (var repeater of [textFields, gainFields]) {
            for (var i = 0; i < repeater.count; ++i) {
                var row = repeater.itemAt(i);
                if (row && row.error.length > 0)
                    return row.error;
            }
        }
        return "";
    }

    signal edited(string key, string value)

    function setting(key, fallback) {
        return settings && settings[key] !== undefined ? settings[key] : fallback;
    }

    // A-B6: a switch as the engine reads it (sessionArgs.airspyValue(), the
    // C++ rule the start writes by): on, yes, true or a decimal 1 ("01",
    // "+1") in any case is on, anything else off. Shown as Off, a restored
    // "on" or "01" would power the tee unseen.
    function switchOn(key, value) {
        if (value === undefined || value === null)
            return false;
        return sessionArgs.airspyValue(key, value) === "1";
    }

    // Gate r4 K6: a gain as the decoder reads it, in ASCII digits. The field's
    // IntValidator follows its locale, so it takes "١٢" (Arabic-Indic 12),
    // which the decoder's strict parse refuses: read it in that locale.
    function asciiGain(input) {
        var text = String(input.text).trim();
        if (/^[0-9]+$/.test(text))
            return text;
        var value = Number.fromLocaleString(Qt.locale(input.validator.locale), text);
        return isFinite(value) ? String(Math.round(value)) : text;
    }

    // The serial grammar the native config takes (airspy_config.c): empty or 16 hex digits.
    function serialShapeValid(text) {
        return /^([0-9A-Fa-f]{16})?$/.test(text);
    }

    // The text fields commit on editingFinished. A form that is saved or
    // dismissed while one still has focus reads what is typed through these.
    /** Every text field's text as it stands now, by setting key. */
    function pendingText() {
        var text = {};
        for (var repeater of [textFields, gainFields]) {
            for (var i = 0; i < repeater.count; ++i) {
                var row = repeater.itemAt(i);
                if (row)
                    text[row.key] = row.input.text;
            }
        }
        return text;
    }

    /** Put every text field back to its committed setting, dropping typing a dismissed form left behind. */
    function resetText() {
        for (var repeater of [textFields, gainFields]) {
            for (var i = 0; i < repeater.count; ++i) {
                var row = repeater.itemAt(i);
                if (!row)
                    continue;
                row.input.text = Qt.binding(function (input) {
                    return function () {
                        return input.committedText;
                    };
                }(row.input));
                if (row.replaced !== undefined)
                    row.replaced = false;
            }
        }
    }

    /** settings with every field's typing that would commit applied, each
     *  gain in the ASCII digits the decoder reads (gate r5 L8: an untouched
     *  stored "١٢" too). */
    function pendingSettings() {
        var next = Object.assign({}, settings);
        for (var i = 0; i < textFields.count; ++i) {
            var row = textFields.itemAt(i) as SettingRow;
            if (!row)
                continue;
            // Gate r5f, r5m: a serial stored as an exact whole number is
            // saved as the text it shows; one no text names stays as stored
            // (Save is held) until the field is typed in.
            var untyped = row.key === "serial" && settings && settings.serial !== undefined
                && typeof settings.serial !== "string" && row.storedSerial !== null;
            if (untyped || row.replaced || row.input.text.trim() !== row.input.committedText)
                next[row.key] = row.input.text.trim();
        }
        // The gain mode as the editor shows it (PR follow-up: " Manual" is
        // saved as "manual", which the decoder reads).
        if (settings && settings.gain_mode !== undefined && ["sensitivity", "linearity", "manual"].indexOf(gainMode) >= 0)
            next.gain_mode = gainMode;
        for (var j = 0; j < gainFields.count; ++j) {
            var gain = gainFields.itemAt(j) as GainRow;
            if (!gain || !gain.input.acceptableInput)
                continue;
            var ascii = panel.asciiGain(gain.input);
            if (gain.input.text !== gain.input.committedText || ascii !== gain.input.committedText)
                next[gain.key] = ascii;
        }
        return next;
    }

    spacing: 12

    ReadableText {
        width: parent.width
        text: qsTr("Airspy R2 / Mini")
        color: Theme.textPrimary
        font.pixelSize: Theme.fontSize(16)
    }

    ReadableText {
        width: parent.width
        visible: panel.setting("actual_rate", 0) > 0
        text: panel.setting("actual_serial", "") + " · " + (panel.setting("actual_rate", 0) / 1e+06) + " MS/s"
        color: Theme.textSecondary
        font.pixelSize: Theme.fontSize(13)
    }

    Repeater {
        id: textFields

        model: [{
            "key": "serial",
            "label": qsTr("Serial (empty selects any available Airspy)"),
            "value": ""
        }, {
            "key": "sample_rate",
            "label": qsTr("Sample rate (samples/s or auto)"),
            "value": "auto"
        }]

        component SettingRow: Column {
            id: textRow
            required property var modelData
            readonly property string key: modelData.key
            property alias input: textField
            // Gate r5m: the stored serial as the text that names it (C++, so a
            // number too large for JavaScript is never rounded), or null for
            // one no text names (2^53 and up, a list): no serial and never
            // "any", so the field holds Save until something is typed in it.
            readonly property var storedSerial: key === "serial"
                ? sessionArgs.airspySerialText(panel.settings ? panel.settings.serial : undefined) : ""
            property bool replaced: false
            onStoredSerialChanged: replaced = false
            readonly property bool storedInvalid: storedSerial === null && !replaced
            // Only the serial has a shape checked here; a rate the device
            // cannot run is the start's to refuse (A-B4).
            readonly property bool fieldValid: key !== "serial" || panel.gainsOnly
                || (!storedInvalid && panel.serialShapeValid(textField.text.trim()))
            readonly property string error: fieldValid ? "" : qsTr("Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy.")

            width: panel.width
            spacing: 4
            visible: !panel.gainsOnly

            // Read as the field's name (issue #782), not on its own.
            Text {
                id: textLabel
                objectName: "airspy_" + modelData.key + "Label"
                width: parent.width
                wrapMode: Text.Wrap
                text: modelData.label
                color: Theme.textSecondary
                font.pixelSize: Theme.fontSize(13)
                Accessible.ignored: true
            }

            PlexInput {
                id: textField
                Accessible.name: !navigationAllowed || !visible ? "" : textLabel.text

                readonly property string committedText: modelData.key === "serial" ? (textRow.storedSerial === null ? "" : textRow.storedSerial)
                    : modelData.key === "sample_rate" && Number(panel.setting(modelData.key, 0)) === 0 ? "auto" : String(panel.setting(modelData.key, modelData.value))

                objectName: "airspy_" + modelData.key
                width: parent.width
                text: committedText
                onTextEdited: textRow.replaced = true
                Accessible.description: !navigationAllowed || !visible ? "" : [placeholderText, parent.error].filter(function (s) {
                    return s.length > 0;
                }).join(". ")
                // Leaving a field commits only a change (PR follow-up: focus
                // alone leaves an editor's draft as it was); a serial no text
                // names commits "" only once typed in (gate r5z: else it would
                // choose any Airspy).
                onEditingFinished: {
                    if (text.trim() !== committedText || (textRow.storedSerial === null && textRow.replaced))
                        panel.edited(modelData.key, text.trim());
                }
            }

            ReadableText {
                objectName: "airspy_" + modelData.key + "Error"
                width: parent.width
                visible: text.length > 0
                text: parent.error
                wrapMode: Text.Wrap
                color: Theme.alert
                font.pixelSize: Theme.fontSize(12)
            }

        }
        delegate: SettingRow {}

    }

    ReadableText {
        width: parent.width
        visible: panel.settings.rates !== undefined
        text: qsTr("Available rates: ") + (panel.settings.rates || []).join(", ")
        color: Theme.textSecondary
        wrapMode: Text.Wrap
        font.pixelSize: Theme.fontSize(12)
    }

    PlexComboBox {
        objectName: "airspy_gain_mode"
        width: parent.width
        accessibleName: qsTr("Airspy gain mode")
        model: [qsTr("Sensitivity"), qsTr("Linearity"), qsTr("Manual gain")]
        currentIndex: Math.max(0, ["sensitivity", "linearity", "manual"].indexOf(panel.gainMode))
        onActivated: panel.edited("gain_mode", ["sensitivity", "linearity", "manual"][currentIndex])
    }

    Repeater {
        id: gainFields

        model: [{
            "key": "sensitivity_gain",
            "label": qsTr("Sensitivity index"),
            "mode": "sensitivity",
            "max": 21,
            "value": 10
        }, {
            "key": "linearity_gain",
            "label": qsTr("Linearity index"),
            "mode": "linearity",
            "max": 21,
            "value": 10
        }, {
            "key": "lna_gain",
            "label": qsTr("LNA gain index"),
            "mode": "manual",
            "max": 15,
            "value": 1
        }, {
            "key": "mixer_gain",
            "label": qsTr("Mixer gain index"),
            "mode": "manual",
            "max": 15,
            "value": 5
        }, {
            "key": "vga_gain",
            "label": qsTr("VGA gain index"),
            "mode": "manual",
            "max": 15,
            "value": 5
        }]

        component GainRow: Column {
            required property var modelData
            readonly property string key: modelData.key
            property alias input: gainField
            // The mode's own fields, whatever hides the panel itself.
            readonly property bool shown: panel.gainMode === modelData.mode
            readonly property string error: !shown || gainField.acceptableInput ? "" : qsTr("Enter an index from 0 to %1.").arg(modelData.max)

            width: panel.width
            spacing: 4
            visible: shown

            // Read as the field's name (issue #782), not on its own.
            Text {
                id: gainLabel
                text: modelData.label + " (0–" + modelData.max + ")"
                color: Theme.textSecondary
                font.pixelSize: Theme.fontSize(13)
                Accessible.ignored: true
            }

            PlexInput {
                id: gainField
                Accessible.name: !navigationAllowed || !visible ? "" : gainLabel.text

                readonly property string committedText: String(panel.setting(modelData.key, modelData.value))

                objectName: "airspy_" + modelData.key
                width: parent.width
                text: committedText
                onEditingFinished: {
                    if (acceptableInput && panel.asciiGain(gainField) !== committedText)
                        panel.edited(modelData.key, panel.asciiGain(gainField));

                }

                validator: IntValidator {
                    bottom: 0
                    top: modelData.max
                }

            }

            ReadableText {
                objectName: "airspy_" + modelData.key + "Error"
                width: parent.width
                visible: text.length > 0
                text: parent.error
                wrapMode: Text.Wrap
                color: Theme.alert
                font.pixelSize: Theme.fontSize(12)
            }

        }
        delegate: GainRow {}

    }

    Repeater {
        model: [{
            "key": "lna_agc",
            "label": qsTr("LNA AGC")
        }, {
            "key": "mixer_agc",
            "label": qsTr("Mixer AGC")
        }, {
            "key": "bias_tee",
            "label": qsTr("Bias tee")
        }]

        delegate: ToggleRow {
            objectName: "airspy_" + modelData.key
            required property var modelData

            width: panel.width
            visible: modelData.key === "bias_tee" ? !panel.gainsOnly : panel.gainMode === "manual"
            title: modelData.label
            checked: panel.switchOn(modelData.key, panel.setting(modelData.key, 0))
            onToggled: function(on) {
                panel.edited(modelData.key, on ? "1" : "0");
            }
        }

    }

}
