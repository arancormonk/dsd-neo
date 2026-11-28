// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// Issue #924: the app receiver, chosen once for every radio start. A form
// sheet over a draft: nothing is stored while it is edited (a dongle attached
// meanwhile starts on the choice in force), Save stores a complete, valid
// choice in one write (prefs.setAppReceiver()), and Cancel, Back or Escape
// ask before an edit goes. Each kind's fields are kept while another kind is
// chosen, here and in the store. The RTL kinds show the bias tee they power,
// which is Radio defaults' shared switch, saved with the choice.
ModalSheet {
    id: sheet

    objectName: "appReceiverSheet"
    accessibleName: qsTr("Receiver")
    closesOnOutsideTap: false

    // The draft: the kind chosen ("" As saved, "usb", "airspy", "rtltcp"),
    // the Airspy's settings as its controls last committed them, and the
    // shared RTL bias tee. The text fields hold the rest.
    property string kind: ""
    property var airspyDraft: ({})
    property bool biasTeeDraft: false
    // The stored choice failed its rules when the sheet opened: Save is the
    // way out even before anything changes.
    property bool openedDamaged: false
    property string openedValue: ""
    property string localMessage: ""
    // A draft exists from openEditor() until the sheet closes: only then is
    // there a choice to judge.
    property bool editing: false
    onVisibleChanged: {
        if (!visible)
            editing = false;
    }

    readonly property bool rtlKind: kind === "usb" || kind === "rtltcp"
    readonly property var kinds: [{key: "", label: qsTr("As saved")}, {key: "usb", label: qsTr("RTL-SDR")},
        {key: "airspy", label: qsTr("Airspy")}, {key: "rtltcp", label: qsTr("RTL-TCP")}]

    // The choice as Save would store it; the other kinds' fields go along and
    // are not looked at (AppPrefs::setAppReceiver()).
    function choice() {
        return {
            kind: kind,
            rtlSerial: rtlSerialField.text,
            host: hostField.text.trim(),
            port: portField.text.trim(),
            airspy: airspyControls.pendingSettings()
        };
    }
    // What a field of the chosen kind says is wrong, in the field's own words.
    readonly property string fieldError: !editing ? ""
        : kind === "usb" ? Util.rtlSerialError(rtlSerialField.text)
        : kind === "rtltcp" ? sessionArgs.endpointError(hostField.text, portField.text)
        : kind === "airspy" ? airspyControls.invalidText() : ""
    // Why Save waits: a field's error, else the store's own rule (an Airspy
    // sample rate it cannot run, say), which no field shows.
    readonly property string validation: !editing ? "" : fieldError.length ? fieldError : prefs.appReceiverError(choice())
    readonly property string storeError: fieldError.length ? "" : validation

    function value() {
        return JSON.stringify([choice(), airspyControls.pendingText(), rtlKind ? biasTeeDraft : null]);
    }

    /** Open on the stored choice; focus goes back to @p opener when it closes. */
    function openEditor(opener) {
        var stored = prefs.appReceiver;
        var known = ["", "usb", "airspy", "rtltcp"].indexOf(stored.kind) >= 0;
        kind = known ? stored.kind : "";
        rtlSerialField.text = stored.rtlSerial || "";
        hostField.text = stored.host || "";
        portField.text = String(stored.port > 0 ? stored.port : 1234);
        airspyDraft = Object.assign({}, stored.airspy || {});
        airspyControls.resetText();
        biasTeeDraft = prefs.biasTee === true;
        openedDamaged = stored.damaged === true;
        localMessage = "";
        openedValue = value();
        editing = true;
        open();
        if (opener)
            previousFocus = opener;
    }
    function closeEditor() {
        visible = false;
        Qt.inputMethod.hide();
    }
    function requestClose() {
        if (visible && value() !== openedValue)
            discard.ask(closeEditor);
        else
            closeEditor();
    }
    dismissHandler: requestClose
    DiscardDialog {
        id: discard
        objectName: "appReceiverDiscard"
        parent: sheet
    }

    function chooseKind(key) {
        if (!Navigation.allows(kindChoice) || kind === key)
            return;
        kind = key;
        localMessage = "";
    }
    function save() {
        if (!Navigation.allows(saveButton))
            return;
        if (validation.length) {
            // The field in error, else the line the store's own reason shows on.
            var field = !fieldError.length ? null : kind === "usb" ? rtlSerialField
                : kind === "rtltcp" ? (hostField.error.length ? hostField : portField) : airspyControls.invalidInput();
            if (field)
                reveal(field);
            else if (storeError.length)
                reveal(validationLine);
            return;
        }
        // The receiver first: a refused write leaves the shared bias tee as it was too.
        if (!prefs.setAppReceiver(choice())) {
            localMessage = qsTr("Could not save the receiver. Check the fields and try again.");
            return;
        }
        if (rtlKind && prefs.biasTee !== biasTeeDraft)
            prefs.biasTee = biasTeeDraft;
        closeEditor();
    }

    ReadableText {
        objectName: "appReceiverTitle"
        heading: true
        width: parent.width
        text: sheet.accessibleName
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(20)
        font.weight: Font.DemiBold
        color: Theme.textPrimary
    }
    ReadableText {
        width: parent.width
        objectName: "appReceiverNextStartNote"
        text: qsTr("Applies from the next start. A running session keeps its receiver.")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSecondary
    }
    ReadableText {
        objectName: "appReceiverDamagedNote"
        width: parent.width
        visible: sheet.openedDamaged
        text: qsTr("The saved receiver settings are damaged, so radio starts are refused. Choose a receiver and save it.")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.alert
        Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
    }

    Flow {
        id: kindChoice
        objectName: "appReceiverKind"
        width: parent.width
        spacing: 10
        Repeater {
            model: sheet.kinds
            DecodeChip {
                required property var modelData
                objectName: "appReceiverKind_" + (modelData.key.length ? modelData.key : "saved")
                text: modelData.label
                selected: sheet.kind === modelData.key
                onClicked: sheet.chooseKind(modelData.key)
            }
        }
    }

    ReadableText {
        objectName: "appReceiverAsSavedNote"
        width: parent.width
        visible: sheet.kind === ""
        text: qsTr("Each system, scan list and Explore use the receiver saved with it.")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSubdued
    }

    // The RTL-SDR by its USB serial, kept exactly as the system editor keeps it.
    PlexTextField {
        id: rtlSerialField
        objectName: "appReceiverRtlSerial"
        width: parent.width
        visible: sheet.kind === "usb"
        mono: true
        label: qsTr("Serial (empty selects any available dongle)")
        error: visible ? Util.rtlSerialError(text) : ""
        inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText | Qt.ImhPreferLatin
    }

    AirspyControls {
        id: airspyControls
        objectName: "appReceiverAirspy"
        width: parent.width
        visible: sheet.kind === "airspy"
        settings: sheet.airspyDraft
        onEdited: function (key, value) {
            var next = Object.assign({}, sheet.airspyDraft);
            next[key] = value;
            sheet.airspyDraft = next;
        }
    }

    // The endpoint rule the start applies (sessionArgs.endpointError()), each field its half.
    PlexTextField {
        id: hostField
        objectName: "appReceiverHost"
        width: parent.width
        visible: sheet.kind === "rtltcp"
        mono: true
        label: qsTr("Host")
        nextField: portField
        error: visible ? sessionArgs.endpointError(text, "1") : ""
        inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
    }
    PlexTextField {
        id: portField
        objectName: "appReceiverPort"
        width: parent.width
        visible: sheet.kind === "rtltcp"
        mono: true
        label: qsTr("Port")
        error: visible ? sessionArgs.endpointError("localhost", text) : ""
        inputMethodHints: Qt.ImhDigitsOnly
        input.validator: RegularExpressionValidator {
            regularExpression: /^[0-9]*$/
        }
    }

    ToggleRow {
        objectName: "appReceiverBiasTee"
        width: parent.width
        visible: sheet.rtlKind
        title: qsTr("Bias tee (antenna power)")
        subtitle: qsTr("Powers an external LNA. The same switch as Bias tee in Radio defaults.")
        checked: sheet.biasTeeDraft
        onToggled: function (on) {
            sheet.biasTeeDraft = on;
        }
    }
    ReadableText {
        objectName: "appReceiverRadioDefaultsNote"
        width: parent.width
        visible: sheet.rtlKind
        text: qsTr("PPM and default gain come from Radio defaults")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(12)
        color: Theme.textSubdued
    }

    ReadableText {
        id: validationLine
        objectName: "appReceiverValidation"
        width: parent.width
        visible: text.length > 0
        text: sheet.localMessage.length ? sheet.localMessage : sheet.storeError
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.alert
        Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
    }

    GradientButton {
        id: saveButton
        objectName: "appReceiverSave"
        width: parent.width
        text: qsTr("Save")
        inputValid: sheet.validation.length === 0
        onClicked: sheet.save()
    }
    OutlineButton {
        objectName: "appReceiverCancel"
        width: parent.width
        text: qsTr("Cancel")
        onClicked: sheet.requestClose()
    }
}
