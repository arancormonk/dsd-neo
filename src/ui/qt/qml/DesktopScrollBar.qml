// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Templates as T

// The scroll bar of a page or list in a desktop window (Desktop.scrollBar()
// makes it; a phone has none). It shows only while there is something to
// scroll. The keyboard and a screen reader scroll the page itself, so the bar
// is no Tab stop and is left out of the accessibility tree.
T.ScrollBar {
    id: bar

    /** The page or list it scrolls. */
    required property Flickable view
    /** In the margin beside a view whose rows reach its edge, instead of over the view's own margin. */
    property bool beside: false
    /** PlexFlickable.ringRoom: the bar stands beside the content, not beside that room. */
    property int ringRoom: 0

    objectName: "desktopScrollBar"
    readonly property bool upright: orientation === Qt.Vertical
    anchors.top: !beside ? undefined : upright ? view.top : view.bottom
    anchors.bottom: beside && upright ? view.bottom : undefined
    anchors.left: !beside ? undefined : upright ? view.right : view.left
    anchors.right: beside && !upright ? view.right : undefined
    anchors.topMargin: beside && upright ? ringRoom : 0
    anchors.bottomMargin: ringRoom
    anchors.leftMargin: beside && upright ? -ringRoom : 0
    policy: T.ScrollBar.AsNeeded
    hoverEnabled: true
    focusPolicy: Qt.NoFocus
    activeFocusOnTab: false
    enabled: Navigation.allows(view)
    visible: view.visible && size > 0 && size < 1.0
    // Never too small to take hold of on a long list.
    minimumSize: Math.min(1.0, 36 / Math.max(1, upright ? height : width))
    implicitWidth: 12
    implicitHeight: 12
    padding: 3
    Accessible.ignored: true
    /**
     * The hand on the bar moved it. `position` also changes as the content does, but then the share of it in view, which
     * the view knows first, is no longer the bar's `size`. No pointer handler here: one would end the bar's own hold on
     * the mouse, and the page would take the next drag of it for a drag of the page.
     */
    signal thumbMoved
    onPositionChanged: {
        var share = upright ? view.visibleArea.heightRatio : view.visibleArea.widthRatio;
        if (pressed && Math.abs(share - size) < 1e-9)
            thumbMoved();
    }
    // A drag of the bar is the user's own scroll, as a drag of the page is.
    onPressedChanged: {
        if (!pressed)
            return;
        view.cancelFlick(); // a scroll still running out would go on under the hand
        view.movementStarted();
    }

    // The wheel over a bar beside its view: the view's, as it is over a bar that lies on it, not of what is under the bar.
    function turn(dx, dy) {
        var by = upright ? dy : Math.abs(dx) > Math.abs(dy) ? dx : dy;
        if (by === 0)
            return;
        view.cancelFlick();
        view.movementStarted();
        if (upright)
            view.contentY = Math.max(view.originY, Math.min(view.contentY - by, view.originY + view.contentHeight - view.height));
        else
            view.contentX = Math.max(view.originX, Math.min(view.contentX - by, view.originX + view.contentWidth - view.width));
    }
    MouseArea {
        anchors.fill: parent
        enabled: bar.beside
        acceptedButtons: Qt.NoButton // the bar's own
        onWheel: function (wheel) {
            // A touchpad's gesture that tells pixels alone is passed on: once its first event is taken, Qt keeps the rest from
            // everyone. What acts on angles, as the map does, makes nothing of it.
            wheel.accepted = wheel.angleDelta.x !== 0 || wheel.angleDelta.y !== 0;
            // A notch goes as far as it does on the page: the system's lines, of 24 pixels each.
            var notch = Application.styleHints.wheelScrollLines * 24 / 120;
            var pixels = wheel.pixelDelta.x !== 0 || wheel.pixelDelta.y !== 0;
            bar.turn(pixels ? wheel.pixelDelta.x : wheel.angleDelta.x * notch, pixels ? wheel.pixelDelta.y : wheel.angleDelta.y * notch);
        }
    }

    contentItem: Rectangle {
        implicitWidth: 6
        implicitHeight: 6
        radius: 3
        color: bar.pressed ? Theme.cyan : Qt.alpha(Theme.textSecondary, bar.hovered ? 0.9 : 0.6)
    }
}
