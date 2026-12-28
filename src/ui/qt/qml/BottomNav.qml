// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// Three-tab bottom navigation. The glyphs are drawn geometry — bars for Listen
// (the logo mark's shape), lines for History, a slider pair for Settings — so no
// icon font travels with the app.
Rectangle {
    id: nav

    property int currentIndex: 0
    property bool vertical: false
    signal selected(int index)
    /** Go to tab @a index, unless something covers the tabs. */
    function choose(index) {
        if (!Navigation.allows(nav) || !nav.visible)
            return;
        // Issue #718: leaving a screen finishes the word being typed
        // there, and its field's editing, first.
        Navigation.commitComposing(true);
        nav.selected(index);
    }

    height: vertical && parent ? parent.height : Math.max(62, Theme.fontSize(11) + 46)
    color: Theme.dark ? Theme.bg : Theme.panel

    Rectangle {
        anchors.top: parent.top
        width: parent.width
        height: 1
        color: Theme.divider
    }

    Item {
        anchors.fill: parent

        Repeater {
            model: [qsTr("Listen"), qsTr("History"), qsTr("Settings")]

            Item {
                id: navTab
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: Navigation.allows(navTab) && navTab.visible
                required property int index
                required property var modelData

                x: nav.vertical ? 0 : index * nav.width / 3
                y: nav.vertical ? index * Math.max(84, Theme.fontSize(11) + 56) + 12 : 0
                width: nav.vertical ? nav.width : nav.width / 3
                height: nav.vertical ? Math.max(84, Theme.fontSize(11) + 56) : nav.height

                // Held while it has the focus (see OutlineButton).
                activeFocusOnTab: (Navigation.allows(nav) && visible && enabled) || activeFocus
                // Issue #646: a radio button, checked while its screen shows.
                // Qt 6.11.3's Android bridge has no tab role and drops
                // `selected`, so as a page tab TalkBack read the name alone; it
                // passes checkable and checked on ("checked, Listen, radio
                // button"). `selected` stays for platforms that read it.
                Accessible.role: Accessible.RadioButton
                Accessible.name: !navigationAllowed || !visible ? "" : modelData
                Accessible.focusable: navigationAllowed && visible
                Accessible.checkable: true
                Accessible.checked: active
                Accessible.selected: active
                readonly property bool navigationAllowed: Navigation.allows(nav)
                Accessible.ignored: !navigationAllowed || !visible
                Accessible.onPressAction: choose()
                function choose() {
                    if (enabled)
                        nav.choose(index);
                }
                Keys.onPressed: function (event) {
                    if (Navigation.activationPress(event, Window.activeFocusItem))
                        choose();
                }
                Keys.onReleased: function (event) {
                    Navigation.activationRelease(event);
                }
                FocusFrame {}
                readonly property bool active: nav.currentIndex === index
                readonly property color tone: active ? Theme.cyan : Theme.textSubdued

                Column {
                    anchors.centerIn: parent
                    spacing: 6

                    Item {
                        width: 20
                        height: 14
                        anchors.horizontalCenter: parent.horizontalCenter

                        // Listen: three bars of the logo mark.
                        Row {
                            visible: index === 0
                            anchors.centerIn: parent
                            spacing: 3

                            Rectangle {
                                width: 3
                                height: 8
                                radius: 1.5
                                color: tone
                                anchors.bottom: parent.bottom
                            }
                            Rectangle {
                                width: 3
                                height: 14
                                radius: 1.5
                                color: tone
                                anchors.bottom: parent.bottom
                            }
                            Rectangle {
                                width: 3
                                height: 11
                                radius: 1.5
                                color: tone
                                anchors.bottom: parent.bottom
                            }
                        }

                        // History: three list lines.
                        Column {
                            visible: index === 1
                            anchors.centerIn: parent
                            spacing: 3

                            Rectangle {
                                width: 16
                                height: 2
                                radius: 1
                                color: tone
                            }
                            Rectangle {
                                width: 16
                                height: 2
                                radius: 1
                                color: tone
                            }
                            Rectangle {
                                width: 16
                                height: 2
                                radius: 1
                                color: tone
                            }
                        }

                        // Settings: two slider tracks with offset thumbs.
                        Column {
                            visible: index === 2
                            anchors.centerIn: parent
                            spacing: 5

                            Item {
                                width: 16
                                height: 4

                                Rectangle {
                                    width: 16
                                    height: 2
                                    radius: 1
                                    color: tone
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Rectangle {
                                    width: 4
                                    height: 4
                                    radius: 2
                                    color: tone
                                    x: 10
                                }
                            }

                            Item {
                                width: 16
                                height: 4

                                Rectangle {
                                    width: 16
                                    height: 2
                                    radius: 1
                                    color: tone
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Rectangle {
                                    width: 4
                                    height: 4
                                    radius: 2
                                    color: tone
                                    x: 2
                                }
                            }
                        }
                    }

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: modelData
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(11)
                        font.weight: active ? Font.DemiBold : Font.Normal
                        color: tone
                    }
                }

                GatedTapHandler {
                    onAllowedTap: choose()
                }
            }
        }
    }
}
