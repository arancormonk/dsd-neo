// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

pragma Singleton
import QtQuick

// What differs where the app is a window on a computer rather than a phone's
// screen: some words, which receivers this build can open, and what a mouse needs.
QtObject {
    /** Whether the app is a desktop window (DecoderHost.closeQuits). */
    readonly property bool on: typeof decoderHost !== "undefined" && !!decoderHost && decoderHost.closeQuits === true

    /** @p computer on a desktop, @p phone elsewhere: two whole sentences, so each can be translated. */
    function text(phone, computer) {
        return on ? computer : phone;
    }

    // The room beside a page's column in @p width: a wide window keeps it as wide as the forms, in the middle.
    function sideMargin(width) {
        return on ? Math.max(Theme.screenPadding, (width - Theme.formWidth) / 2) : Theme.screenPadding;
    }

    // The receiver kinds this build opens; null where the host does not say, which is all of them.
    readonly property var kinds: typeof decoderHost !== "undefined" && decoderHost && decoderHost.receiverKinds !== undefined ? decoderHost.receiverKinds : null
    /** Whether this build opens receiver @p kind ("usb", "airspy", "rtltcp"). Any other source is no receiver: true. */
    function opens(kind) {
        return kinds === null || ["usb", "airspy", "rtltcp"].indexOf(kind) < 0 || kinds.indexOf(kind) >= 0;
    }
    /** Whether this build opens any receiver. One built without the radio parts takes audio and files alone. */
    readonly property bool hasReceiver: kinds === null || kinds.length > 0
    readonly property string noReceiverText: hasReceiver ? "" : qsTr("This version of DSD-neo was built without receivers. It can play audio from the network, or a file.")
    /** The receiver a new choice starts on: @p kind where this build opens it, else the first it does open, else "". */
    function firstKind(kind) {
        return opens(kind) ? kind : hasReceiver ? kinds[0] : "";
    }

    readonly property Component scrollBarType: Component {
        DesktopScrollBar {}
    }
    readonly property Component hoverType: Component {
        HoverShade {}
    }
    readonly property Component findType: Component {
        Shortcut {
            required property var field
            sequences: [StandardKey.Find]
            enabled: Navigation.allows(field) && field.visible && field.enabled
            onActivated: {
                field.input.forceActiveFocus();
                field.input.selectAll();
            }
        }
    }
    /**
     * A scroll bar for @p view, for its ScrollBar.vertical; null on a phone. @p beside: in the
     * margin on the view's right, for a list whose rows reach its edge.
     */
    function scrollBar(view, beside) {
        return on ? scrollBarType.createObject(beside ? view.parent : view, {view: view, beside: beside === true}) : null;
    }
    /** Shows the mouse over @p item, a control whose GatedTapHandler is @p tap, or null for a Qt Quick Control. */
    function hover(item, tap) {
        if (on && item)
            hoverType.createObject(item, {tap: tap});
    }
    /** Gives @p field, a PlexTextField, the Find shortcut while it can be used. */
    function find(field) {
        if (on)
            findType.createObject(field, {field: field});
    }

    // How the shortcuts are written on this computer, and the ones Settings lists.
    readonly property bool mac: Qt.platform.os === "osx" || Qt.platform.os === "macos"
    function keyName(key) {
        return mac ? "\u2318" + key : "Ctrl+" + key;
    }
    readonly property var shortcuts: [
        {text: qsTr("Listen, History, Settings"), keys: [keyName("1"), keyName("2"), keyName("3")].join(", ")},
        {text: qsTr("Search the list on screen"), keys: keyName("F")},
        {text: qsTr("Open Settings"), keys: keyName(",")},
        {text: qsTr("Full screen"), keys: mac ? "\u2303\u2318F" : "F11"},
        {text: qsTr("Back"), keys: "Esc"},
        {text: qsTr("Quit"), keys: keyName("Q")}
    ]
}
