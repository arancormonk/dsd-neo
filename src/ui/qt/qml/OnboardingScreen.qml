// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// First run: from install to listening in three numbered steps, with the dongle's
// live status at the bottom. Everything routes through two exits — "Get started"
// and the network-source escape hatch.
Item {
    id: screen

    signal getStarted
    signal networkSource

    // B6: where the host brokers USB access the card names the receiver it
    // reports (RTL-SDR or Airspy) through the shared status. A desktop opens its
    // receiver itself when a session starts, so the card says what can be used
    // and claims nothing about what is plugged in.
    readonly property bool brokered: !!decoderHost && decoderHost.localDeviceBrokered === true

    readonly property bool usbKinds: Desktop.opens("usb") || Desktop.opens("airspy")
    readonly property string receiverHeadline: usbKinds ? qsTr("Plug in your receiver") : Desktop.hasReceiver ? qsTr("Use a receiver on the network") : qsTr("Use network audio or a file")
    readonly property string receiverDetail: {
        if (Desktop.opens("usb") && Desktop.opens("airspy"))
            return qsTr("An RTL-SDR, or an Airspy R2 or Mini. No receiver? Use one on the network, or replay a file.");
        if (Desktop.opens("usb"))
            return qsTr("An RTL-SDR. No receiver? Use one on the network, or replay a file.");
        if (Desktop.opens("airspy"))
            return qsTr("An Airspy R2 or Mini. No receiver? Use one on the network, or replay a file.");
        return Desktop.hasReceiver ? qsTr("This version of DSD-neo was built without USB receivers.") : Desktop.noReceiverText;
    }
    readonly property string sourceStep: usbKinds ? qsTr("Connect USB, use a network source, or replay a file") : qsTr("Use a network source, or replay a file")

    // Tab onto a control below the window's edge brings it into view.
    function revealFocus() {
        var window = screen.Window.window;
        if (window)
            Theme.revealFocus(body, body.contentItem, window.activeFocusItem);
    }
    Connections {
        target: Desktop.on ? screen.Window.window : null
        function onActiveFocusItemChanged() {
            if (screen.visible)
                Qt.callLater(screen.revealFocus);
        }
    }

    DeviceStatus {
        id: deviceStatus
        host: decoderHost
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    // WP-D5: long diagnostics remain reachable on short screens.
    PlexFlickable {
        id: body
        objectName: "dongleScrollBody"
        anchors.fill: parent
        clip: true
        contentHeight: bottomBlock.y + bottomBlock.height + 22

        Column {
            id: topBlock
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: Theme.screenPadding
            anchors.leftMargin: Desktop.sideMargin(screen.width)
            anchors.rightMargin: Desktop.sideMargin(screen.width)
            anchors.topMargin: 64
            spacing: 24

            LogoMark {}

            Text {
                id: heroTitle
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: heroTitle.Accessible.focusable
                Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                Accessible.name: !navigationAllowed || !visible ? "" : text
                Accessible.focusable: navigationAllowed && visible
                readonly property bool navigationAllowed: Navigation.allows(screen)
                Accessible.ignored: !navigationAllowed || !visible
                width: parent.width
                text: qsTr("Hear your local airwaves")
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(30)
                font.weight: Font.Bold
                font.letterSpacing: -0.3
                color: Theme.textPrimary
                wrapMode: Text.Wrap
            }

            Text {
                id: heroLead
                objectName: "onboardingLead"
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: heroLead.Accessible.focusable
                Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                Accessible.name: !navigationAllowed || !visible ? "" : text
                Accessible.focusable: navigationAllowed && visible
                readonly property bool navigationAllowed: Navigation.allows(screen)
                Accessible.ignored: !navigationAllowed || !visible
                width: parent.width
                text: Desktop.text(qsTr("Police, fire, EMS and ham digital radio — decoded live on your phone."), qsTr("Police, fire, EMS and ham digital radio — decoded live on your computer."))
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(15)
                color: Theme.textSecondary
                wrapMode: Text.Wrap
            }

            Column {
                width: parent.width
                spacing: 16

                Repeater {
                    model: [screen.sourceStep, qsTr("Pick a system near you"), qsTr("Listen")]

                    Row {
                        width: parent.width
                        required property int index
                        required property var modelData

                        spacing: 14

                        Rectangle {
                            width: 26
                            height: 26
                            radius: 13
                            color: "transparent"
                            border.width: 1
                            border.color: Theme.controlBorder
                            anchors.verticalCenter: parent.verticalCenter

                            Text {
                                id: stepOneTitle
                                // Issue #902: its reach for the keyboard (PressGate).
                                readonly property bool inReach: stepOneTitle.Accessible.focusable
                                Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                                Accessible.name: !navigationAllowed || !visible ? "" : text
                                Accessible.focusable: navigationAllowed && visible
                                readonly property bool navigationAllowed: Navigation.allows(screen)
                                Accessible.ignored: !navigationAllowed || !visible
                                anchors.centerIn: parent
                                text: index + 1
                                font.family: Theme.mono
                                font.pixelSize: Theme.fontSize(12)
                                color: Theme.cyan
                            }
                        }

                        Text {
                            id: stepOneBody
                            // Issue #902: its reach for the keyboard (PressGate).
                            readonly property bool inReach: stepOneBody.Accessible.focusable
                            Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                            Accessible.name: !navigationAllowed || !visible ? "" : text
                            Accessible.focusable: navigationAllowed && visible
                            readonly property bool navigationAllowed: Navigation.allows(screen)
                            Accessible.ignored: !navigationAllowed || !visible
                            width: parent.width - 40
                            wrapMode: Text.Wrap
                            text: modelData
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(15)
                            color: Theme.textPrimary
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }
                }
            }
        }

        Column {
            id: bottomBlock
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: Theme.screenPadding
            anchors.leftMargin: Desktop.sideMargin(screen.width)
            anchors.rightMargin: Desktop.sideMargin(screen.width)
            y: Math.max(topBlock.y + topBlock.height + 32, body.height - height - 22)
            spacing: 14

            UiPanel {
                width: parent.width
                height: dongleDetails.implicitHeight + 2 * Theme.cardPadding
                Column {
                    id: dongleDetails
                    x: Theme.cardPadding
                    y: Theme.cardPadding
                    width: parent.width - 2 * Theme.cardPadding
                    spacing: 12
                    Text {
                        id: stepTwoTitle
                        // Issue #902: its reach for the keyboard (PressGate).
                        readonly property bool inReach: stepTwoTitle.Accessible.focusable
                        Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                        Accessible.name: !navigationAllowed || !visible ? "" : text
                        Accessible.focusable: navigationAllowed && visible
                        readonly property bool navigationAllowed: Navigation.allows(screen)
                        Accessible.ignored: !navigationAllowed || !visible
                        objectName: "dongleStatusTitle"
                        width: parent.width
                        text: screen.brokered ? deviceStatus.headline : screen.receiverHeadline
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(15)
                        font.weight: Font.DemiBold
                        color: Theme.textPrimary
                    }
                    Text {
                        id: stepTwoBody
                        // Issue #902: its reach for the keyboard (PressGate).
                        readonly property bool inReach: stepTwoBody.Accessible.focusable
                        Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                        Accessible.name: !navigationAllowed || !visible ? "" : text
                        Accessible.focusable: navigationAllowed && visible
                        readonly property bool navigationAllowed: Navigation.allows(screen)
                        Accessible.ignored: !navigationAllowed || !visible
                        objectName: "dongleStatusText"
                        width: parent.width
                        text: screen.brokered ? deviceStatus.detailText : screen.receiverDetail
                        // Can name the USB device as it names itself.
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(14)
                        color: Theme.textSecondary
                    }
                    OutlineButton {
                        objectName: "dongleRetry"
                        visible: screen.brokered && deviceStatus.actionText.length > 0
                        width: Math.max(110, implicitWidth)
                        text: deviceStatus.actionText
                        enabled: deviceStatus.canAct
                        onClicked: decoderHost.requestLocalDeviceAccess()
                    }
                }
            }

            Text {
                id: closingNote
                objectName: "onboardingHubNote"
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: closingNote.Accessible.focusable
                Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                Accessible.name: !navigationAllowed || !visible ? "" : text
                Accessible.focusable: navigationAllowed && visible
                readonly property bool navigationAllowed: Navigation.allows(screen)
                Accessible.ignored: !navigationAllowed || !visible
                visible: !Desktop.on
                width: parent.width
                text: qsTr("Long sessions? A powered OTG hub keeps the dongle fed and your battery out of it.")
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(12)
                color: Theme.textSubdued
                wrapMode: Text.Wrap
            }

            GradientButton {
                width: parent.width
                text: qsTr("Get started")
                onClicked: screen.getStarted()
            }

            OutlineButton {
                objectName: "onboardingNetworkSource"
                width: parent.width
                text: qsTr("Use a network source or file")
                onClicked: screen.networkSource()
            }
        }
    }
}
