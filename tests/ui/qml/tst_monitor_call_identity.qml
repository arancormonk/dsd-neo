// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
import "../../../src/ui/qt/qml" as Ui

// Issue #773 (D10): the hero and the second-slot strip word a call by what it is. A talkgroup call is unchanged; a
// private call headlines its other party (label or text, else "ID <n>", else "Private call") with a PRIVATE tag and
// the talker kept visible; a call no party named headlines its protocol ("TETRA call"), and TETRA, which normally
// names its parties, says the identity did not decode.
Item {
    id: root
    width: 420
    height: 900

    Ui.MonitorScreen {
        id: monitor
        anchors.fill: parent
    }

    TestCase {
        name: "MonitorCallIdentity"
        when: windowShown

        readonly property int kindVoice: 1
        readonly property int kindGroup: 2
        readonly property int kindPrivate: 3

        function item(name) {
            var found = findChild(monitor, name);
            verify(found !== null, name + " is missing");
            return found;
        }
        // One call on slot @p slot, with every field the hero and the strip read.
        function setCall(slot, call) {
            var p = "slot" + slot;
            testContext.setMetric(p + "CallState", 2);
            testContext.setMetric(p + "CallKind", call.kind);
            testContext.setMetric(p + "CallName", call.name || "");
            testContext.setMetric(p + "TgText", call.tg || "");
            testContext.setMetric(p + "TgId", call.id || 0);
            // What the decoder offers to hold (slot1HoldId): the numeric ID, none for a callsign family.
            testContext.setMetric(p + "HoldId", call.holdId !== undefined ? call.holdId : call.protocol === "M17" ? 0 : call.id || 0);
            testContext.setMetric(p + "TgLabel", call.tgLabel || "");
            testContext.setMetric(p + "SrcText", call.src || "");
            testContext.setMetric(p + "ProtocolLabel", call.protocol || "");
            testContext.setMetric(p + "CallEnc", call.enc === true);
        }
        function cleanup() {
            for (var slot = 1; slot <= 2; ++slot) {
                var p = "slot" + slot;
                testContext.setMetric(p + "CallState", 0);
                testContext.setMetric(p + "CallKind", 0);
                for (var field of ["CallName", "TgText", "TgLabel", "SrcText", "ProtocolLabel", "Channel"])
                    testContext.setMetric(p + field, "");
                testContext.setMetric(p + "TgId", 0);
                testContext.setMetric(p + "HoldId", 0);
                testContext.setMetric(p + "CallEnc", false);
            }
            testContext.setMetric("leadSlot", 0);
            testContext.setHostRunning(false);
            testContext.resetCommands();
        }

        function test_hero_words_the_call_data() {
            return [
                // A talkgroup call is unchanged.
                {tag: "group", call: {kind: kindGroup, name: "Fire Dispatch", tg: "100601", id: 100601, tgLabel: "Fire Dispatch", src: "Engine 21 (100702)", protocol: "TETRA"},
                    headline: "Fire Dispatch", ids: "TG 100601 · SRC Engine 21 (100702)", privateTag: false, note: ""},
                {tag: "group-unlisted", call: {kind: kindGroup, name: "100601", tg: "100601", id: 100601, src: "100702", protocol: "TETRA"},
                    headline: "TG 100601", ids: "SRC 100702", privateTag: false, note: ""},
                // A private call: the other party, never "TG", and the talker stays visible.
                {tag: "private-labelled", call: {kind: kindPrivate, name: "Dispatcher 7", tg: "2001234", id: 2001234, tgLabel: "Dispatcher 7", src: "Engine 21 (100702)", protocol: "TETRA"},
                    headline: "Dispatcher 7", ids: "SRC Engine 21 (100702)", privateTag: true, note: ""},
                {tag: "private-numeric", call: {kind: kindPrivate, name: "2001234", tg: "2001234", id: 2001234, src: "100702", protocol: "DMR"},
                    headline: "ID 2001234", ids: "SRC 100702", privateTag: true, note: ""},
                {tag: "private-callsign", call: {kind: kindPrivate, name: "KC1ABC", tg: "KC1ABC", id: 0, src: "N0CALL", protocol: "M17"},
                    headline: "KC1ABC", ids: "SRC N0CALL", privateTag: true, note: ""},
                // A service or channel name never headlines a private call over its other party.
                {tag: "private-channel-named", call: {kind: kindPrivate, name: "Site 1", tg: "2001234", id: 2001234, src: "100702", protocol: "NXDN"},
                    headline: "ID 2001234", ids: "SRC 100702", privateTag: true, note: ""},
                {tag: "private-unknown-destination", call: {kind: kindPrivate, name: "", tg: "", id: 0, src: "4242", protocol: "NXDN"},
                    headline: "Private call", ids: "SRC 4242", privateTag: true, note: ""},
                {tag: "private-policy-target", call: {kind: kindPrivate, name: "", tg: "", id: 654321, src: "4242", protocol: "P25p1"},
                    headline: "ID 654321", ids: "SRC 4242", privateTag: true, note: ""},
                // A call no party named headlines its protocol; only TETRA, which names its parties, says so.
                {tag: "tetra-anonymous", call: {kind: kindVoice, protocol: "TETRA"},
                    headline: "TETRA call", ids: "", privateTag: false, note: "identity not decoded"},
                {tag: "tetra-anonymous-encrypted", call: {kind: kindVoice, protocol: "TETRA", enc: true},
                    headline: "TETRA call", ids: "", privateTag: false, note: "identity not decoded"},
                {tag: "provoice-anonymous", call: {kind: kindVoice, protocol: "ProVoice"},
                    headline: "ProVoice call", ids: "", privateTag: false, note: ""},
                {tag: "x2tdma-anonymous", call: {kind: kindVoice, protocol: "X2-TDMA"},
                    headline: "X2-TDMA call", ids: "", privateTag: false, note: ""},
                // A scan channel names the call's place, not its parties: still a TETRA call, heard on that channel.
                {tag: "tetra-anonymous-on-channel", call: {kind: kindVoice, name: "Site 1", protocol: "TETRA"}, channel: "Site 1",
                    headline: "TETRA call", ids: "", privateTag: false, note: "identity not decoded"},
                // Analog has no protocol label: its channel names its call, else
                // the mode it was heard in, "Analog" when that is not known (#667).
                {tag: "analog", call: {kind: kindVoice, name: "NFM"},
                    headline: "NFM", ids: "", privateTag: false, note: ""},
                {tag: "analog-am", call: {kind: kindVoice, name: "AM"},
                    headline: "AM", ids: "", privateTag: false, note: ""},
                {tag: "analog-unknown-mode", call: {kind: kindVoice, name: "Analog"},
                    headline: "Analog", ids: "", privateTag: false, note: ""}
            ];
        }
        function test_hero_words_the_call(data) {
            setCall(1, data.call);
            testContext.setMetric("slot1Channel", data.channel || "");
            testContext.setMetric("leadSlot", 1);
            compare(monitor.heroHeadline, data.headline);
            var ids = item("heroIds");
            compare(ids.text, data.ids);
            compare(ids.visible, data.ids.length > 0);
            var privateTag = item("heroPrivateTag");
            compare(privateTag.visible, data.privateTag);
            var note = item("heroIdentityNote");
            compare(note.visible, data.note.length > 0);
            if (data.note.length > 0)
                compare(note.text, data.note);
            compare(item("heroEncTag").visible, data.call.enc === true);
            if (data.channel) {
                var channel = item("heroChannel");
                verify(channel.visible, "the channel an unnamed call was heard on is shown");
                compare(channel.text, "· " + data.channel);
            }
            if (data.privateTag) {
                // PRIVATE first, then the talker.
                waitForRendering(monitor);
                verify(privateTag.x < ids.x, "the PRIVATE tag leads the subline");
            }
        }

        // Issue #802 B12: a call's target and source text come off the air or
        // from an imported alias, and the scan channel is a typed or imported
        // row name, so a "<b>" in them is drawn and measured as written.
        function verifyDrawnAsWritten(text, tag) {
            var mirror = Qt.createQmlObject("import QtQuick; Text { visible: false; textFormat: Text.PlainText }", root);
            mirror.font = text.font;
            mirror.text = text.text;
            var plainWidth = mirror.implicitWidth;
            mirror.destroy();
            verify(Math.abs(text.implicitWidth - plainWidth) <= 0.5, tag + " draws as written: " + text.implicitWidth + " vs " + plainWidth);
            compare(text.textFormat, Text.PlainText, tag + " is plain text");
        }
        function test_received_and_typed_names_draw_as_written() {
            setCall(1, {kind: kindGroup, name: "<b>Yard</b>", tg: "<b>KC1ABC", id: 0, src: "<b>N0CALL</b> (7)", protocol: "M17"});
            testContext.setMetric("slot1Channel", "<b>Yard</b>");
            testContext.setMetric("leadSlot", 1);
            var ids = item("heroIds");
            compare(ids.text, "TG <b>KC1ABC · SRC <b>N0CALL</b> (7)");
            verifyDrawnAsWritten(ids, "the hero's ids");
            setCall(1, {kind: kindGroup, name: "Fire Dispatch", tg: "100601", id: 100601, tgLabel: "Fire Dispatch", src: "100702", protocol: "DMR"});
            var channel = item("heroChannel");
            verify(channel.visible, "the channel is shown beside a named call");
            compare(channel.text, "· <b>Yard</b>");
            verifyDrawnAsWritten(channel, "the hero's channel");
        }
        // The saved names on the tuned channel are typed or imported; the live
        // pill, off a session, shows the host's status, which can be a start
        // failure naming a device or file.
        function test_tuned_names_and_status_draw_as_written() {
            var row = savedSystems.count;
            try {
                savedSystems.add({name: "<b>Dock</b>", sourceType: "usb", freqMhz: "851.5"});
                testContext.setMetric("centerFreqHz", 851500000);
                var names = item("monitorTunedNames");
                tryCompare(names, "text", "<b>Dock</b>");
                verifyDrawnAsWritten(names, "the tuned channel's names");
            } finally {
                savedSystems.remove(row);
                testContext.setMetric("centerFreqHz", 0);
            }
            compare(item("monitorLiveLabel").textFormat, Text.PlainText, "the live pill is plain text");
        }

        // The painted headline names the call to a screen reader through the
        // hero, whose name leads with it; the canvas is no node of its own, so
        // it is not read twice.
        function test_headline_has_an_accessible_name() {
            setCall(1, {kind: kindPrivate, name: "Dispatcher 7", tg: "2001234", id: 2001234, tgLabel: "Dispatcher 7", src: "100702", protocol: "TETRA"});
            testContext.setMetric("leadSlot", 1);
            var headline = item("heroHeadlineText");
            verify(headline.visible);
            verify(headline.Accessible.ignored, "the hero reads the headline");
            var hero = item("monitorHero");
            tryVerify(function () {
                return hero.Accessible.name.indexOf("Dispatcher 7") === 0;
            }, 1000, "the hero's name leads with the headline: " + hero.Accessible.name);
        }

        // A private call's target is a radio: Hold holds calls with that radio (the decoder's hold matches either party),
        // and Avoid / Lock out, which write a talkgroup row, are off. A talkgroup call keeps both.
        function test_private_call_actions() {
            testContext.setHostRunning(true);
            setCall(1, {kind: kindPrivate, tg: "2001234", id: 2001234, src: "100702", protocol: "DMR"});
            testContext.setMetric("leadSlot", 1);
            var hold = item("holdTalkgroupButton");
            var avoid = item("avoidButton");
            compare(hold.text, "Hold");
            compare(hold.accessibleName, "Hold calls with radio 2001234");
            verify(hold.enabled);
            verify(!avoid.enabled, "a private call has no talkgroup to lock out");
            compare(avoid.accessibleName, "A private call has no talkgroup to lock out");
            mouseClick(hold);
            compare(testContext.holdCalls(), 1);
            compare(testContext.lastHoldTg(), 2001234);
            // Shown held while the press waits: the next press releases, and is named so.
            compare(hold.accessibleName, "Release hold on 2001234");
            mouseClick(avoid);
            compare(testContext.lockoutSlotCalls(), 0);
            // The engine reads back the hold, then its release, ending the wait.
            testContext.setMetric("heldTg", 2001234);
            testContext.setMetric("heldTg", 0);
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, src: "100702", protocol: "DMR"});
            compare(hold.text, "Hold TG");
            compare(hold.accessibleName, "Hold this talkgroup");
            verify(avoid.enabled);
        }

        // The tag follows the incumbent ENC tag's metrics: same height, so the subline keeps its reserved height.
        function test_private_tag_matches_enc_tag_metrics() {
            setCall(1, {kind: kindPrivate, tg: "2001234", id: 2001234, src: "100702", protocol: "DMR", enc: true});
            testContext.setMetric("leadSlot", 1);
            waitForRendering(monitor);
            var privateTag = item("heroPrivateTag");
            var enc = item("heroEncTag");
            verify(privateTag.visible && enc.visible);
            compare(privateTag.height, enc.height);
            compare(privateTag.radius, enc.radius);
            verify(privateTag.y === enc.y);
        }

        // A long talker alias yields room to the tags rather than pushing them off the panel.
        function test_private_subline_fits_a_narrow_screen() {
            setCall(1, {kind: kindPrivate, tg: "2001234", id: 2001234, src: "County Fire and Rescue Dispatch North Zone (1234567)", protocol: "DMR", enc: true});
            testContext.setMetric("leadSlot", 1);
            root.width = 320;
            try {
                var ids = item("heroIds");
                var enc = item("heroEncTag");
                tryVerify(function () {
                    return ids.visible && ids.truncated && enc.visible && enc.x + enc.width <= ids.parent.width + 0.5
                            && ids.x >= item("heroPrivateTag").x + item("heroPrivateTag").width + ids.parent.spacing - 0.5;
                }, 5000, "the tags do not fit beside a long alias");
            } finally {
                root.width = 420;
            }
        }

        // On a phone-width strip the call's name keeps its width first (issue #901 B6), then the slot label, PRIVATE
        // and ENC follow while they fit, in that order: at 411 dp ENC gives way, at 360 dp PRIVATE too. The name is
        // never cut, every tag it lost is still heard (issue #782), and a tag returns with room.
        function test_strip_name_outranks_the_private_tag() {
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, src: "7001", protocol: "DMR"});
            setCall(2, {kind: kindPrivate, tg: "2001234", id: 2001234, src: "7001", protocol: "DMR", enc: true});
            testContext.setMetric("leadSlot", 1);
            try {
                var identity = item("otherSlotIdentity");
                var privateTag = item("otherPrivateTag");
                var enc = item("otherEncTag");
                root.width = 360;
                tryVerify(function () { return !privateTag.visible && !enc.visible; }, 5000, "the tags crowd the name");
                waitForRendering(monitor);
                compare(identity.text, "ID 2001234");
                verify(!identity.truncated, "the name is cut");
                // A screen reader still hears what kind of call it is.
                for (var word of ["PRIVATE", "ENC"])
                    verify(item("otherSlotNode").Accessible.name.indexOf(word) >= 0, "the hidden " + word + " is not read: " + item("otherSlotNode").Accessible.name);
                root.width = 411;
                tryVerify(function () { return privateTag.visible && !enc.visible; }, 5000, "PRIVATE does not return first");
                waitForRendering(monitor);
                verify(!identity.truncated, "the name is cut");
                verify(identity.x + identity.width <= privateTag.x + 0.5, "the identity runs under its PRIVATE tag");
                verify(item("otherSlotNode").Accessible.name.indexOf("ENC") >= 0, "the hidden ENC is not read: " + item("otherSlotNode").Accessible.name);
                root.width = 480;
                tryVerify(function () { return enc.visible; }, 5000, "ENC does not return with room");
                verify(privateTag.visible);
            } finally {
                root.width = 420;
            }
        }

        function test_strip_words_the_call_data() {
            return [
                {tag: "group", call: {kind: kindGroup, name: "Fireground", tg: "1234567", id: 1234567, src: "7001", protocol: "DMR"},
                    identity: "Fireground · TG 1234567", privateTag: false},
                {tag: "private-labelled", call: {kind: kindPrivate, name: "Dispatcher 7", tg: "2001234", id: 2001234, tgLabel: "Dispatcher 7", src: "7001", protocol: "DMR"},
                    identity: "Dispatcher 7", privateTag: true},
                {tag: "private-numeric", call: {kind: kindPrivate, name: "2001234", tg: "2001234", id: 2001234, src: "7001", protocol: "DMR"},
                    identity: "ID 2001234", privateTag: true},
                {tag: "private-unknown-destination", call: {kind: kindPrivate, src: "7001", protocol: "DMR"},
                    identity: "Private call", privateTag: true},
                {tag: "x2tdma-anonymous", call: {kind: kindVoice, protocol: "X2-TDMA"},
                    identity: "X2-TDMA call", privateTag: false}
            ];
        }
        function test_strip_words_the_call(data) {
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, src: "7001", protocol: "DMR"});
            setCall(2, data.call);
            testContext.setMetric("leadSlot", 1);
            var identity = item("otherSlotIdentity");
            verify(identity.visible);
            compare(identity.text, data.identity);
            var privateTag = item("otherPrivateTag");
            compare(privateTag.visible, data.privateTag);
            if (data.privateTag) {
                waitForRendering(monitor);
                verify(identity.x + identity.width <= privateTag.x + 0.5, "the strip's identity runs under its PRIVATE tag");
                verify(privateTag.x + privateTag.width <= item("otherSlotSkip").x + 0.5, "the PRIVATE tag runs under Skip");
            }
        }
    }
}
