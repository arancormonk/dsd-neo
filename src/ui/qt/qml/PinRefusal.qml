// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// Why a pin could not be saved into the lists that the programs share, where
// it was asked for. Gone with the next one that is saved, or when its page is
// left.
ReadableText {
    id: line
    objectName: "pinRefusal"
    property string said: ""
    property string announced: ""
    property int announcements: 0
    visible: said.length > 0
    onVisibleChanged: {
        if (!visible)
            said = "";
    }
    text: said.length > 0 ? qsTr("Pinned: %1").arg(said) : ""
    textFormat: Text.PlainText
    wrapMode: Text.Wrap
    font.family: Theme.sans
    font.pixelSize: Theme.fontSize(13)
    color: Theme.alert
    Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage

    function say(text) {
        if (!line.parent.visible)
            return;
        line.said = text;
        Navigation.announce(line, line, line.text);
    }
    Connections {
        target: listenPins instanceof QtObject ? listenPins : null
        ignoreUnknownSignals: true
        function onPinRefused(text) {
            line.say(text);
        }
    }
    Connections {
        target: prefs instanceof QtObject ? prefs : null
        function onSettingRefused(name, text) {
            if (name === "listen/pinned")
                line.say(text);
        }
        function onSettingSaved(name) {
            if (name === "listen/pinned")
                line.said = "";
        }
    }
}
