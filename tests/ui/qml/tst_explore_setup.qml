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
