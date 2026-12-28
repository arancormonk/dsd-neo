// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

pragma Singleton
import QtQuick

// What differs where the app is a window on a computer rather than a phone's
// screen: some words, and which receivers this build can open.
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
}
