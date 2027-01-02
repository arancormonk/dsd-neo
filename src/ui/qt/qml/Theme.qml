// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

pragma Singleton
import QtQuick

// The "Instrument" token set: the launcher icon's cyan→magenta on near-black, with
// an exact light counterpart whose accents are the same hues darkened for contrast
// on white. Every color and size in the UI resolves through here — screens never
// hard-code a hex value, so the appearance switch is one property flip.
QtObject {
    // 0 = follow the OS, 1 = light, 2 = dark; bound to the persisted preference.
    readonly property int appearance: (typeof prefs !== "undefined" && prefs) ? prefs.appearance : 0
    // Qt.ColorScheme: 0 unknown, 1 light, 2 dark. Unknown lands on dark — the brand
    // surface — rather than on a guess at the OS's intent.
    readonly property bool dark: appearance === 2 || (appearance === 0 && Application.styleHints.colorScheme !== 1)

    readonly property string sans: (typeof sansFontFamily !== "undefined") ? sansFontFamily : "sans-serif"
    readonly property string mono: (typeof monoFontFamily !== "undefined") ? monoFontFamily : "monospace"

    // The fixed pixel type sizes otherwise ignore the platform's larger text
    // preference. Kept writable so compact-height tests can exercise that layout.
    property real fontScale: systemFontScale()
    function systemFontScale() {
        var revision = fontRevision;
        if (typeof decoderHost !== "undefined" && decoderHost && decoderHost.usesPlatformFontScaling === true)
            return decoderHost.fontPixelSize(16) / 16;
        return Math.min(1.6, Math.max(1, Application.font.pixelSize / 16));
    }
    // Whether the on-screen keyboard is shown, decided by the host first: a
    // keyboard top it reports (0 or more) is the answer, and a host that
    // reports the keyboard itself (Android, reportsKeyboard) saying none
    // means hidden. Only a host with no word of its own falls back to Qt's
    // input method, @p input in a test: shown with a keyboard of some
    // height, the guard keyboardTop()'s own Qt fallback has always kept
    // (main's rule). Where it overlaps an item is keyboardTop()'s to
    // measure; a window already resized above the keyboard has no overlap.
    function keyboardShown(input) {
        var host = typeof decoderHost !== "undefined" ? decoderHost : null;
        if (host && typeof host.keyboardTop === "number" && host.keyboardTop >= 0)
            return true;
        if (host && host.reportsKeyboard === true)
            return false;
        var method = input || InputMethod;
        return method.visible === true && method.keyboardRectangle.height > 0;
    }
    function keyboardTop(item) {
        var host = typeof decoderHost !== "undefined" ? decoderHost : null;
        if (host && typeof host.keyboardTop === "number" && host.keyboardTop >= 0)
            return Math.min(item.height, item.mapFromItem(null, 0, host.keyboardTop).y);
        var keyboard = InputMethod.keyboardRectangle;
        return InputMethod.visible && keyboard.height > 0 ? Math.min(item.height, item.mapFromItem(null, 0, keyboard.y).y) : item.height;
    }
    readonly property int fontRevision: (typeof decoderHost !== "undefined" && decoderHost && decoderHost.fontRevision !== undefined) ? decoderHost.fontRevision : 0
    function fontSize(pixels) {
        var revision = fontRevision;
        if (typeof decoderHost !== "undefined" && decoderHost && decoderHost.usesPlatformFontScaling === true)
            return decoderHost.fontPixelSize(pixels);
        return pixels * fontScale;
    }
    // @p room: what is drawn around the control, its focus ring, comes into view with it.
    function revealFocus(scroll, content, focus, room = 0) {
        if (!scroll || !content || !focus)
            return;
        var ancestor = focus;
        while (ancestor && ancestor !== content)
            ancestor = ancestor.parent;
        if (ancestor !== content)
            return;
        var target = focus.parent && focus.parent.input === focus ? focus.parent : focus;
        if (target.height > scroll.height)
            target = focus;
        // Inside the Flickable's content, which contentY scrolls: a content
        // column that starts below its top (Home's) would otherwise come up
        // short by that offset. Every other caller's column starts at 0.
        var point = target.mapToItem(scroll.contentItem, 0, 0);
        var next = scroll.contentY;
        if (point.y - room < next)
            next = point.y - room;
        else if (point.y + target.height + room > next + scroll.height)
            next = point.y + target.height + room - scroll.height;
        // A ListView passes its contentItem (issue #718): its content does not
        // start at 0. A header sits at negative y and a prepend moves the start
        // further up, so the bounds are the view's own origin, not 0.
        var start = content === scroll.contentItem ? scroll.originY : 0;
        scroll.contentY = Math.max(start, Math.min(next, start + scroll.contentHeight - scroll.height));
    }
    // Lays out every positioner (Column, Row, Flow, Grid) in @p item's tree
    // now, @p item included, innermost first, so each takes its children's
    // sizes before its parent reads its own. A positioner places its children
    // and takes its size on its next polish, so until then the geometry built
    // on it (a list anchored under a header, a row brought into view) is the
    // last frame's (issue #909).
    function settlePositioners(item) {
        if (!item)
            return;
        var children = item.children;
        for (var i = 0; i < children.length; ++i)
            settlePositioners(children[i]);
        // Only positioners have this signal. A ListView's forceLayout()
        // places its rows, which is the caller's to ask for.
        if (typeof item.positioningComplete === "function")
            item.forceLayout();
    }
    function resetFontScale() {
        fontScale = Qt.binding(function () {
            return systemFontScale();
        });
    }

    // Surfaces
    readonly property color bg: dark ? "#0E1116" : "#F2F4F8"
    readonly property color panel: dark ? "#12161E" : "#FFFFFF"
    readonly property color panelBorder: dark ? "#232B3A" : "#E0E4EE"
    readonly property color divider: dark ? "#1A212E" : "#EEF1F6"
    readonly property color controlBorder: dark ? "#233042" : "#D6DBE6"

    // Text
    readonly property color textPrimary: dark ? "#E6EAF2" : "#10141C"
    readonly property color textSecondary: dark ? "#9AA5BD" : "#5B6478"
    readonly property color textSubdued: dark ? "#9AA5BD" : "#5B6478"
    readonly property color buttonSecondaryText: dark ? "#C6CFE0" : "#38415A"

    // Accents — icon hues, darkened in light mode so they hold contrast on white.
    readonly property color cyan: dark ? "#22DCF5" : "#006B91"
    readonly property color magenta: dark ? "#EC1FDC" : "#B306A6"

    readonly property color alert: dark ? "#FFAC88" : "#9C3600"
    readonly property color alertBorder: Qt.alpha(alert, dark ? 0.55 : 0.45)

    // Derived fills
    readonly property color toggleOnTrack: Qt.alpha(cyan, dark ? 0.25 : 0.22)
    readonly property color toggleOffTrack: dark ? "#233042" : "#D6DBE6"
    readonly property color toggleKnobOff: dark ? "#6B7690" : "#FFFFFF"
    readonly property color chipSelectedFill: Qt.alpha(cyan, dark ? 0.10 : 0.08)
    readonly property color encBorder: Qt.alpha(magenta, dark ? 0.40 : 0.35)
    // The PRIVATE tag's outline: neutral, since a private call is a kind of call, not a warning.
    readonly property color privateBorder: Qt.alpha(textSecondary, dark ? 0.40 : 0.35)

    // The map (issue #800). Tiles are toned from ink to paper so the radios
    // carry the colour; the canvas under them is a step off the screen's bg.
    // The device's own dot is a blue that is neither cyan (selected) nor the
    // marker's neutral foreground.
    readonly property color mapPaper: dark ? "#12161E" : "#F7F8FB"
    readonly property color mapTileInk: dark ? "#6B7690" : "#5B6478"
    readonly property color mapGrid: dark ? "#232B3A" : "#DCE1EA"
    readonly property color mapDevice: dark ? "#6EA8FF" : "#2F5FD0"
    // A map overlay's fill: the panel, nearly opaque, so a chip over a busy
    // tile stays readable without a blur.
    readonly property color mapOverlay: Qt.alpha(panel, dark ? 0.92 : 0.94)

    // Whether the platform asks for no animation (Android's "Remove
    // animations"): the map's camera jumps rather than glides. Writable, like
    // fontScale, so a test can ask for it; resetReducedMotion() follows the
    // platform again.
    property bool reducedMotion: platformReducedMotion()
    function platformReducedMotion() {
        return typeof decoderHost !== "undefined" && !!decoderHost && decoderHost.reducedMotion === true;
    }
    function resetReducedMotion() {
        reducedMotion = Qt.binding(function () {
            return platformReducedMotion();
        });
    }

    // Radii
    readonly property int radiusPanel: 12
    readonly property int radiusButton: 8
    readonly property int radiusChip: 8

    // Spacing
    readonly property int screenPadding: 18
    readonly property int cardPadding: 16
    readonly property int gap: 13
    readonly property int minimumTouchSize: 48
    readonly property int formWidth: 640

    // One call row. Also the slack the call lists allow around the top before
    // they stop treating the reader as parked on the latest call.
    readonly property int rowHeight: 58

    // The label of a pin on Listen's Pinned strip (issue #801): PinButton draws
    // it, and Home measures it to lay the strip out before any pin is made.
    readonly property font pinLabelFont: Qt.font({family: sans, pixelSize: fontSize(13), weight: Font.DemiBold})
}
