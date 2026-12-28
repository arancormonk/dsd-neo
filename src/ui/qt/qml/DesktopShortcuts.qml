// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Window

// The desktop window's shortcuts for the tabs and full screen (Main makes it
// through Desktop.shortcutsFor(); a phone has none). Desktop.shortcuts lists
// them for Settings. Each does what a control on screen does, one time a press,
// and none while a file dialog is open: Qt draws some of those in this window.
Item {
    id: keys

    /** The app's window. */
    required property Window app
    /** Its tabs, a BottomNav. */
    required property var tabs
    // What the window goes back to: maximized, if that is how it was.
    property bool fromMaximized: false
    readonly property bool free: Desktop.openDialogs === 0

    function toggleFullScreen() {
        if (app.visibility !== Window.FullScreen) {
            fromMaximized = app.visibility === Window.Maximized;
            app.showFullScreen();
        } else if (fromMaximized) {
            app.showMaximized();
        } else {
            app.showNormal();
        }
    }

    Shortcut {
        sequences: ["Ctrl+1"]
        enabled: keys.free
        autoRepeat: false
        onActivated: keys.tabs.choose(0)
    }
    Shortcut {
        sequences: ["Ctrl+2"]
        enabled: keys.free
        autoRepeat: false
        onActivated: keys.tabs.choose(1)
    }
    Shortcut {
        sequences: ["Ctrl+3", "Ctrl+,"]
        enabled: keys.free
        autoRepeat: false
        onActivated: keys.tabs.choose(2)
    }
    Shortcut {
        sequences: [Desktop.mac ? StandardKey.FullScreen : "F11"]
        enabled: keys.free
        autoRepeat: false
        onActivated: keys.toggleFullScreen()
    }
}
