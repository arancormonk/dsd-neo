// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Window
import "ReceiverText.js" as ReceiverText
import "Util.js" as Util

// Two answers stand between someone and a live band: what the radio is, and
// where to point it first. Everything else about exploring is decided on the
// spectrum itself, so this screen asks only those two and gets out of the way.
//
// It is not the add-system wizard with steps removed: there is nothing to name,
// nothing to decode-select (exploring listens for anything), and nothing saved
// at the end. A session that finds something worth keeping goes to the wizard
// afterwards, with the answer already filled in.
Item {
    id: screen

    objectName: "exploreSetupScreen"

    signal closed
    signal start(string sourceType, string host, int port, string freqMhz)

    property string sourceType: "usb"
    onSourceTypeChanged: Navigation.clearInput(screen.Window.window)
    property alias hostText: hostField.text
    property alias portText: portField.text
    property alias freqText: freqField.text

    property string originalDraft: ""
    function revealFocus() {
        var window = screen.Window.window;
        if (window)
            Theme.revealFocus(sourceScroll, content, window.activeFocusItem);
    }
    Connections {
        target: screen.Window.window
        function onActiveFocusItemChanged() {
            if (screen.visible)
                Qt.callLater(screen.revealFocus);
        }
    }
    function draftValue() {
        return JSON.stringify([sourceType, hostText, portText, freqText]);
    }
    function requestClose() {
        if (originalDraft.length && draftValue() !== originalDraft)
            discard.ask(function () {
                screen.closed();
            });
        else
            closed();
    }
    DiscardDialog {
        id: discard
    }
    // Issue #924: while an app receiver is set, Explore starts on it, so the
    // screen names it in place of the radio choice and asks for no host.
    readonly property var appReceiver: prefs.appReceiver || ({})
    readonly property bool appReceiverSet: ReceiverText.isSet(appReceiver)
    readonly property bool needsHost: sourceType === "rtltcp" && !appReceiverSet

    /** Fill the fields from what the last explore used, or from sane firsts. */
    function reset(prefSource, prefHost, prefPort, prefFreqMhz) {
        screen.sourceType = Desktop.firstKind(prefSource === "airspy" ? "airspy" : (prefSource === "rtltcp") ? "rtltcp" : "usb");
        hostField.text = prefHost && prefHost.length > 0 ? prefHost : "192.168.1.10";
        portField.text = String(prefPort > 0 ? prefPort : 1234);
        // 800 MHz is where most of the traffic this app decodes lives, so an
        // unconfigured first run opens on something rather than on dead air.
        freqField.text = prefFreqMhz && prefFreqMhz.length > 0 ? prefFreqMhz : "855.0000";
        originalDraft = draftValue();
        said = "";
    }
    // Why nothing was started, until the form is changed.
    property string said: ""
    // The last one read out and how many have been, for tests.
    property string announced: ""
    property int announcements: 0
    function say(text) {
        said = text;
        Navigation.announce(screen, null, text);
    }
    readonly property string draftNow: draftValue()
    onDraftNowChanged: said = ""

    function ready() {
        if (!Desktop.hasReceiver)
            return false;
        // The start's own endpoint rule (A-B1), as the wizard and Signal search apply it.
        if (needsHost && sessionArgs.endpointError(hostText, portText).length > 0)
            return false;
        return sessionArgs.freqValid(freqText);
    }

    function submit() {
        if (!ready())
            return;
        screen.start(screen.sourceType, screen.needsHost ? screen.hostText : "", screen.needsHost ? parseInt(screen.portText, 10) : 0, screen.freqText.trim());
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    Item {
        id: header

        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        height: 46

        IconButton {
            id: back
            icon: "back"
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            objectName: "exploreSetupBack"
            onClicked: screen.requestClose()
        }

        ReadableText {
            heading: true
            anchors.left: back.right
            anchors.leftMargin: 14
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("Explore")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(22)
            font.weight: Font.Bold
            font.letterSpacing: -0.22
            color: Theme.textPrimary
        }
    }

    ReadableText {
        id: saidText
        objectName: "exploreSetupSaid"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: startButton.top
        anchors.leftMargin: Desktop.sideMargin(screen.width)
        anchors.rightMargin: Desktop.sideMargin(screen.width)
        anchors.bottomMargin: 14
        visible: screen.said.length > 0
        text: screen.said
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.alert
        Accessible.role: Accessible.AlertMessage
    }

    PlexFlickable {
        id: sourceScroll
        onHeightChanged: Qt.callLater(screen.revealFocus)
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: saidText.visible ? saidText.top : startButton.top
        anchors.topMargin: 14
        anchors.bottomMargin: 14
        contentHeight: content.height
        clip: true

        Column {
            id: content

            x: (parent.width - width) / 2
            width: Math.min(Theme.formWidth, parent.width - 2 * Theme.screenPadding)
            spacing: Theme.gap

            ReadableText {
                width: parent.width
                // No question while the app receiver answers it.
                text: screen.appReceiverSet ? qsTr("Radio") : qsTr("Which radio?")
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(15)
                font.weight: Font.DemiBold
                color: Theme.textPrimary
            }

            // Only the two tuner sources appear. A UDP or TCP audio feed and a
            // file have no front end to point anywhere, so offering them here
            // would be offering a session where every control on the next screen
            // is dead.
            ReadableText {
                objectName: "exploreReceiverLine"
                width: parent.width
                visible: screen.appReceiverSet
                text: ReceiverText.startsLine(screen.appReceiver)
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
                color: Theme.textSecondary
                wrapMode: Text.Wrap
            }

            ReadableText {
                objectName: "exploreNoReceiver"
                width: parent.width
                visible: !Desktop.hasReceiver
                text: Desktop.noReceiverText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
                color: Theme.alert
            }

            Flow {
                width: parent.width
                visible: !screen.appReceiverSet
                spacing: 10

                Repeater {
                    model: [
                        {
                            label: qsTr("USB dongle"),
                            key: "usb"
                        },
                        { label: qsTr("Airspy"), key: "airspy" },
                        {
                            label: qsTr("RTL-TCP"),
                            key: "rtltcp"
                        }
                    ]

                    DecodeChip {
                        required property var modelData

                        objectName: "exploreSource_" + modelData.key
                        visible: Desktop.opens(modelData.key)
                        text: modelData.label
                        selected: screen.sourceType === modelData.key
                        onClicked: screen.sourceType = modelData.key
                    }
                }
            }

            Column {
                width: parent.width
                visible: screen.needsHost
                spacing: 10

                PlexTextField {
                    id: hostField
                    label: qsTr("Host")
                    nextField: portField
                    error: sessionArgs.endpointError(text, "1")

                    width: parent.width
                    mono: true
                    text: "192.168.1.10"
                    inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoAutoUppercase
                }

                PlexTextField {
                    id: portField
                    label: qsTr("Port")
                    error: sessionArgs.endpointError("localhost", text)

                    width: parent.width
                    mono: true
                    text: "1234"
                    inputMethodHints: Qt.ImhDigitsOnly
                    input.validator: IntValidator {
                        bottom: 1
                        top: 65535
                    }
                }
            }

            ReadableText {
                width: parent.width
                text: qsTr("Start where?")
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(15)
                font.weight: Font.DemiBold
                color: Theme.textPrimary
            }

            UiPanel {
                width: parent.width
                height: freqColumn.height + 2 * Theme.cardPadding

                Column {
                    id: freqColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Theme.cardPadding
                    spacing: 8

                    FrequencyField {
                        id: freqField

                        width: parent.width
                        fieldObjectName: "exploreStartFrequency"
                        text: "855.0000"
                    }

                    // For anyone who does not know a local frequency, this is the
                    // whole answer to "where do I even begin".
                    Flow {
                        width: parent.width
                        spacing: 8

                        Repeater {
                            model: Util.BANDS

                            FilterPill {
                                required property var modelData

                                objectName: "exploreBand_" + modelData.label
                                text: modelData.label
                                // The caret means "this opens a menu" on the history
                                // screen; these jump straight to a frequency.
                                caret: false
                                active: {
                                    var hz = parseFloat(screen.freqText) * 1.0e6;
                                    return !isNaN(hz) && hz >= modelData.low && hz < modelData.high;
                                }
                                onClicked: freqField.text = Util.mhzValueText(modelData.start)
                            }
                        }
                    }

                    ReadableText {
                        width: parent.width
                        text: qsTr("Anywhere is fine — you can move around once the band is on screen.")
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }
                }
            }
        }
    }

    GradientButton {
        id: startButton

        objectName: "exploreStartButton"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: Theme.screenPadding
        anchors.leftMargin: Desktop.sideMargin(screen.width)
        anchors.rightMargin: Desktop.sideMargin(screen.width)
        anchors.bottomMargin: Math.max(22, screen.height - Theme.keyboardTop(screen) + 8)
        text: qsTr("Start exploring")
        inputValid: screen.ready()
        onClicked: screen.submit()
    }
}
