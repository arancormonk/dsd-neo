// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import "Util.js" as Util

ModalSheet {
    id: sheet
    objectName: "siteSheet"
    panelObjectName: "siteSheetPanel"
    spacing: 14

    signal networkRequested
    // Discussion #900 F3: the Tier III Channels sheet, which Monitor owns.
    signal channelsRequested

    function hex(value, width) {
        return Number(value).toString(16).toUpperCase().padStart(width, "0");
    }
    // Close when a session boundary clears its identity.
    readonly property bool hasSite: metrics.siteLine.length > 0
    onHasSiteChanged: {
        if (!hasSite)
            visible = false;
    }

    // DMR RAS (Restricted Access to System): its control and data fail the
    // standard CRC, which Relaxed CRC accepts. The sheet turns Relaxed CRC on
    // through the command and preference Settings uses, and waits for the
    // session's snapshot to confirm it.
    readonly property bool rasShown: metrics.siteProtocol === "DMR" && metrics.dmrRasDetected === true
    readonly property bool relaxedCrcConfigured: metrics.relaxedCrcConfigured === true
    // Offered while the configured value is off, a scan row's own --strict-crc
    // on air included: turning it on still covers the channels after this one.
    readonly property bool offerRelaxedCrc: rasShown && metrics.dmrRasNeedsRelaxed === true && !relaxedCrcConfigured
    // Configured on, but the scan row on air keeps strict CRC for its channel.
    readonly property bool rowKeepsStrict: metrics.dmrRasNeedsRelaxed === true && metrics.relaxedCrcRowOverride === true && relaxedCrcConfigured
    readonly property bool sessionRunning: decoderHost.sessionState === 2
    property bool relaxedCrcPending: false
    property string relaxedCrcError: ""
    // Lists that the programs share: why Relaxed CRC was not saved for later
    // sessions. What the running one answers does not take it back: a save
    // does, and closing the sheet.
    property string relaxedCrcNotSaved: ""
    // The last one read out and how many have been, for tests.
    property string announced: ""
    property int announcements: 0
    Connections {
        target: prefs instanceof QtObject ? prefs : null
        function onSettingSaved(name) {
            if (name === "decode/relaxedCrc")
                sheet.relaxedCrcNotSaved = "";
        }
    }
    onRelaxedCrcConfiguredChanged: {
        if (relaxedCrcConfigured) {
            relaxedCrcPending = false;
            relaxedCrcAckTimer.stop();
        }
    }
    onRasShownChanged: relaxedCrcError = ""
    // Nothing left to turn on (the carrier's RAS bursts all verify, or Relaxed CRC is on): a retry message or a pending
    // acknowledgement from an earlier request no longer applies.
    onOfferRelaxedCrcChanged: {
        if (!offerRelaxedCrc)
            resetRelaxedCrc();
    }
    // A request belongs to the session and the sheet it was made in.
    onVisibleChanged: {
        resetRelaxedCrc();
        relaxedCrcNotSaved = "";
    }
    onSessionRunningChanged: resetRelaxedCrc()

    function resetRelaxedCrc() {
        relaxedCrcPending = false;
        relaxedCrcAckTimer.stop();
        relaxedCrcError = "";
    }

    function turnOnRelaxedCrc() {
        if (relaxedCrcPending)
            return;
        relaxedCrcError = "";
        if (!commands.setRelaxedCrc(true)) {
            relaxedCrcError = qsTr("Could not change the running decoder's setting. Try again.");
            return;
        }
        prefs.relaxedCrc = true;
        if (prefs.relaxedCrc !== true && prefs instanceof QtObject)
            relaxedCrcNotSaved = prefs.lastSave().text || "";
        if (relaxedCrcNotSaved.length)
            Navigation.announce(sheet, relaxedCrcNotSavedText, relaxedCrcNotSaved);
        // The button disables while the session confirms, then goes: a keyboard
        // user's place moves to Close first.
        if (relaxedCrcButton.activeFocus)
            siteCloseButton.forceActiveFocus(Qt.TabFocusReason);
        relaxedCrcPending = !relaxedCrcConfigured;
        if (relaxedCrcPending)
            relaxedCrcAckTimer.restart();
    }

    Timer {
        id: relaxedCrcAckTimer
        interval: 5000
        onTriggered: {
            sheet.relaxedCrcPending = false;
            sheet.relaxedCrcError = qsTr("The decoder has not confirmed the change. Try again.");
        }
    }

    // Names the protocol, which a mixed scan changes on every hop: read at the
    // readings' pace (issue #782); the field groups below are the content.
    LiveText {
        heading: true
        objectName: "siteHeading"
        width: parent.width
        text: qsTr("Site identity") + " · " + metrics.siteProtocol
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(20)
        color: Theme.textPrimary
    }
    ReadableText {
        objectName: "siteRetained"
        width: parent.width
        visible: !metrics.siteConfirmed
        text: qsTr("Retained identity · no current sync")
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSubdued
    }
    // Closed, the rows stay unbuilt (issue #782): the fields follow readings
    // that move with every scan hop, and each rebuild creates and destroys
    // rows an accessibility client is told about. Opening fills them as they
    // are.
    component FieldGrid: Grid {
        id: fieldGrid
        // Issue #902: its reach for the keyboard (PressGate).
        readonly property bool inReach: fieldGrid.Accessible.focusable
        objectName: "siteFields"
        property var fields: []
        property bool live: true
        width: parent.width
        columns: 1
        spacing: 10
        // One item for a screen reader (issue #782): every shown field, label
        // and value, read where it is reached. The rows themselves are rebuilt
        // with each change and stay plain, so a rebuild tells it nothing, and
        // the name is taken once the rebuild is over (SpeechPacer), not once
        // per row it adds or removes. Issue #902: gated as a single reading
        // is (a plain pane out of reach, no stop, and the keyboard given back).
        Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
        readonly property bool navigationAllowed: Navigation.allows(fieldGrid)
        Accessible.ignored: !navigationAllowed || !visible
        Accessible.focusable: navigationAllowed && visible
        Accessible.name: fieldSpeech.spoken
        SpeechPacer {
            id: fieldSpeech
            group: fieldGrid
            shown: !fieldGrid.Accessible.ignored
            step: [Util.tuneStep(metrics), metrics.siteProtocol, metrics.siteConfirmed].join("|")
        }
        Repeater {
            model: live ? fields : []
            delegate: Grid {
                required property var modelData
                width: parent.width
                columns: 2
                spacing: 10
                visible: modelData.valid
                Text {
                    width: (parent.width - parent.spacing) / 2
                    text: modelData.label
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    font.family: Theme.mono
                    font.pixelSize: Theme.fontSize(13)
                    color: Theme.textSubdued
                }
                Text {
                    objectName: modelData.name
                    width: (parent.width - parent.spacing) / 2
                    text: modelData.value
                    textFormat: Text.PlainText
                    wrapMode: Text.WrapAnywhere
                    font.family: Theme.mono
                    font.pixelSize: Theme.fontSize(13)
                    color: Theme.textPrimary
                }
            }
        }
    }

    FieldGrid {
        live: sheet.visible
        visible: metrics.siteProtocol === "P25"
        fields: [
            {
                label: qsTr("NAC"),
                name: "siteNac",
                valid: metrics.p25NacValid,
                value: hex(metrics.p25Nac, 3)
            },
            {
                label: qsTr("WACN"),
                name: "siteWacn",
                valid: metrics.p25WacnValid,
                value: hex(metrics.p25Wacn, 5)
            },
            {
                label: qsTr("SYS"),
                name: "siteSys",
                valid: metrics.p25SysIdValid,
                value: hex(metrics.p25SysId, 3)
            },
            {
                label: qsTr("RFSS"),
                name: "siteRfss",
                valid: metrics.p25Rfss > 0,
                value: metrics.p25Rfss
            },
            {
                label: qsTr("SITE"),
                name: "siteId",
                valid: metrics.p25Site > 0,
                value: metrics.p25Site
            },
            {
                label: qsTr("LRA"),
                name: "siteLra",
                valid: metrics.p25LraValid,
                value: hex(metrics.p25Lra, 2)
            },
            {
                label: qsTr("Phase 2 parameters"),
                name: "sitePhase2",
                valid: true,
                value: metrics.p25Phase2ParamsReady ? qsTr("Ready") : qsTr("Incomplete")
            },
            {
                label: qsTr("Phase 2 seed"),
                name: "sitePhase2Seed",
                valid: metrics.p25Phase2Seed.length > 0,
                value: metrics.p25Phase2SeedSet ? metrics.p25Phase2Seed + " " + qsTr("(set)") : metrics.p25Phase2Seed
            }
        ]
    }
    FieldGrid {
        live: sheet.visible
        visible: metrics.siteProtocol === "DMR"
        fields: [
            {
                label: qsTr("Color code"),
                name: "siteDmrColor",
                valid: metrics.dmrColorCode >= 0,
                value: metrics.dmrColorCode
            },
            {
                label: qsTr("Site"),
                name: "siteDmrText",
                valid: metrics.dmrSiteText.length > 0,
                value: metrics.dmrSiteText
            },
            {
                label: qsTr("Rest LSN"),
                name: "siteDmrRest",
                valid: metrics.dmrRestLsn > 0,
                value: metrics.dmrRestLsn
            },
            {
                label: qsTr("Free LCN"),
                name: "siteDmrXptFree",
                valid: metrics.dmrXptFreeLcn >= 0,
                value: metrics.dmrXptFreeLcn
            },
            {
                label: qsTr("System code"),
                name: "siteDmrSyscode",
                valid: metrics.dmrT3Syscode >= 0,
                value: hex(metrics.dmrT3Syscode, 4)
            },
            {
                label: qsTr("Trunking"),
                name: "siteDmrBrand",
                valid: metrics.dmrBrand.length > 0,
                value: metrics.dmrBrand
            },
            {
                label: qsTr("Access"),
                name: "siteDmrRas",
                valid: metrics.dmrRasDetected === true,
                value: "RAS"
            }
        ]
    }
    FieldGrid {
        live: sheet.visible
        visible: metrics.siteProtocol === "NXDN" || metrics.siteProtocol === "IDAS"
        fields: [
            {
                label: metrics.siteProtocol === "IDAS" ? qsTr("Area") : qsTr("RAN"),
                name: "siteRan",
                valid: metrics.nxdnRan >= 0,
                value: metrics.nxdnRan
            },
            {
                label: qsTr("Category"),
                name: "siteCategory",
                valid: metrics.nxdnSiteCode > 0 && metrics.nxdnLocationCategory.length > 0,
                value: metrics.nxdnLocationCategory
            },
            {
                label: qsTr("System"),
                name: "siteNxdnSys",
                valid: metrics.siteProtocol === "IDAS" ? metrics.nxdnSysCode > 0 : metrics.nxdnSiteCode > 0,
                value: metrics.nxdnSysCode
            },
            {
                label: qsTr("Site"),
                name: "siteNxdnSite",
                valid: metrics.nxdnSiteCode > 0,
                value: metrics.nxdnSiteCode
            }
        ]
    }
    FieldGrid {
        live: sheet.visible
        visible: metrics.siteProtocol === "EDACS"
        fields: [
            {
                label: qsTr("Site"),
                name: "siteEdacs",
                valid: metrics.edacsSiteText.length > 0,
                value: metrics.edacsSiteText
            },
            {
                label: qsTr("System"),
                name: "siteEdacsSystem",
                valid: metrics.edacsSystem >= 0,
                value: hex(metrics.edacsSystem, 4)
            },
            {
                label: qsTr("Area"),
                name: "siteEdacsArea",
                valid: metrics.edacsArea >= 0,
                value: metrics.edacsArea
            },
            {
                label: qsTr("CC LCN"),
                name: "siteEdacsCcLcn",
                valid: metrics.edacsCcLcn >= 0,
                value: metrics.edacsCcLcn
            }
        ]
    }
    FieldGrid {
        live: sheet.visible
        visible: metrics.siteProtocol === "dPMR" || metrics.siteProtocol === "M17"
        fields: [
            {
                label: metrics.siteProtocol === "M17" ? qsTr("CAN") : qsTr("Color code"),
                name: "siteAccess",
                valid: metrics.siteAccessCode >= 0,
                value: metrics.siteAccessCode
            }
        ]
    }
    FieldGrid {
        live: sheet.visible
        visible: metrics.siteProtocol === "TETRA"
        fields: [
            {
                label: qsTr("MCC"),
                name: "siteTetraMcc",
                valid: metrics.tetraSiteMcc >= 0,
                value: metrics.tetraSiteMcc
            },
            {
                label: qsTr("MNC"),
                name: "siteTetraMnc",
                valid: metrics.tetraSiteMnc >= 0,
                value: metrics.tetraSiteMnc
            },
            {
                label: qsTr("Color code"),
                name: "siteTetraColor",
                valid: metrics.siteAccessCode >= 0,
                value: metrics.siteAccessCode
            },
            {
                label: qsTr("LA"),
                name: "siteTetraLa",
                valid: metrics.tetraSiteLa >= 0,
                value: metrics.tetraSiteLa
            }
        ]
    }
    FieldGrid {
        live: sheet.visible
        visible: true
        fields: [
            {
                label: qsTr("CC"),
                name: "siteCcFreq",
                valid: metrics.ccFreqHz > 0,
                value: (metrics.ccFreqHz / 1000000).toFixed(6) + " MHz"
            },
            {
                label: qsTr("VC"),
                name: "siteVcFreq",
                valid: metrics.vcFreqHz > 0,
                value: (metrics.vcFreqHz / 1000000).toFixed(6) + " MHz"
            }
        ]
    }
    // What RAS means for decoding, in the terminal notice's words.
    ReadableText {
        objectName: "siteDmrRasNote"
        width: parent.width
        visible: sheet.rasShown
        text: metrics.dmrRasUnverified !== true ? qsTr("DMR RAS (Restricted Access to System) detected: the RAS bursts received so far verify with the default RAS key, so they decode without Relaxed CRC.")
            : metrics.dmrRasNeedsRelaxed !== true ? qsTr("Relaxed CRC is on, so this RAS system's control and data decode.")
            : sheet.rowKeepsStrict ? qsTr("DMR RAS (Restricted Access to System) detected: control and data fail the standard CRC; Relaxed CRC decodes them. This channel sets strict CRC itself; Relaxed CRC applies from the next channel without its own.")
            : qsTr("DMR RAS (Restricted Access to System) detected: control and data fail the standard CRC; Relaxed CRC decodes them.")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSecondary
    }
    // What the action changes: the app-wide setting, in the Settings row's words.
    ReadableText {
        objectName: "siteRelaxedCrcHelp"
        width: parent.width
        visible: sheet.offerRelaxedCrc
        text: metrics.relaxedCrcRowOverride === true ? qsTr("Relaxed CRC accepts control and data whose CRC check failed, and marks them. Turned on here, it stays on for later sessions until Settings turns it off. This channel sets strict CRC itself, so it applies from the next channel.")
            : qsTr("Relaxed CRC accepts control and data whose CRC check failed, and marks them. Turned on here, it stays on for later sessions until Settings turns it off.")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSecondary
    }
    ReadableText {
        objectName: "siteRelaxedCrcError"
        width: parent.width
        visible: sheet.rasShown && text.length > 0
        text: sheet.relaxedCrcError
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSecondary
    }
    ReadableText {
        id: relaxedCrcNotSavedText
        objectName: "siteRelaxedCrcNotSaved"
        width: parent.width
        visible: text.length > 0
        text: sheet.relaxedCrcNotSaved
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.alert
    }
    OutlineButton {
        objectName: "siteNetworkButton"
        width: parent.width
        text: qsTr("Network")
        visible: metrics.siteProtocol === "P25"
        onClicked: sheet.networkRequested()
    }
    // A DMR Tier III site's channels: the ones its grants named with no
    // frequency here, and the ones that have one. Also while the session has
    // channels of the user's, entered from NO FREQ on a site only RAS named
    // Tier III, so they stay reachable once none is left without a frequency.
    OutlineButton {
        objectName: "siteChannelsButton"
        width: parent.width
        text: qsTr("Channels")
        visible: metrics.siteProtocol === "DMR" && (metrics.dmrTier3 === true || metrics.dmrUserChannels === true)
        onClicked: sheet.channelsRequested()
    }
    OutlineButton {
        id: relaxedCrcButton
        objectName: "siteRelaxedCrcButton"
        width: parent.width
        text: qsTr("Turn on Relaxed CRC")
        visible: sheet.offerRelaxedCrc
        enabled: metrics.optionsKnown === true && !sheet.relaxedCrcPending
        onClicked: sheet.turnOnRelaxedCrc()
        // Disabled or gone by another way (Settings, the terminal, the options
        // snapshot): keep a keyboard user's place in the sheet.
        onVisibleChanged: {
            if (!visible && activeFocus)
                siteCloseButton.forceActiveFocus(Qt.TabFocusReason);
        }
        onEnabledChanged: {
            if (!enabled && activeFocus)
                siteCloseButton.forceActiveFocus(Qt.TabFocusReason);
        }
    }
    OutlineButton {
        id: siteCloseButton
        objectName: "siteCloseButton"
        width: parent.width
        text: qsTr("Close")
        onClicked: sheet.visible = false
    }
}
