// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

// Issue #924: the words every screen names the app receiver in (Settings'
// Receiver row, the editors' notice, the Explore and Signal search line), so
// no two of them describe one receiver two ways. @a receiver is
// prefs.appReceiver: {kind, rtlSerial, host, port, airspy, damaged}.

.pragma library

// The RTL-TCP server the system editor fills in before one is typed (and
// once stored on new systems of any source). A row holding exactly it never
// had a server chosen: a switch to RTL-TCP offers the app receiver's instead.
var rtlTcpPlaceholderHost = "192.168.1.10"
var rtlTcpPlaceholderPort = 1234

function isRtlTcpPlaceholder(host, port) {
    return String(host || "").trim() === rtlTcpPlaceholderHost && Number(port) === rtlTcpPlaceholderPort
}

// Whether a receiver other than As saved is stored, a damaged one included:
// while it is, every radio start runs on it (or, damaged, refuses).
function isSet(receiver) {
    return !!receiver && (receiver.damaged === true || String(receiver.kind || "").length > 0)
}

// "As saved", "RTL-SDR · any available dongle", "Airspy · 0123456789ABCDEF",
// "RTL-TCP · 192.168.1.5:1234"; a stored choice that fails its rules says so.
function summary(receiver) {
    if (!isSet(receiver))
        return qsTr("As saved")
    if (receiver.damaged === true)
        return qsTr("Damaged settings · choose again")
    if (receiver.kind === "usb") {
        var rtlSerial = String(receiver.rtlSerial || "")
        return rtlSerial.length > 0 ? qsTr("RTL-SDR · %1").arg(rtlSerial) : qsTr("RTL-SDR · any available dongle")
    }
    if (receiver.kind === "airspy") {
        var airspySerial = String((receiver.airspy || {}).serial || "")
        return airspySerial.length > 0 ? qsTr("Airspy · %1").arg(airspySerial) : qsTr("Airspy · any available")
    }
    return qsTr("RTL-TCP · %1:%2").arg(String(receiver.host || "")).arg(receiver.port)
}

// A damaged choice runs no radio start: the start refuses rather than run on
// "any" (AppPrefs::appReceiver()).
function refusedLine() {
    return qsTr("Radio starts are refused until the receiver is chosen again in Settings.")
}

// Under a system's or scan list's radio chips while a receiver is set.
function editorNotice(receiver) {
    if (receiver && receiver.damaged === true)
        return refusedLine()
    return qsTr("Starts on the app receiver (%1) while it is set in Settings.").arg(summary(receiver))
}

// In place of the Explore and Signal search source choice while a receiver is set.
function startsLine(receiver) {
    if (receiver && receiver.damaged === true)
        return refusedLine()
    return qsTr("Starts on the app receiver: %1").arg(summary(receiver))
}
