// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// The mouse wheel and the touchpad's two fingers on the spectrum, in a desktop
// window (Desktop.wheel() makes it; a phone has none): up and down zooms about
// the pointer, sideways or with Shift held moves the view.
Item {
    id: wheel

    /** The SpectrumScreen. */
    required property var screen
    /** The part of it that takes the gestures. */
    required property Item area

    // One event goes one way, by where it mostly points: a hand on a touchpad never moves quite straight. A handler
    // hears of an event by its own axis alone, so both can hear of one: the first takes any with an up or down part.
    function turned(event, across, x) {
        // From the press on, not only once a drag has begun: a view changed under it would add to what its end retunes to.
        if (press.active)
            return;
        var dx = event.angleDelta.x, dy = event.angleDelta.y;
        // Some touchpads tell pixels alone; two of a wheel's units to a pixel feels like the page scrolling under them.
        if (dx === 0 && dy === 0) {
            dx = 2 * event.pixelDelta.x;
            dy = 2 * event.pixelDelta.y;
        }
        if ((dx === 0 && dy === 0) || across !== (dy === 0))
            return;
        var sideways = Math.abs(dx) > Math.abs(dy);
        if (sideways || (event.modifiers & Qt.ShiftModifier))
            wheel.screen.applyWheelPan(sideways ? dx : dy);
        else
            wheel.screen.applyWheelZoom(dy, wheel.area.width > 0 ? x / wheel.area.width : 0.5);
    }

    PointHandler {
        id: press
        parent: wheel.area
        acceptedButtons: Qt.AllButtons
    }
    // Not blocking: once one of these takes the first event of a touchpad's gesture that tells pixels alone, Qt keeps the
    // rest of the gesture from it.
    WheelHandler {
        id: upright
        parent: wheel.area
        enabled: Navigation.allows(wheel.area)
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        target: null
        blocking: false
        onWheel: function (event) {
            wheel.turned(event, false, upright.point.position.x);
        }
    }
    WheelHandler {
        id: across
        parent: wheel.area
        enabled: upright.enabled
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        orientation: Qt.Horizontal
        target: null
        blocking: false
        onWheel: function (event) {
            wheel.turned(event, true, across.point.position.x);
        }
    }
}
