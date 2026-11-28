// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtTest

// The Explore setup: which radio and where to start. An rtl_tcp server goes by the start's own endpoint rule (A-B1).
Item {
    width: 360
    height: 640

    Loader {
        id: loader
        anchors.fill: parent
        source: uiDir + "/ExploreSetupScreen.qml"
    }
    SignalSpy { id: started; target: loader.item; signalName: "start" }

    TestCase {
        name: "ExploreSetup"
        when: windowShown

        function init() {
            verify(loader.item !== null);
            started.clear();
        }
        function cleanup() {
            useReceiver(null);
        }

        // Issue #924: the production preferences with @p choice as the app receiver; null puts the fixture's map
        // back (As saved), every receiver field removed.
        function useReceiver(choice) {
            for (var key of ["kind", "rtlSerial", "host", "port", "airspy"])
                testContext.storeAppReceiverField(key, undefined);
            testContext.useAppPrefs(choice !== null);
            if (choice !== null)
                verify(prefs.setAppReceiver(choice));
        }

        // Issue #924: while an app receiver is set, one line names it in place of the radio choice and the host
        // and port; Start asks for no host.
        function test_receiver_line_replaces_the_radio_choice() {
            var screen = loader.item;
            screen.reset("rtltcp", "not a host", 1234, "855.0000");
            var line = findChild(screen, "exploreReceiverLine");
            verify(line !== null);
            verify(!line.visible, "As saved: the radio choice");
            verify(findChild(screen, "exploreSource_usb").visible);
            verify(!screen.ready(), "the invalid host holds Start As saved");
            useReceiver({kind: "airspy", airspy: {serial: "0123456789ABCDEF"}});
            verify(line.visible);
            compare(line.text, "Starts on the app receiver: Airspy · 0123456789ABCDEF");
            for (var key of ["usb", "airspy", "rtltcp"])
                verify(!findChild(screen, "exploreSource_" + key).visible, key + " chip hidden");
            verify(!screen.needsHost, "no host asked");
            verify(screen.ready(), "the hidden host holds nothing");
            screen.submit();
            compare(started.count, 1);
            verify(prefs.setAppReceiver({kind: ""}));
            verify(!line.visible, "As saved again: the radio choice");
            verify(findChild(screen, "exploreSource_usb").visible);
        }

        // Issue #924: a damaged choice runs no start, and the line says so rather than "Starts on".
        function test_damaged_receiver_line_says_starts_are_refused() {
            useReceiver(null);
            testContext.storeAppReceiverField("kind", "soapy");
            testContext.useAppPrefs(true);
            compare(prefs.appReceiver.damaged, true);
            var line = findChild(loader.item, "exploreReceiverLine");
            verify(line.visible);
            compare(line.text, "Radio starts are refused until the receiver is chosen again in Settings.");
        }

        // A-B1: a host the field marks invalid, or a port outside 1-65535, holds Start.
        function test_endpoint_rule_holds_start_data() {
            return [{tag: "host:port", host: "192.168.1.10:1234", port: "1234", ok: false},
                    {tag: "space", host: "my host", port: "1234", ok: false},
                    {tag: "url", host: "http://x", port: "1234", ok: false},
                    {tag: "port 1e3", host: "10.0.2.2", port: "1e3", ok: false},
                    {tag: "port 0", host: "10.0.2.2", port: "0", ok: false},
                    {tag: "valid", host: "sdr-box.local", port: "1234", ok: true}];
        }
        function test_endpoint_rule_holds_start(data) {
            var screen = loader.item;
            screen.reset("rtltcp", data.host, 1234, "855.0000");
            screen.portText = data.port;
            compare(screen.ready(), data.ok);
            compare(findChild(screen, "exploreStartButton").inputValid, data.ok);
            screen.submit();
            compare(started.count, data.ok ? 1 : 0);
            if (data.ok) {
                compare(started.signalArguments[0][0], "rtltcp");
                compare(started.signalArguments[0][2], 1234);
            }
        }
    }
}
