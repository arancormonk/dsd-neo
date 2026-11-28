// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #924: Settings > Receiver · next start. One row names the app receiver every radio start runs on while it is
// set; its sheet edits a draft and stores a complete, valid choice in one write, or nothing.
Item {
    width: 360
    height: 640

    Loader {
        id: screenLoader
        anchors.fill: parent
    }

    TestCase {
        name: "SettingsReceiver"
        when: windowShown

        readonly property string ruleText: "Replaces each system's and scan list's receiver: source, serial, host, port, PPM, bias tee and Airspy settings. RTL gain and bandwidth stay with each system; Airspy gain comes from these settings. UDP, TCP audio and file systems keep their own."

        function clearReceiver() {
            for (var key of ["kind", "rtlSerial", "host", "port", "airspy"])
                testContext.storeAppReceiverField(key, undefined);
        }

        function init() {
            testContext.useLifecycleHost(true);
            clearReceiver();
            prefs.biasTee = false;
            load();
        }

        function cleanup() {
            verify(testContext.composeText(""));
            screenLoader.source = "";
            Ui.Theme.resetFontScale();
            clearReceiver();
            prefs.biasTee = false;
            testContext.useLifecycleHost(false);
        }

        function load() {
            screenLoader.source = "";
            screenLoader.source = uiDir + "/SettingsScreen.qml";
            verify(screenLoader.item !== null);
            waitForRendering(screenLoader.item);
        }

        function control(name, root) {
            var found = findChild(root || screenLoader.item, name);
            verify(found !== null, name);
            return found;
        }
        function row() {
            return control("settingsReceiverRow");
        }
        function sheet() {
            return control("appReceiverSheet");
        }
        function openSheet() {
            row().forceActiveFocus();
            row().activate();
            verify(sheet().visible, "the row opens the sheet");
            waitForRendering(sheet());
            return sheet();
        }
        function shownDiscard() {
            var dialog = control("appReceiverDiscard");
            return dialog.visible ? dialog : null;
        }

        // Between Listening and Decoding, titled with the next-start semantics, with its rule under the row.
        function test_panel_sits_between_listening_and_decoding() {
            var header = control("settingsReceiverHeader");
            compare(header.text, "Receiver · next start");
            var listening = control("settingsListeningHeader").mapToItem(screenLoader.item, 0, 0).y;
            var decoding = control("settingsDecodingHeader").mapToItem(screenLoader.item, 0, 0).y;
            var receiver = header.mapToItem(screenLoader.item, 0, 0).y;
            verify(listening < receiver && receiver < decoding, listening + " < " + receiver + " < " + decoding);
            compare(row().title, "Receiver");
            compare(row().subtitle, "As saved");
            compare(row().Accessible.name, "Receiver");
            compare(row().Accessible.description, "As saved");
            compare(control("settingsReceiverRule").text, ruleText);
            var panel = control("settingsReceiverPanel");
            var rule = control("settingsReceiverRule");
            verify(rule.mapToItem(panel, 0, rule.height).y <= panel.height, "the rule line stays in its panel");
        }

        // The row's summary follows each stored choice as it is saved.
        function test_summary_strings_data() {
            return [{tag: "as saved", choice: {kind: ""}, text: "As saved"},
                    {tag: "rtl any", choice: {kind: "usb", rtlSerial: ""}, text: "RTL-SDR · any available dongle"},
                    {tag: "rtl serial", choice: {kind: "usb", rtlSerial: "00000102"}, text: "RTL-SDR · 00000102"},
                    {tag: "airspy any", choice: {kind: "airspy", airspy: {}}, text: "Airspy · any available"},
                    {tag: "airspy serial", choice: {kind: "airspy", airspy: {serial: "3A2B000000001234"}},
                     text: "Airspy · 3A2B000000001234"},
                    {tag: "rtl-tcp", choice: {kind: "rtltcp", host: "192.168.1.5", port: 1234},
                     text: "RTL-TCP · 192.168.1.5:1234"}];
        }
        function test_summary_strings(data) {
            verify(prefs.setAppReceiver(data.choice));
            compare(row().subtitle, data.text);
            compare(row().subtitleColor, data.choice.kind.length ? Ui.Theme.textSecondary : Ui.Theme.textSubdued);
        }

        // A stored choice that fails its rules says so, in the alert colour; the sheet opens on what it can show,
        // names the damage, and lets Save store a choice that works.
        function test_damaged_choice_data() {
            return [{tag: "unknown kind", fields: {kind: "soapy"}, kind: ""},
                    {tag: "airspy json", fields: {kind: "airspy", airspy: "{not json"}, kind: "airspy"},
                    {tag: "rtl-tcp port", fields: {kind: "rtltcp", host: "10.0.0.2", port: "1e3"}, kind: "rtltcp"}];
        }
        function test_damaged_choice(data) {
            for (var key in data.fields)
                testContext.storeAppReceiverField(key, data.fields[key]);
            load();
            compare(prefs.appReceiver.damaged, true);
            compare(row().subtitle, "Damaged settings · choose again");
            compare(row().subtitleColor, Ui.Theme.alert);
            var editor = openSheet();
            verify(control("appReceiverDamagedNote", editor).visible);
            compare(editor.kind, data.kind);
            verify(control("appReceiverKind_" + (data.kind.length ? data.kind : "saved"), editor).selected);
            control("appReceiverKind_saved", editor).activate();
            verify(control("appReceiverSave", editor).inputValid, "As saved is a complete choice");
            control("appReceiverSave", editor).activate();
            verify(!editor.visible);
            compare(prefs.appReceiver.damaged, false);
            compare(prefs.appReceiver.kind, "");
            compare(row().subtitle, "As saved");
        }

        // Nothing is stored while the sheet is edited; Save stores the choice once, and the focus goes back to
        // the row.
        function test_save_stores_the_draft_once() {
            var editor = openSheet();
            compare(editor.Accessible.name, "Receiver");
            verify(control("appReceiverKind_saved", editor).selected, "As saved, as stored");
            verify(control("appReceiverAsSavedNote", editor).visible);
            control("appReceiverKind_usb", editor).activate();
            var serial = control("appReceiverRtlSerial", editor);
            verify(serial.visible);
            compare(serial.label, "Serial (empty selects any available dongle)");
            serial.text = "AbC 1";
            compare(prefs.appReceiver.kind, "", "nothing is stored while editing");
            var changes = 0;
            var counter = function () { changes++; };
            prefs.appReceiverChanged.connect(counter);
            control("appReceiverSave", editor).activate();
            prefs.appReceiverChanged.disconnect(counter);
            compare(changes, 1, "one write");
            verify(!editor.visible);
            compare(prefs.appReceiver.kind, "usb");
            compare(prefs.appReceiver.rtlSerial, "AbC 1");
            compare(row().subtitle, "RTL-SDR · AbC 1");
            tryVerify(function () { return row().activeFocus; }, 1000, "the focus is back on the row");
        }

        // Cancel, Back and Escape discard the draft, asking first once it differs.
        function test_cancel_and_back_discard_data() {
            return [{tag: "cancel", back: false}, {tag: "back", back: true}];
        }
        function test_cancel_and_back_discard(data) {
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.0.0.5", port: 1235}));
            var editor = openSheet();
            compare(editor.kind, "rtltcp");
            compare(control("appReceiverHost", editor).text, "10.0.0.5");
            compare(control("appReceiverPort", editor).text, "1235");
            control("appReceiverKind_airspy", editor).activate();
            if (data.back)
                editor.requestDismiss();
            else
                control("appReceiverCancel", editor).activate();
            verify(editor.visible, "a changed draft asks first");
            var discard = shownDiscard();
            verify(discard !== null);
            // Covered by the question, the sheet takes no action.
            editor.chooseKind("usb");
            compare(editor.kind, "airspy", "a covered sheet's actions are gated");
            control("discardDialogDiscard", discard).activate();
            verify(!editor.visible);
            compare(prefs.appReceiver.kind, "rtltcp", "nothing stored");
            compare(prefs.appReceiver.host, "10.0.0.5");
            tryVerify(function () { return row().activeFocus; }, 1000, "the focus is back on the row");
            // Unchanged, it just closes.
            editor = openSheet();
            control("appReceiverCancel", editor).activate();
            verify(!editor.visible);
            verify(shownDiscard() === null);
        }

        // PR follow-up: moving the focus through an Airspy's untouched fields changes no draft: Cancel just closes.
        function test_airspy_focus_alone_changes_nothing() {
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {}}));
            var editor = openSheet();
            compare(editor.kind, "airspy");
            var airspy = control("appReceiverAirspy", editor);
            for (var name of ["airspy_serial", "airspy_sample_rate", "airspy_serial"]) {
                var field = control(name, airspy);
                field.forceActiveFocus();
                verify(field.activeFocus, name);
            }
            control("appReceiverCancel", editor).forceActiveFocus();
            compare(JSON.stringify(editor.airspyDraft), "{}", "the draft keeps its absent keys");
            control("appReceiverCancel", editor).activate();
            verify(!editor.visible, "nothing to discard");
            verify(shownDiscard() === null);
        }

        // Save waits for a complete, valid choice, with each field's own reason inline.
        function test_invalid_inputs_hold_save_data() {
            return [{tag: "host with port", kind: "rtltcp", field: "appReceiverHost", text: "192.168.1.10:1234",
                     error: "Enter a host name or IPv4 address."},
                    {tag: "empty host", kind: "rtltcp", field: "appReceiverHost", text: "",
                     error: "Enter a host name or IPv4 address."},
                    {tag: "port 0", kind: "rtltcp", field: "appReceiverPort", text: "0", error: "Enter a port from 1 to 65535."},
                    {tag: "port 1e3", kind: "rtltcp", field: "appReceiverPort", text: "1e3", error: "Enter a port from 1 to 65535."},
                    {tag: "rtl serial space", kind: "usb", field: "appReceiverRtlSerial", text: " AB",
                     error: "Enter up to 127 printable ASCII characters, with no : or \" and no space at either end."},
                    {tag: "airspy serial", kind: "airspy", field: "airspy_serial", text: "0x12",
                     error: "Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy."},
                    {tag: "airspy rate", kind: "airspy", field: "airspy_sample_rate", text: "fast",
                     line: "Check the Airspy settings."}];
        }
        function test_invalid_inputs_hold_save(data) {
            var editor = openSheet();
            control("appReceiverKind_" + data.kind, editor).activate();
            if (data.kind === "rtltcp") {
                control("appReceiverHost", editor).text = "10.0.0.2";
                control("appReceiverPort", editor).text = "1234";
            }
            var field = control(data.field, editor);
            field.forceActiveFocus();
            field.text = data.text;
            // The Airspy's text fields commit when they let go of the focus.
            control("appReceiverTitle", editor).forceActiveFocus();
            var save = control("appReceiverSave", editor);
            verify(!save.inputValid, "Save waits");
            if (data.error !== undefined) {
                compare(editor.validation, data.error);
                if (field.error !== undefined)
                    compare(field.error, data.error, "the field says why");
                else
                    compare(control(data.field + "Error", editor).text, data.error, "the field says why");
            } else {
                compare(control("appReceiverValidation", editor).text, data.line);
            }
            editor.save();
            verify(editor.visible);
            compare(prefs.appReceiver.kind, "", "nothing stored");
            control("appReceiverCancel", editor).activate();
            control("discardDialogDiscard", shownDiscard()).activate();
        }

        // The Airspy's own controls, its gain mode named; a focused emptied gain holds Save (A-B6).
        function test_airspy_kind() {
            verify(prefs.setAppReceiver({kind: "airspy", airspy: {gain_mode: "manual", lna_gain: 12, bias_tee: "on"}}));
            var editor = openSheet();
            var controls = control("appReceiverAirspy", editor);
            verify(controls.visible);
            compare(control("airspy_gain_mode", controls).accessibleName, "Airspy gain mode");
            verify(control("airspy_bias_tee", controls).checked, "a stored on shows On");
            verify(!control("appReceiverBiasTee", editor).visible, "the Airspy has its own switch");
            var gain = control("airspy_lna_gain", controls);
            gain.forceActiveFocus();
            gain.text = "";
            verify(!control("appReceiverSave", editor).inputValid);
            gain.text = "9";
            control("appReceiverSave", editor).activate();
            verify(!editor.visible);
            compare(prefs.appReceiver.airspy.lna_gain, "9");
            compare(prefs.appReceiver.airspy.bias_tee, "1");
            compare(prefs.biasTee, false, "the RTL bias tee is not the Airspy's");
        }

        // The RTL kinds show the shared bias tee, as a draft saved with the choice.
        function test_rtl_bias_tee_is_a_draft() {
            var editor = openSheet();
            control("appReceiverKind_rtltcp", editor).activate();
            control("appReceiverHost", editor).text = "sdr.local";
            var tee = control("appReceiverBiasTee", editor);
            verify(tee.visible);
            compare(tee.title, "Bias tee (antenna power)");
            compare(control("appReceiverRadioDefaultsNote", editor).text, "PPM and default gain come from Radio defaults");
            verify(!tee.checked);
            tee.activate();
            verify(tee.checked);
            compare(prefs.biasTee, false, "not stored while editing");
            // Gate r5f: the receiver and its bias tee are stored in one write, so the tee is already the new one
            // when the receiver's change is told.
            var teeSeen = [];
            var probe = function () {
                teeSeen.push(prefs.biasTee);
            };
            prefs.appReceiverChanged.connect(probe);
            control("appReceiverSave", editor).activate();
            prefs.appReceiverChanged.disconnect(probe);
            compare(teeSeen, [true], "the tee is stored with the receiver");
            verify(!editor.visible);
            compare(prefs.biasTee, true);
            compare(prefs.appReceiver.kind, "rtltcp");
            compare(prefs.appReceiver.host, "sdr.local");
            compare(prefs.appReceiver.port, 1234);
        }

        // Each kind's fields are kept while another is chosen, in the sheet and in the store.
        function test_kind_fields_are_kept() {
            verify(prefs.setAppReceiver({kind: "usb", rtlSerial: "S1"}));
            verify(prefs.setAppReceiver({kind: "rtltcp", host: "10.1.1.1", port: 2000}));
            var editor = openSheet();
            compare(editor.kind, "rtltcp");
            control("appReceiverKind_usb", editor).activate();
            compare(control("appReceiverRtlSerial", editor).text, "S1");
            control("appReceiverKind_rtltcp", editor).activate();
            compare(control("appReceiverHost", editor).text, "10.1.1.1");
            control("appReceiverCancel", editor).activate();
            verify(!editor.visible, "back where it opened is no change");
        }

        // Main's route for a receiver error: the panel scrolled into view, the row focused, the sheet on request.
        function test_reveal_receiver() {
            var screen = screenLoader.item;
            var scroll = control("settingsScroll");
            scroll.contentY = scroll.contentHeight - scroll.height;
            screen.revealReceiver();
            var panel = control("settingsReceiverPanel");
            var top = panel.mapToItem(scroll, 0, 0).y;
            verify(top >= 0 && top + panel.height <= scroll.height + 1, "the panel is in view: " + top);
            verify(row().activeFocus);
            verify(!sheet().visible);
            screen.revealReceiver(true);
            verify(sheet().visible);
        }

        // Ruling R12: Main's route for an app Extra decoder arguments refusal: Radio defaults opened, the field in
        // view with the focus in it.
        function test_reveal_extra_args() {
            var screen = screenLoader.item;
            compare(screen.advancedOpen, false);
            var scroll = control("settingsScroll");
            scroll.contentY = 0;
            screen.revealExtraArgs();
            verify(screen.advancedOpen, "Radio defaults opened");
            var field = control("settingsExtraArgs");
            verify(field.input.activeFocus, "the focus is in the field");
            tryVerify(function () {
                var top = field.mapToItem(scroll, 0, 0).y;
                return top >= 0 && top + field.height <= scroll.height + 1;
            }, 2000, "the field is in view");
            tryCompare(screen, "extraArgsRevealPending", false, 2000, "the reveal ends with the opening");
        }

        // At the largest text on a 360 dp phone a long host wraps inside the row and the panel, and the sheet's
        // choices wrap inside the panel.
        function test_largest_text_and_long_host() {
            Ui.Theme.fontScale = 2.0;
            var host = "receiver-in-the-attic.home.example.internal";
            verify(prefs.setAppReceiver({kind: "rtltcp", host: host, port: 65535}));
            waitForRendering(screenLoader.item);
            compare(row().subtitle, "RTL-TCP · " + host + ":65535");
            var panel = control("settingsReceiverPanel");
            var rowBottom = row().mapToItem(panel, 0, row().height).y;
            verify(rowBottom <= panel.height, "the row stays in its panel");
            verify(row().height >= Ui.Theme.minimumTouchSize);
            verify(row().width <= panel.width);
            var editor = openSheet();
            var kinds = control("appReceiverKind", editor);
            for (var key of ["saved", "usb", "airspy", "rtltcp"]) {
                var chip = control("appReceiverKind_" + key, editor);
                verify(chip.x >= 0 && chip.x + chip.width <= kinds.width + 0.5, key + " fits the panel");
            }
            var hostField = control("appReceiverHost", editor);
            compare(hostField.text, host);
            verify(hostField.width <= kinds.width + 0.5);
            control("appReceiverCancel", editor).activate();
        }

        // Radio defaults say which receivers their PPM and bias tee apply to.
        function test_radio_defaults_name_their_receivers() {
            screenLoader.item.advancedOpen = true;
            compare(control("settingsPpm").parent.hint, "For RTL-SDR and RTL-TCP");
            compare(control("settingsBiasTee").subtitle, "For RTL-SDR and RTL-TCP. Powers an external LNA.");
        }
    }
}
