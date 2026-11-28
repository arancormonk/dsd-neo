// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// The wizard's radio ID list pick. It is the fifth trunking-data field beside
// the channel map, talkgroups, keys and P25 band plan, and it has to travel the same road: a
// new system starts without one, the picker seam assigns it, commit() writes it
// into the saved system, and an edit brings it back — a field that only lived
// in the wizard's own properties would be dropped by the first save and the
// session would start without its --src-csv.
Item {
    id: root

    width: 420
    height: 900

    Loader {
        id: wizardLoader

        anchors.fill: parent
        source: uiDir + "/WizardScreen.qml"
    }

    TestCase {
        id: tc

        name: "WizardSrc"
        when: windowShown

        readonly property var wizard: wizardLoader.item
        // savedSystems is the production model on shared test storage: a row a
        // case adds has to go again whatever happens (see tst_wizard_trunking).
        property int savedRow: -1

        function init() {
            verify(tc.wizard !== null, "WizardScreen.qml failed to load")
            tc.wizard.openForAdd(false)
        }

        function cleanup() {
            if (tc.savedRow >= 0) {
                savedSystems.remove(tc.savedRow)
                tc.savedRow = -1
            }
            tc.useReceiver(null)
        }

        // Issue #924: the production preferences with @p choice as the app receiver, or the fixture's map (As
        // saved) again for null, every receiver field removed.
        function useReceiver(choice) {
            for (var key of ["kind", "rtlSerial", "host", "port", "airspy"])
                testContext.storeAppReceiverField(key, undefined)
            testContext.useAppPrefs(choice !== null)
            if (choice !== null)
                verify(prefs.setAppReceiver(choice))
        }

        function test_01_a_new_system_has_no_source_list() {
            compare(tc.wizard.srcCsvPath, "", "openForAdd() must start without a radio ID list")
            tc.wizard.openForFound(null, "851.375")
            compare(tc.wizard.srcCsvPath, "", "openForFound() must start without a radio ID list")
        }

        function test_02_the_picker_seam_assigns_it() {
            tc.wizard.assignCsvPath("src", "/data/imports/radio ID list.csv", false)
            compare(tc.wizard.srcCsvPath, "/data/imports/radio ID list.csv")
            // Its own field: the channel map row must not have been written.
            compare(tc.wizard.chanCsvPath, "", "the radio ID list pick landed in the channel map field")
            tc.wizard.assignCsvPath("src", "", false)
            compare(tc.wizard.srcCsvPath, "", "\"None\" must clear the field")
        }

        function test_03_it_round_trips_through_the_saved_system() {
            tc.wizard.nameText = "Radio ID system"
            tc.wizard.assignCsvPath("src", "/data/imports/radio ID list.csv", false)
            tc.wizard.commit()
            tc.savedRow = savedSystems.count - 1
            compare(savedSystems.get(tc.savedRow).srcCsvPath, "/data/imports/radio ID list.csv",
                    "commit() dropped the radio ID list from the saved system")

            tc.wizard.openForAdd(false)
            compare(tc.wizard.srcCsvPath, "", "a fresh add must not inherit the last system's radio ID list")

            tc.wizard.openForEdit(tc.savedRow)
            compare(tc.wizard.srcCsvPath, "/data/imports/radio ID list.csv",
                    "openForEdit() must restore the saved radio ID list")
        }

        // Issue #903: the editor's Remember heard talkgroups switch, on for a new system, saved with it, brought back
        // by an edit and an unsaved change of it asks before it goes.
        function test_04_remember_heard_talkgroups_switch() {
            var row = findChild(tc.wizard, "wizardRememberTalkgroups")
            verify(row !== null, "the editor has the switch")
            compare(row.title, "Remember heard talkgroups")
            verify(row.subtitle.length > 0, "it has a line of help")
            verify(row.height >= 48)
            verify(row.checked, "a new system remembers")
            verify(!tc.wizard.hasUnsavedDraft())
            row.toggled(false)
            verify(!row.checked)
            verify(tc.wizard.hasUnsavedDraft(), "turning it off is an edit")
            tc.wizard.nameText = "Remember test"
            tc.wizard.commit()
            tc.savedRow = savedSystems.count - 1
            compare(savedSystems.get(tc.savedRow).rememberTalkgroups, false)

            tc.wizard.openForAdd(false)
            verify(findChild(tc.wizard, "wizardRememberTalkgroups").checked, "a fresh add remembers again")

            tc.wizard.openForEdit(tc.savedRow)
            row = findChild(tc.wizard, "wizardRememberTalkgroups")
            verify(!row.checked, "an edit brings back the saved answer")
            row.toggled(true)
            tc.wizard.commit()
            compare(savedSystems.get(tc.savedRow).rememberTalkgroups, true)
        }

        // A-B1: an rtl_tcp or TCP audio host the field marks invalid (a host with its port, a space, a URL) or a port
        // outside 1-65535 holds the source step and the final Save: saved, it connected to the wrong port and tuned
        // nothing, with no error.
        function test_05_endpoint_rule_holds_source_step_and_save_data() {
            return [{tag: "rtltcp host:port", source: "rtltcp", host: "192.168.1.10:1234", port: "1234", ok: false},
                    {tag: "rtltcp space", source: "rtltcp", host: "my host", port: "1234", ok: false},
                    {tag: "rtltcp url", source: "rtltcp", host: "http://x", port: "1234", ok: false},
                    {tag: "rtltcp empty", source: "rtltcp", host: "", port: "1234", ok: false},
                    {tag: "rtltcp port 0", source: "rtltcp", host: "10.0.2.2", port: "0", ok: false},
                    {tag: "rtltcp port 1e3", source: "rtltcp", host: "10.0.2.2", port: "1e3", ok: false},
                    {tag: "tcp host:port", source: "tcp", host: "192.168.1.10:1234", port: "7355", ok: false},
                    {tag: "rtltcp valid", source: "rtltcp", host: " sdr-box.local ", port: "1234", ok: true},
                    {tag: "tcp valid", source: "tcp", host: "127.0.0.1", port: "7355", ok: true}];
        }
        function test_05_endpoint_rule_holds_source_step_and_save(data) {
            tc.wizard.sourceType = data.source
            tc.wizard.hostText = data.host
            tc.wizard.portText = data.port
            compare(tc.wizard.step, 0)
            compare(tc.wizard.stepValid(), data.ok, "the source step")
            tc.wizard.step = 2
            tc.wizard.nameText = "Endpoint " + data.tag
            compare(tc.wizard.stepValid(), data.ok, "the final step")
            var before = savedSystems.count
            tc.wizard.commit()
            compare(savedSystems.count, before + (data.ok ? 1 : 0), "commit() saves only a usable endpoint")
            if (data.ok)
                tc.savedRow = savedSystems.count - 1
        }

        // A-B6: on an Airspy the gain text shown is what Save takes; an emptied index holds the tune step and Save
        // rather than saving the old gain.
        function test_06_airspy_visible_gain_text_holds_save() {
            tc.wizard.sourceType = "airspy"
            tc.wizard.airspySettings = {gain_mode: "manual", lna_gain: 12}
            tc.wizard.advancedOpen = true
            tc.wizard.step = 1
            verify(tc.wizard.stepValid(), "a valid gain")
            var gain = findChild(tc.wizard, "airspy_lna_gain")
            verify(gain !== null)
            gain.text = ""
            verify(!tc.wizard.stepValid(), "an emptied gain holds the tune step")
            tc.wizard.step = 2
            tc.wizard.nameText = "Airspy gain"
            verify(!tc.wizard.stepValid(), "and the final step")
            var before = savedSystems.count
            tc.wizard.commit()
            compare(savedSystems.count, before, "nothing saved")
            gain.text = "7"
            tc.wizard.commit()
            compare(savedSystems.count, before + 1)
            tc.savedRow = savedSystems.count - 1
            compare(String(savedSystems.get(tc.savedRow).airspy.lna_gain), "7", "the gain shown is the gain saved")
        }

        // A-B4: an Airspy serial is empty or 16 hex digits; another shape holds Save.
        function test_07_airspy_serial_shape_holds_save() {
            tc.wizard.sourceType = "airspy"
            tc.wizard.advancedOpen = true
            var serial = findChild(tc.wizard, "airspy_serial")
            verify(serial !== null)
            serial.text = "0x1234"
            tc.wizard.step = 2
            tc.wizard.nameText = "Airspy serial"
            verify(!tc.wizard.stepValid())
            var before = savedSystems.count
            tc.wizard.commit()
            compare(savedSystems.count, before)
            serial.text = ""
        }

        // Gate r5z: a stored serial no text names stays one when its field is focused and left without typing: the
        // draft keeps it and Save stays held, never "any Airspy".
        function test_07b_airspy_serial_no_text_survives_focus() {
            tc.wizard.sourceType = "airspy"
            tc.wizard.airspySettings = {serial: []}
            tc.wizard.advancedOpen = true
            var serial = findChild(tc.wizard, "airspy_serial")
            verify(serial !== null)
            serial.forceActiveFocus()
            verify(serial.activeFocus)
            findChild(tc.wizard, "airspy_sample_rate").forceActiveFocus()
            verify(!serial.activeFocus)
            verify(Array.isArray(tc.wizard.airspySettings.serial), "the draft keeps the stored serial")
            tc.wizard.step = 2
            tc.wizard.nameText = "Airspy no-text serial"
            verify(!tc.wizard.stepValid())
            var before = savedSystems.count
            tc.wizard.commit()
            compare(savedSystems.count, before, "nothing saved")
            tc.wizard.airspySettings = ({})
        }

        // Issue #924: under the radio chips, which receiver a radio system starts on while one is set.
        function test_08_receiver_notice_under_radio_chips() {
            var notice = findChild(tc.wizard, "wizardReceiverNotice")
            verify(notice !== null)
            verify(!notice.visible, "As saved says nothing")
            tc.useReceiver({kind: "rtltcp", host: "192.168.1.5", port: 1234})
            verify(notice.visible)
            compare(notice.text, "Starts on the app receiver (RTL-TCP · 192.168.1.5:1234) while it is set in Settings.")
            for (var source of ["airspy", "rtltcp", "udp", "tcp", "file", "usb"]) {
                findChild(tc.wizard, "wizardSource_" + source).clicked()
                compare(notice.visible, source === "usb" || source === "airspy" || source === "rtltcp", source)
            }
            verify(prefs.setAppReceiver({kind: ""}))
            verify(!notice.visible, "a change shows at once")
        }

        // Issue #924: a fresh draft starts on the app receiver; onboarding's network path, an edit and a found
        // system keep their own.
        function test_09_fresh_draft_prefills_from_the_receiver() {
            tc.useReceiver({kind: "usb", rtlSerial: "00000102"})
            tc.wizard.openForAdd(false)
            compare(tc.wizard.sourceType, "usb")
            compare(tc.wizard.rtlSerialText, "00000102")
            verify(!tc.wizard.hasUnsavedDraft(), "the prefill is the draft's baseline")

            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.9.8.7", port: 4321}))
            tc.wizard.openForAdd(false)
            compare(tc.wizard.sourceType, "rtltcp")
            compare(tc.wizard.hostText, "10.9.8.7")
            compare(tc.wizard.portText, "4321")
            tc.wizard.openForAdd(true)
            compare(tc.wizard.sourceType, "rtltcp", "onboarding's network path")
            compare(tc.wizard.hostText, "192.168.1.10", "keeps its own prefill")

            verify(prefs.setAppReceiver({kind: "airspy", airspy: {serial: "0123456789ABCDEF", gain_mode: "linearity"}}))
            tc.wizard.openForAdd(false)
            compare(tc.wizard.sourceType, "airspy")
            compare(tc.wizard.airspySettings.serial, "0123456789ABCDEF")
            compare(tc.wizard.airspySettings.gain_mode, "linearity")

            verify(savedSystems.add({name: "Own dongle", sourceType: "usb", rtlSerial: "MINE", freqMhz: "851.375"}))
            tc.savedRow = savedSystems.count - 1
            tc.wizard.openForEdit(tc.savedRow)
            compare(tc.wizard.sourceType, "usb", "an edit keeps its own receiver")
            compare(tc.wizard.rtlSerialText, "MINE")
            tc.wizard.openForFound({sourceType: "usb"}, "851.375")
            compare(tc.wizard.sourceType, "usb", "a found system keeps the one it was found on")
            compare(tc.wizard.rtlSerialText, "")

            testContext.storeAppReceiverField("kind", "soapy")
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: "AGAIN"}))
            testContext.storeAppReceiverField("kind", "soapy")
            tc.wizard.openForAdd(false)
            compare(tc.wizard.rtlSerialText, "", "a damaged receiver fills nothing")
        }

        // Issue #924: one gain predicate for display, validation and Save: the RTL gain applies when the system's
        // own receiver or the app receiver it starts on is an RTL tuner.
        function test_10_gain_follows_stored_or_effective_rtl() {
            tc.wizard.sourceType = "airspy"
            tc.wizard.advancedOpen = true
            tc.wizard.step = 1
            var gainMode = findChild(tc.wizard, "systemGainMode")
            verify(gainMode !== null)
            verify(!gainMode.visible, "an Airspy As saved has no RTL gain")
            tc.useReceiver({kind: "usb", rtlSerial: ""})
            verify(gainMode.visible, "it starts on an RTL-SDR, so the gain applies")
            tc.wizard.gainMode = 2
            tc.wizard.gainText = "99"
            verify(!tc.wizard.stepValid(), "a refused gain holds the step")
            tc.wizard.gainText = "33"
            verify(tc.wizard.stepValid())
            tc.wizard.step = 2
            tc.wizard.nameText = "Airspy on an RTL receiver"
            tc.wizard.commit()
            tc.savedRow = savedSystems.count - 1
            compare(savedSystems.get(tc.savedRow).gainDb, 33, "the gain shown is saved")
            compare(savedSystems.get(tc.savedRow).sourceType, "airspy", "its own receiver stays")

            tc.wizard.openForAdd(false)
            tc.wizard.sourceType = "usb"
            tc.wizard.step = 1
            tc.wizard.advancedOpen = true
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}))
            verify(findChild(tc.wizard, "systemGainMode").visible, "a USB system As saved keeps its gain")
        }

        // Issue #924: the rate notes say what the next start does on the receiver it runs on, and follow a change of
        // receiver at once; Continue still judges the system as saved. AM at a legacy 5 kHz runs on an RTL-SDR and
        // is refused on an Airspy.
        function test_11_rate_notes_use_the_effective_receiver() {
            tc.wizard.sourceType = "usb"
            tc.wizard.step = 1
            tc.wizard.pickDecodeFlag("-fM")
            tc.wizard.bwText = "5"
            var note = findChild(tc.wizard, "wizardDecodeAmBandwidthNote")
            verify(note !== null)
            compare(sessionArgs.amBandwidthError("usb", 5), "", "the case's premise")
            verify(sessionArgs.amBandwidthError("airspy", 5).length > 0, "the case's premise")
            verify(!note.visible, "As saved, an RTL-SDR runs it")
            verify(tc.wizard.stepValid())
            tc.useReceiver({kind: "airspy", airspy: {}})
            compare(tc.wizard.effectiveSourceType, "airspy")
            verify(note.visible, "on the Airspy it starts on, it is refused")
            compare(note.text, sessionArgs.amBandwidthError("airspy", 5))
            verify(tc.wizard.stepValid(), "the system as saved still runs, so Continue stays")
            verify(prefs.setAppReceiver({kind: ""}))
            compare(tc.wizard.effectiveSourceType, "usb", "As saved again")
            verify(!note.visible)
            tc.wizard.pickDecodeFlag("")
            tc.wizard.bwText = ""
        }

        // Gate r2 G8 (A-B3): a system stored with a source the app does not
        // know (a hand-edited or foreign store) opens with no source chip, and
        // neither Continue nor Save goes on until one is picked: an edit can
        // no longer save the source the start refuses.
        function test_13_unknown_source_needs_a_chip_data() {
            return [{tag: "soapy", source: "soapy"}, {tag: "empty", source: ""}]
        }
        function test_13_unknown_source_needs_a_chip(data) {
            verify(savedSystems.add({name: "Foreign", sourceType: data.source, freqMhz: "851.5", decodeFlag: "-fp"}))
            tc.savedRow = savedSystems.count - 1
            tc.wizard.openForEdit(tc.savedRow)
            for (var key of ["usb", "airspy", "rtltcp", "udp", "tcp", "file"])
                verify(!findChild(tc.wizard, "wizardSource_" + key).selected, key + " is not chosen")
            var next = findChild(tc.wizard, "wizardContinue")
            verify(!tc.wizard.stepValid(), "the source step holds")
            verify(!next.inputValid, "Continue waits for a source")
            for (var step = 1; step <= 2; ++step) {
                tc.wizard.step = step
                verify(!tc.wizard.stepValid(), "step " + step + " holds")
            }
            tc.wizard.commit()
            compare(savedSystems.get(tc.savedRow).name, "Foreign")
            compare(savedSystems.get(tc.savedRow).sourceType, data.source, "Save stores nothing")
            tc.wizard.step = 0
            findChild(tc.wizard, "wizardSource_usb").clicked()
            verify(tc.wizard.stepValid(), "a picked source goes on")
            tc.wizard.step = 2
            tc.wizard.nameText = "Foreign fixed"
            tc.wizard.commit()
            compare(savedSystems.get(tc.savedRow).sourceType, "usb", "and saves")
        }

        // Issue #924: Off wins only while the receiver is As saved.
        function test_12_bias_tee_copy() {
            tc.wizard.advancedOpen = true
            var tee = findChild(tc.wizard, "systemBiasTee")
            verify(tee !== null)
            var found = false
            for (var i = 0; i < tee.children.length; ++i)
                found = found || tee.children[i].text === "Powers an external LNA. Off wins over the app-wide setting while Receiver is As saved."
            verify(found)
        }
    }
}
