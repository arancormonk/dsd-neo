// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// A talkgroup or radio ID typed to hold: the decoder then follows and plays
// only group calls to it and private calls with it, until the hold is
// released. Opened by Monitor's Hold TG when no call on screen can be held, and
// by the session menu's Hold talkgroup at any time (filled with the ID held).
// Hold sends the number; the hold shown is the decoder's (metrics.heldTg), read
// back, never assumed. A press that queued nothing (no session to send to)
// keeps the sheet open and says so. A number past 24 bits is no ID any decoder
// reports (<dsd-neo/core/tg_hold.h>): the field refuses it before
// holdTalkgroup(), whose unsigned int would otherwise keep only its low 32 bits.
ModalSheet {
    id: sheet
    objectName: "tgHoldSheet"
    panelObjectName: "tgHoldSheetPanel"
    accessibleName: heading.text
    // A form sheet (issue #718): an outside tap keeps a typed number; Cancel,
    // Back and Escape ask first.
    closesOnOutsideTap: false

    // The largest ID a hold names (DSD_TG_HOLD_ID_MAX).
    readonly property double maxId: 16777215
    readonly property double heldId: metrics.heldTg || 0
    // The ID a typed text names, else NaN. ASCII digits only: a locale-aware
    // check lets through digits Number cannot read the same way.
    function parseId(text) {
        if (!/^[0-9]{1,8}$/.test(text))
            return NaN;
        var value = Number(text);
        return value >= 1 && value <= maxId ? value : NaN;
    }
    readonly property double typedId: parseId(idField.text)
    readonly property bool idValid: !isNaN(typedId)
    property string openedText: ""
    property string message: ""
    // Navigation.announce()'s record of what was read out.
    property string announced: ""
    property int announcements: 0

    // @p opener (optional) takes the focus back when the sheet closes: a tap
    // on Hold TG leaves the keyboard focus wherever it was, which is not where
    // the sheet came from. Without one, the focus the sheet found goes back.
    function openSheet(opener) {
        idField.text = heldId > 0 ? Util.idText(heldId) : "";
        openedText = idField.text;
        message = "";
        open();
        if (opener)
            previousFocus = opener;
        idField.input.forceActiveFocus();
    }
    function requestClose() {
        if (idField.text !== openedText)
            discard.ask(function () {
                sheet.visible = false;
            });
        else
            visible = false;
    }
    dismissHandler: requestClose

    function say(text) {
        message = text;
        // Shown where the reader is: scrolled into view, and read out.
        reveal(messageLine);
        Navigation.announce(sheet, messageLine, text);
    }
    // Hold @p id (0 releases): closes once the decoder has the command.
    function send(id) {
        if (!commands.holdTalkgroup(id)) {
            say(qsTr("No running session to send the hold to."));
            return;
        }
        Qt.inputMethod.hide();
        visible = false;
    }
    function submit() {
        if (idValid)
            send(typedId);
    }

    // Nothing here outlives the session it was opened on: a stop, a start or
    // any other change of the session's state closes the sheet and anything
    // it asked. Limit: the host publishes no session identity, so a session
    // replaced between two of its state readings, with both reading running,
    // is not seen (as for the monitor's strip reservation).
    function closeForSession() {
        discard.visible = false;
        sheet.visible = false;
    }
    Connections {
        target: decoderHost
        function onRunningChanged() {
            sheet.closeForSession();
        }
        function onSessionStateChanged() {
            sheet.closeForSession();
        }
    }

    DiscardDialog {
        id: discard
        objectName: "tgHoldDiscard"
        parent: sheet
    }

    ReadableText {
        id: heading
        heading: true
        objectName: "tgHoldHeading"
        width: parent.width
        text: qsTr("Hold talkgroup")
        wrapMode: Text.Wrap
        color: Theme.textPrimary
        font.pixelSize: Theme.fontSize(20)
    }
    PlexTextField {
        id: idField
        objectName: "tgHoldField"
        width: parent.width
        label: qsTr("Talkgroup or radio ID")
        mono: true
        inputMethodHints: Qt.ImhDigitsOnly
        // The keyboard's action key holds: Done, never Next. The field keeps the
        // focus on it, so an ID refused can be corrected; a hold sent closes the
        // sheet and the keyboard (send()).
        enterKeyType: Qt.EnterKeyDone
        keepsFocusOnEnter: true
        hidesKeyboardOnEnter: false
        // No validator: whatever is typed or committed stays and parseId()
        // refuses it with the range error. A validator that dropped a ninth
        // digit, or a keyboard's full-width digit committed on a Hold tap,
        // would leave a shorter text, another valid ID, to be held.
        error: text.length > 0 && !sheet.idValid ? qsTr("Enter an ID from 1 to 16777215.") : ""
        onAccepted: sheet.submit()
    }
    // Under the field, where it shows with the keyboard up.
    ReadableText {
        id: messageLine
        objectName: "tgHoldMessage"
        width: parent.width
        visible: text.length > 0
        text: sheet.message
        Accessible.role: Accessible.AlertMessage
        wrapMode: Text.Wrap
        color: Theme.alert
        font.pixelSize: Theme.fontSize(13)
    }
    ReadableText {
        objectName: "tgHoldHelp"
        width: parent.width
        text: qsTr("Holds group calls to this ID and private calls with this radio. Calls to other talkgroups and radios are not followed or heard until you release the hold. M17 calls and conventional analog audio are not held and still play.")
        wrapMode: Text.Wrap
        color: Theme.textSecondary
        font.pixelSize: Theme.fontSize(13)
    }
    // A scan keeps rotating under a hold: said where it applies, before Hold.
    ReadableText {
        objectName: "tgHoldScanNote"
        width: parent.width
        visible: metrics.scanRotationActive === true
        text: qsTr("A hold does not pause the scan.")
        wrapMode: Text.Wrap
        color: Theme.textSecondary
        font.pixelSize: Theme.fontSize(13)
    }
    GradientButton {
        id: holdButton
        objectName: "tgHoldConfirm"
        width: parent.width
        text: qsTr("Hold")
        accessibleName: sheet.idValid ? qsTr("Hold %1").arg(Util.idText(sheet.typedId)) : qsTr("Hold")
        enabled: decoderHost.running && (inputValid || Navigation.composing)
        inputValid: sheet.idValid
        finishesEditing: false
        onClicked: sheet.submit()
    }
    OutlineButton {
        objectName: "tgHoldRelease"
        width: parent.width
        visible: sheet.heldId > 0
        // The live hold, whatever the field holds: a hold changed while the
        // form is open is the one named and released.
        text: qsTr("Release hold on %1").arg(Util.idText(sheet.heldId))
        // A hold changed under the finger drops the tap: it releases only the hold it named.
        pressKey: function () {
            return "release " + sheet.heldId;
        }
        enabled: decoderHost.running
        onClicked: sheet.send(0)
    }
    OutlineButton {
        objectName: "tgHoldCancel"
        width: parent.width
        text: qsTr("Cancel")
        onClicked: sheet.requestClose()
    }
}
