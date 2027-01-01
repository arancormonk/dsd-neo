// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util
import "ReceiverText.js" as ReceiverText

// Issue #924: the app receiver, chosen once for every radio start. A form
// sheet over a draft: nothing is stored while it is edited, Save stores a
// complete, valid choice in one write (prefs.setAppReceiver()), and Cancel,
// Back or Escape ask before an edit goes. While it is open auto-start starts
// nothing: a dongle attached meanwhile is not started, and that attach is used
// up (android/README.md). Each kind's fields are kept while another kind is
// chosen, here and in the store. The RTL kinds show the bias tee they power,
// which is Radio defaults' shared switch, saved with the choice.
//
// The same form switches one saved site's own receiver (openForSite()): the
// kinds a site can be switched between, no As saved and no shared bias tee,
// and Save stores it on that row alone (savedSystems.updateReceiver()).
ModalSheet {
    id: sheet

    objectName: "appReceiverSheet"
    accessibleName: siteMode ? Util.fill(qsTr("Receiver for %1"), [siteLabel]) : qsTr("Receiver")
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
    // A saved site's receiver (openForSite()): its uid, the name its card's
    // lists give it, and its row as the sheet opened, for what the switch
    // keeps (PPM and bias tee). Empty for the app receiver.
    property string siteUid: ""
    property string siteLabel: ""
    property var siteRow: ({})
    readonly property bool siteMode: siteUid.length > 0
    // A draft exists from openEditor() or openForSite() until the sheet
    // closes: only then is there a choice to judge, and only one of the kind
    // it was opened for ("app" or "site") can be saved.
    property bool editing: false
    property string draftMode: ""
    // Hidden with the screen it is on (a start that leaves Home, the sheet
    // under it closing), it closes as well and the draft goes: it never shows
    // again later over what changed meanwhile, and a site's draft never turns
    // into one for the app receiver.
    onVisibleChanged: {
        if (visible)
            return;
        visible = false;
        editing = false;
        draftMode = "";
        siteUid = "";
    }

    readonly property bool rtlKind: kind === "usb" || kind === "rtltcp"
    readonly property var kinds: (siteMode ? [] : [{key: "", label: qsTr("As saved")}]).concat([{key: "usb", label: qsTr("RTL-SDR")},
        {key: "airspy", label: qsTr("Airspy")}, {key: "rtltcp", label: qsTr("RTL-TCP")}])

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
        return JSON.stringify([choice(), airspyControls.pendingText(), rtlKind && !siteMode ? biasTeeDraft : null]);
    }
    // The draft as it stands; a refused Save's reason (localMessage) goes
    // with any change to it, so the line under the fields always speaks of
    // the draft shown.
    readonly property string draftValue: editing ? value() : ""
    onDraftValueChanged: localMessage = ""

    // The draft's fields, then the baseline Cancel compares with, then the sheet.
    function begin(fields, opener) {
        kind = fields.kind;
        rtlSerialField.text = fields.rtlSerial;
        hostField.text = fields.host;
        // No port (0) starts as 1234, except a port the draft keeps unset
        // (keepNoPort): the site's own missing or malformed one stays empty.
        portField.text = fields.port > 0 ? String(fields.port) : fields.keepNoPort === true ? "" : "1234";
        airspyDraft = Object.assign({}, fields.airspy);
        airspyControls.resetText();
        localMessage = "";
        openedValue = value();
        draftMode = siteMode ? "site" : "app";
        editing = true;
        open();
        if (opener)
            previousFocus = opener;
    }

    /**
     * Open on the stored choice; focus goes back to @p opener when it closes.
     * @p startKind, when given, is the kind the draft starts on instead (one
     * whose stored fields are not complete yet), part of what Cancel keeps.
     */
    function openEditor(opener, startKind) {
        var stored = prefs.appReceiver;
        var known = ["", "usb", "airspy", "rtltcp"].indexOf(stored.kind) >= 0;
        siteUid = "";
        siteLabel = "";
        siteRow = ({});
        biasTeeDraft = prefs.biasTee === true;
        openedDamaged = stored.damaged === true;
        begin({kind: typeof startKind === "string" ? startKind : known ? stored.kind : "", rtlSerial: stored.rtlSerial || "",
               host: stored.host || "", port: stored.port, airspy: stored.airspy || {}}, opener);
    }

    /**
     * Open on saved site @p uid's own receiver (RTL-SDR, RTL-TCP or Airspy);
     * focus goes back to @p opener when it closes. The kind the row is on
     * starts from the row as it is (an Airspy with no settings is any Airspy
     * with its defaults; an RTL-TCP row's missing or malformed port stays
     * empty, for the validation to ask for one). Another kind starts from
     * what the row kept of it, else from the app receiver's settings for it,
     * else empty: the serial only a USB row keeps.
     */
    function openForSite(uid, opener) {
        var row = savedSystems.getByUid(uid);
        if (!row.uid || ["usb", "rtltcp", "airspy"].indexOf(row.sourceType) < 0)
            return;
        var stored = prefs.appReceiver || {};
        var usb = row.sourceType === "usb";
        var rtltcp = row.sourceType === "rtltcp";
        var ownHost = rtltcp || String(row.host || "").trim().length > 0;
        var ownAirspy = row.sourceType === "airspy" || Object.keys(row.airspy || {}).length > 0;
        siteUid = uid;
        siteLabel = savedSystems.siteLabel(uid);
        siteRow = row;
        openedDamaged = false;
        begin({kind: row.sourceType, rtlSerial: usb ? row.rtlSerial || "" : row.rtlSerial || stored.rtlSerial || "",
               host: ownHost ? row.host || "" : stored.host || "", port: ownHost ? row.port : stored.port, keepNoPort: rtltcp,
               airspy: ownAirspy ? row.airspy || {} : stored.airspy || {}}, opener);
    }
    function closeEditor() {
        visible = false;
        InputMethod.hide();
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
    }
    function save() {
        if (!Navigation.allows(saveButton))
            return;
        // Only the draft the sheet was opened on, for what it was opened for.
        if (!editing || draftMode !== (siteMode ? "site" : "app"))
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
        // A site's receiver on its row alone; refused, the row is as it was
        // and the reason shows.
        if (siteMode) {
            var receiver = choice();
            if (siteRow.opened !== undefined)
                receiver.opened = siteRow.opened;
            var result = savedSystems.updateReceiver(siteUid, receiver);
            if (result.ok !== true) {
                localMessage = result.message || qsTr("Could not save the receiver. Check the fields and try again.");
                reveal(validationLine);
                return;
            }
            closeEditor();
            return;
        }
        // The receiver and, for an RTL kind, the shared bias tee it powers, in
        // one checked write: a refused one leaves both as they were.
        if (!prefs.setAppReceiver(choice(), rtlKind ? biasTeeDraft : undefined)) {
            localMessage = prefs.lastSave().text || qsTr("Could not save the receiver. Check the fields and try again.");
            return;
        }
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
    // A site's starts run on the app receiver while one is set (or are
    // refused while it is damaged): the switch saved here waits for As saved.
    ReadableText {
        objectName: "siteReceiverAppNotice"
        width: parent.width
        visible: sheet.siteMode && ReceiverText.isSet(prefs.appReceiver)
        text: visible ? ReceiverText.editorNotice(prefs.appReceiver) : ""
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: visible && (prefs.appReceiver || {}).damaged === true ? Theme.alert : Theme.textSecondary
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
                // A stored choice keeps showing the kind it is on.
                visible: Desktop.opens(modelData.key) || selected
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
        visible: sheet.rtlKind && !sheet.siteMode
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
        visible: sheet.rtlKind && !sheet.siteMode
        text: qsTr("PPM and default gain come from Radio defaults")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(12)
        color: Theme.textSubdued
    }

    // What the switch keeps of the site's RTL tuner, changed in its editor.
    ReadableText {
        objectName: "siteReceiverKept"
        width: parent.width
        visible: sheet.siteMode && sheet.rtlKind
        readonly property int tee: Number(sheet.siteRow.biasTee)
        text: Util.fill(qsTr("This site keeps its PPM correction (%1) and bias tee (%2)."),
                        [String(sheet.siteRow.ppm || "").length > 0 ? sheet.siteRow.ppm : qsTr("App default"),
                         tee === 1 ? qsTr("On") : tee === 0 ? qsTr("Off") : qsTr("App default")])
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
        text: sheet.storeError.length ? sheet.storeError : sheet.localMessage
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
