// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Templates as T
import QtQuick.Window

Item {
    id: screen
    signal closed

    Keys.onEscapePressed: Navigation.back(screen.Window.window)
    Keys.onBackPressed: Navigation.back(screen.Window.window)
    // The layer clears input during activation; take focus after its bindings settle.
    onVisibleChanged: if (visible) Qt.callLater(function () {
        if (screen.visible && Navigation.allows(screen))
            screen.forceActiveFocus();
    })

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
            objectName: "diagnosticsBack"
            icon: "back"
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            onClicked: screen.closed()
        }

        ReadableText {
            heading: true
            anchors.left: back.right
            anchors.leftMargin: 14
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("Diagnostics")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(22)
            font.weight: Font.Bold
            font.letterSpacing: -0.22
            color: Theme.textPrimary
            elide: Text.ElideRight
        }
    }

    Column {
        id: controls
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        spacing: Theme.gap

        ReadableText {
            width: parent.width
            text: Desktop.text(qsTr("Current-process decoder and host diagnostics plus a bounded redacted persistent tail from previous runs, including how Android says recent app processes ended. No crash stacks."), qsTr("Current-process decoder and host diagnostics plus a bounded redacted persistent tail from previous runs. No crash stacks."))
            wrapMode: Text.Wrap
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
            color: Theme.textPrimary
        }

        Flow {
            width: parent.width
            spacing: Theme.gap

            OutlineButton {
                objectName: "diagnosticsPause"
                text: diagnosticsLog.paused ? qsTr("Resume (%1)").arg(diagnosticsLog.pendingCount) : qsTr("Pause")
                onClicked: diagnosticsLog.paused = !diagnosticsLog.paused
            }
            OutlineButton {
                objectName: "diagnosticsCopy"
                text: qsTr("Copy")
                onClicked: diagnosticsLog.copyAll()
            }
            OutlineButton {
                objectName: "diagnosticsClear"
                text: qsTr("Clear")
                onClicked: clearConfirm.open()
            }
            OutlineButton {
                objectName: "diagnosticsShare"
                visible: decoderHost.shareSupported
                text: qsTr("Share diagnostics")
                onClicked: decoderHost.shareDiagnostics(diagnosticsLog.allText(), qsTr("DSD-neo diagnostics"))
            }
        }
    }

    ListView {
        id: list
        T.ScrollBar.vertical: Desktop.scrollBar(list, true)
        anchors.top: controls.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: Theme.screenPadding
        clip: true
        model: diagnosticsLog
        // Each line is read once Pause holds the log (issue #782). While it
        // streams, every refresh rebuilds the rows, and a row that a screen
        // reader is told about costs the main thread each time; Copy and Share
        // hand over the whole log either way.
        delegate: ReadableText {
            required property string line
            width: list.width
            text: line
            // Issue #902: the pause in the one predicate, so a row is no stop
            // and offers no SetFocus while the log streams, as it is nameless
            // and out of the tree.
            reachable: navigationAllowed && visible && diagnosticsLog.paused
            textFormat: Text.PlainText
            wrapMode: Text.WrapAnywhere
            color: Theme.textPrimary
            font.family: Theme.mono
            font.pixelSize: Theme.fontSize(12)
        }
    }

    ConfirmDialog {
        id: clearConfirm
        objectName: "diagnosticsClearConfirm"
        title: qsTr("Clear diagnostics?")
        message: qsTr("The current log, the host and session records, and the saved previous-run records are removed.")
        confirmText: qsTr("Clear log")
        destructive: true
        onConfirmed: diagnosticsLog.clear()
    }
}
