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

    objectName: "desktopScrollBar"
    readonly property bool upright: orientation === Qt.Vertical
    anchors.top: !beside ? undefined : upright ? view.top : view.bottom
    anchors.bottom: beside && upright ? view.bottom : undefined
    anchors.left: !beside ? undefined : upright ? view.right : view.left
    anchors.right: beside && !upright ? view.right : undefined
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
    /** The hand on the bar moved: the view goes where it says. (`position` also changes as the content does.) */
    signal thumbMoved
    PointHandler {
        onTranslationChanged: {
            if (active)
                bar.thumbMoved();
        }
    }
    // A drag of the bar is the user's own scroll, as a drag of the page is.
    onPressedChanged: {
        if (pressed)
            view.movementStarted();
    }

    contentItem: Rectangle {
        implicitWidth: 6
        implicitHeight: 6
        radius: 3
        color: bar.pressed ? Theme.cyan : Qt.alpha(Theme.textSecondary, bar.hovered ? 0.9 : 0.6)
    }
}
