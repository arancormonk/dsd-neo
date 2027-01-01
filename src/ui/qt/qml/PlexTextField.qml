// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// Text input in the house style: quiet surface, 1px control border that turns
// cyan with focus. `mono` switches the value to Plex Mono for data-shaped fields.
Rectangle {
    id: control

    property alias text: input.text
    property alias placeholderText: placeholder.text
    property alias inputMethodHints: input.inputMethodHints
    property alias input: input
    // The field Ctrl+F goes to on a desktop, while its screen is the one in use.
    property bool takesFind: false
    Component.onCompleted: {
        if (takesFind)
            Desktop.find(control);
    }
    property bool mono: false
    property string label: placeholderText
    property string hint: ""
    property string error: ""
    readonly property string problem: error.length ? error : notSaved
    property string unit: ""
    property var nextField: null
    // Enter with no next field hides the keyboard; by default the field also
    // lets go of the keyboard focus. A field whose results show as you type (a
    // search) keeps it, so the keyboard user stays in the field.
    property bool keepsFocusOnEnter: false
    // Enter with no next field hides the keyboard unless this is false: a form
    // that refuses what was typed keeps it up for the correction, and hides it
    // itself once it takes the entry.
    property bool hidesKeyboardOnEnter: true
    // The action the on-screen keyboard's Enter key shows and reports
    // (EnterKey.type; Android's imeOptions). The default leaves it to Qt; a
    // search sets Qt.EnterKeySearch, so the keyboard never offers Next, which
    // Qt turns into a Tab to the next control.
    property int enterKeyType: Qt.EnterKeyDefault
    property alias echoMode: input.echoMode
    signal accepted
    Accessible.ignored: true

    // Fires on Enter or focus loss — for fields whose consumer is too expensive
    // to run per keystroke (persisted preferences, argv rebuilds).
    signal editingFinished

    // Why what is typed here is not saved: it stays typed, where the field's
    // binding shows what is stored, and so does this line, until it is saved
    // or the field shows something else. The binding stays for the next change.
    property string notSaved: ""
    // Typed, or Enter pressed, since it was refused. Only then is it tried
    // again, not when the keyboard passes through. Enter ends an edit twice,
    // once before it is reported: it counts only for a refusal of before.
    property bool triedAnew: false
    property bool refusedNow: false
    property bool saving: false
    function markRefused(why) {
        notSaved = why;
        refusedNow = why.length > 0;
        Qt.callLater(function () {
            control.refusedNow = false;
        });
    }
    /** Gives what is typed to @p save, which returns why it is not saved, or "". */
    function saveTyped(save) {
        if (notSaved.length && !triedAnew)
            return;
        triedAnew = false;
        var typed = text;
        saving = true;
        var refusal = save(typed);
        if (refusal.length && text !== typed) {
            input.remove(0, input.length);
            input.insert(0, typed);
        }
        saving = false;
        markRefused(refusal);
    }

    readonly property real labelHeight: label.length ? fieldLabel.implicitHeight + 8 : 0
    readonly property real helperHeight: helper.visible ? helper.implicitHeight + 8 : 0
    implicitHeight: Math.max(Theme.minimumTouchSize, input.implicitHeight + 24) + labelHeight + helperHeight
    radius: 10
    color: Theme.dark ? Theme.bg : Theme.panel
    border.width: 1
    border.color: problem.length ? Theme.alert : input.activeFocus ? Theme.cyan : Theme.controlBorder

    Text {
        id: fieldLabel
        x: 14
        y: 8
        width: parent.width - 28
        visible: control.label.length > 0
        text: control.label + (control.unit.length ? " · " + control.unit : "")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: Theme.textSecondary
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(12)
        Accessible.ignored: true
    }

    TextInput {
        id: input
        // Issue #902: its reach for the keyboard (PressGate).
        property alias inReach: input.reachable

        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        anchors.topMargin: control.labelHeight
        anchors.bottomMargin: control.helperHeight
        verticalAlignment: TextInput.AlignVCenter
        font.family: control.mono ? Theme.mono : Theme.sans
        font.pixelSize: Theme.fontSize(15)
        color: Theme.textPrimary
        selectionColor: Qt.alpha(Theme.cyan, 0.35)
        selectedTextColor: Theme.textPrimary
        clip: true
        EnterKey.type: control.enterKeyType
        // Held while it has the focus (see OutlineButton).
        activeFocusOnTab: (Navigation.allows(control) && visible && control.enabled) || activeFocus
        // Issue #902: Qt makes an editable text focusable, with a SetFocus
        // action, whatever its flags; covered or hidden, the field is a plain
        // pane, so a node a screen reader still holds can take no focus.
        Accessible.role: navigationAllowed && visible ? Accessible.EditableText : Accessible.Pane
        // Issue #902: hidden or covered, it keeps no focus and takes no key (PressGate).
        readonly property bool reachable: navigationAllowed && visible
        Accessible.name: !navigationAllowed || !visible ? "" : control.label
        Accessible.focusable: navigationAllowed && visible
        // The label is the name; the unit, an example the placeholder shows
        // (issue #782: read even once the field has text) and the helper line
        // are the description, so the field reads as one item. Qt withholds a
        // password field's name (QQuickAccessibleAttached::name()), so there
        // the label leads the description instead. A bare number in the
        // placeholder (a default, "30") would read like the field's value, so
        // only a worded example is read.
        readonly property bool secret: echoMode === TextInput.Password
        readonly property bool placeholderWorded: control.placeholderText !== control.label && !/^\s*[-+]?[0-9]+([.,][0-9]+)?\s*$/.test(control.placeholderText)
        Accessible.description: !navigationAllowed || !visible ? "" : [secret ? control.label : "", control.unit, placeholderWorded ? control.placeholderText : "", control.hint, control.problem].filter(function (s) {
            return s.length > 0;
        }).join(". ")
        Accessible.passwordEdit: echoMode === TextInput.Password
        readonly property bool navigationAllowed: Navigation.allows(control)
        Accessible.ignored: !navigationAllowed || !visible
        // A field that keeps the focus takes Enter and Return (the keyboard's
        // action key, a hardware keyboard's Enter or its keypad's), pressed
        // and released: TextInput lets both through after `accepted`, and on
        // Android a hardware Enter that went on moved the keyboard focus to
        // the next control, where the next letter typed was lost. After the
        // item, so `accepted` still comes from TextInput itself.
        Keys.priority: Keys.AfterItem
        Keys.onPressed: function (event) {
            if (control.keepsFocusOnEnter && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter))
                event.accepted = true;
        }
        Keys.onReleased: function (event) {
            // A key pressed on a control and let go in the field ends its hold.
            Navigation.activationRelease(event);
            if (control.keepsFocusOnEnter && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter))
                event.accepted = true;
        }
        onTextChanged: {
            if (control.saving)
                return;
            control.triedAnew = true;
            if (!activeFocus)
                control.notSaved = "";
        }
        onAccepted: {
            if (!control.refusedNow)
                control.triedAnew = true;
            control.accepted();
            if (control.nextField)
                control.nextField.input.forceActiveFocus();
            else {
                if (!control.keepsFocusOnEnter)
                    focus = false;
                if (control.hidesKeyboardOnEnter)
                    InputMethod.hide();
            }
        }
        onEditingFinished: control.editingFinished()
    }

    // The helper and the placeholder are read in the field's description.
    Text {
        id: helper
        x: 14
        Accessible.ignored: true
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 8
        width: parent.width - 28
        visible: text.length > 0
        text: control.problem.length ? control.problem : control.hint
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: control.problem.length ? Theme.alert : Theme.textSecondary
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(12)
    }

    Text {
        id: placeholder
        Accessible.ignored: true
        // Plain, as the field and its label and helper lines are.
        textFormat: Text.PlainText

        anchors.fill: input
        verticalAlignment: Text.AlignVCenter
        visible: input.text.length === 0 && !input.activeFocus && control.placeholderText !== control.label
        font: input.font
        color: Theme.textSubdued
        elide: Text.ElideRight
    }

    GatedTapHandler {
        hoverable: false
        enabled: Navigation.allows(control) && control.enabled
        onAllowedTap: input.forceActiveFocus()
    }
}
