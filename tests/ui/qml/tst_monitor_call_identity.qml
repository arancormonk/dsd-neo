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
        // What Skip and Lock out are refused for (dsd_app_call_action_refusal, MetricsModel::slot1SkipRefusal()).
        readonly property int refusedEnded: 1
        readonly property int refusedProtocol: 2
        readonly property int refusedNoTalkgroup: 3
        readonly property int refusedPrivate: 4
        readonly property int refusedCallsign: 5

        // One call on slot @p slot, with every field the hero and the strip read. The line is active unless
        // call.state says otherwise; Skip and Lock out act on the call's ID (Lock out on none for a private call),
        // unless call.skipTarget, lockoutTarget, skipRefusal or lockoutRefusal say what the decoder would.
        function setCall(slot, call) {
            var p = "slot" + slot;
            var id = call.id || 0;
            var lockout = call.kind === kindPrivate ? 0 : id;
            testContext.setMetric(p + "CallState", call.state !== undefined ? call.state : 2);
            testContext.setMetric(p + "SkipTarget", call.skipTarget !== undefined ? call.skipTarget : id);
            testContext.setMetric(p + "LockoutTarget", call.lockoutTarget !== undefined ? call.lockoutTarget : lockout);
            testContext.setMetric(p + "SkipRefusal", call.skipRefusal !== undefined ? call.skipRefusal : id > 0 ? 0 : refusedNoTalkgroup);
            testContext.setMetric(p + "LockoutRefusal", call.lockoutRefusal !== undefined ? call.lockoutRefusal
                : call.kind === kindPrivate ? refusedPrivate : id > 0 ? 0 : refusedNoTalkgroup);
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
                for (var number of ["SkipTarget", "LockoutTarget", "SkipRefusal", "LockoutRefusal"])
                    testContext.setMetric(p + number, 0);
            }
            item("otherSlotMenu").visible = false;
            testContext.setMetric("persistTgLockouts", true);
            testContext.setMetric("leadSlot", 0);
            testContext.setHostRunning(false);
            testContext.resetCommands();
        }

        // Neither an EDACS all-call nor a call to group 0 has a number: one following the other from the same radio is
        // still a step, heard at once, on the hero and on the second slot (issue #1009).
        function test_edacs_text_targets_are_speech_steps() {
            var groupZero = {kind: kindGroup, name: "Group 0", tg: "Group 0", id: 0, src: "1010", protocol: "ProVoice"};
            var allCall = {kind: kindGroup, name: "All call", tg: "All call", id: 0, src: "1010", protocol: "ProVoice"};
            setCall(1, groupZero);
            setCall(2, groupZero);
            testContext.setMetric("leadSlot", 1);
            var before = monitor.speechStep;
            setCall(1, allCall);
            verify(monitor.speechStep !== before, "the hero's change is a step");
            before = monitor.speechStep;
            setCall(2, allCall);
            verify(monitor.speechStep !== before, "the second slot's change is a step");
        }

        function test_hero_words_the_call_data() {
            return [
                // A talkgroup call is unchanged.
                {tag: "group", call: {kind: kindGroup, name: "Fire Dispatch", tg: "100601", id: 100601, tgLabel: "Fire Dispatch", src: "Engine 21 (100702)", protocol: "TETRA"},
                    headline: "Fire Dispatch", ids: "TG 100601 · SRC Engine 21 (100702)", privateTag: false, note: ""},
                {tag: "group-unlisted", call: {kind: kindGroup, name: "100601", tg: "100601", id: 100601, src: "100702", protocol: "TETRA"},
                    headline: "TG 100601", ids: "SRC 100702", privateTag: false, note: ""},
                // An EDACS all-call is to every radio: its name is no talkgroup's, and is said once (issue #1009).
                {tag: "edacs-all-call", call: {kind: kindGroup, name: "All call", tg: "All call", id: 0, src: "1010", protocol: "ProVoice"},
                    headline: "All call", ids: "SRC 1010", privateTag: false, note: ""},
                {tag: "edacs-group-zero", call: {kind: kindGroup, name: "Group 0", tg: "Group 0", id: 0, src: "1010", protocol: "EDACS"},
                    headline: "Group 0", ids: "SRC 1010", privateTag: false, note: ""},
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
                // DMR names its parties in its link control; a call whose IDs could not be read (an over-the-air
                // encrypted call, a missed header) says so, as TETRA does (issue #1036).
                {tag: "dmr-anonymous", call: {kind: kindVoice, protocol: "DMR"},
                    headline: "DMR call", ids: "", privateTag: false, note: "identity not decoded"},
                {tag: "dmr-anonymous-encrypted", call: {kind: kindVoice, protocol: "DMR", enc: true},
                    headline: "DMR call", ids: "", privateTag: false, note: "identity not decoded"},
                {tag: "dmr-anonymous-on-channel", call: {kind: kindVoice, name: "Site 1", protocol: "DMR"}, channel: "Site 1",
                    headline: "DMR call", ids: "", privateTag: false, note: "identity not decoded"},
                // A private call that named neither party: PRIVATE, and the note beside it.
                {tag: "dmr-private-anonymous", call: {kind: kindPrivate, protocol: "DMR"},
                    headline: "Private call", ids: "", privateTag: true, note: "identity not decoded"},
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
                // PRIVATE first, then the talker, or the note when no party decoded.
                waitForRendering(monitor);
                var next = ids.visible ? ids : note;
                verify(next.visible, "the subline has nothing after its PRIVATE tag");
                verify(privateTag.x < next.x, "the PRIVATE tag leads the subline");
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

        // The hero reads the note with the headline; once the call's link control names it (late entry), the call is
        // headlined by its talkgroup and the note goes (issue #1036).
        function test_dmr_note_is_heard_and_goes_with_identity() {
            setCall(1, {kind: kindVoice, protocol: "DMR"});
            testContext.setMetric("leadSlot", 1);
            var hero = item("monitorHero");
            tryVerify(function () {
                return hero.Accessible.name.indexOf("DMR call, identity not decoded") === 0;
            }, 1000, "the hero's name: " + hero.Accessible.name);
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, src: "7001", protocol: "DMR"});
            compare(monitor.heroHeadline, "Dispatch");
            verify(!item("heroIdentityNote").visible);
            tryVerify(function () { return hero.Accessible.name.indexOf("identity not decoded") < 0; }, 1000,
                      "the note is still heard: " + hero.Accessible.name);
        }

        // The strip names such a call by its protocol, and reads it so (control: no strip wording changed).
        function test_strip_reads_an_anonymous_dmr_call() {
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, src: "7001", protocol: "DMR"});
            setCall(2, {kind: kindVoice, protocol: "DMR"});
            testContext.setMetric("leadSlot", 1);
            compare(item("otherSlotNode").Accessible.name, "SLOT 2, DMR call");
        }

        // Skip and Avoid TG / Lock out are offered only where the decoder's command acts (issue #1036 B1): a call with
        // no talkgroup number, an EDACS or ProVoice call and an ended call disable both, each naming its own action and
        // why, and neither a tap nor an accessible press sends anything.
        function test_hero_actions_refused_data() {
            return [
                {tag: "no-talkgroup", call: {kind: kindVoice, protocol: "DMR"},
                    skip: "Cannot skip: the call has no talkgroup number", lockout: "the call has no talkgroup number"},
                {tag: "protocol", call: {kind: kindGroup, name: "654", tg: "654", id: 654, protocol: "EDACS", skipTarget: 0, lockoutTarget: 0,
                    skipRefusal: refusedProtocol, lockoutRefusal: refusedProtocol},
                    skip: "Cannot skip: EDACS and ProVoice calls have no skip", lockout: "EDACS and ProVoice calls have no lockout"},
                // An M17 call's number is its encoded destination: a short callsign's is 100, also a talkgroup's.
                {tag: "callsign", call: {kind: kindGroup, name: "KC1ABC", tg: "KC1ABC", id: 100, protocol: "M17", skipTarget: 0, lockoutTarget: 0,
                    skipRefusal: refusedCallsign, lockoutRefusal: refusedCallsign},
                    skip: "Cannot skip: the call is addressed by callsign", lockout: "the call is addressed by callsign"},
                // A call -r plays from a file: the decoder takes no action on it (issue #1093).
                {tag: "file", call: {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR", skipTarget: 0, lockoutTarget: 0,
                    skipRefusal: 6, lockoutRefusal: 6},
                    skip: "Cannot skip: the call plays from a file", lockout: "the call plays from a file"},
                {tag: "ended", call: {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR", state: 3, skipTarget: 0,
                    lockoutTarget: 0, skipRefusal: refusedEnded, lockoutRefusal: refusedEnded},
                    skip: "Cannot skip: the call has ended", lockout: "the call has ended"}
            ];
        }
        function test_hero_actions_refused(data) {
            testContext.setHostRunning(true);
            setCall(1, data.call);
            testContext.setMetric("leadSlot", 1);
            var skip = item("skipButton");
            var avoid = item("avoidButton");
            for (var persist of [true, false]) {
                testContext.setMetric("persistTgLockouts", persist);
                verify(!skip.enabled, "Skip is offered");
                verify(!avoid.enabled, "Avoid is offered");
                compare(skip.accessibleName, data.skip);
                compare(avoid.accessibleName, (persist ? "Cannot lock out: " : "Cannot avoid: ") + data.lockout);
                verify(skip.accessibleName !== avoid.accessibleName, "the two disabled buttons read the same");
                waitForRendering(monitor);
                mouseClick(skip);
                mouseClick(avoid);
                skip.activate();
                avoid.activate();
            }
            compare(testContext.skipSlotCalls(), 0);
            compare(testContext.lockoutSlotCalls(), 0);
            // A call they act on offers both again.
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR"});
            verify(skip.enabled && avoid.enabled);
            compare(skip.accessibleName, "Skip this call");
            compare(avoid.accessibleName, "Avoid talkgroup for this session");
        }

        // One slot's readings as one publication would carry them (the same keys setCall() sets), for publishMetrics().
        function callReadings(slot, call, into) {
            var p = "slot" + slot;
            var id = call.id || 0;
            into[p + "CallState"] = call.state !== undefined ? call.state : 2;
            into[p + "CallKind"] = call.kind;
            into[p + "CallName"] = call.name || "";
            into[p + "TgText"] = call.tg || "";
            into[p + "TgId"] = id;
            into[p + "HoldId"] = id;
            into[p + "SrcText"] = call.src || "";
            into[p + "ProtocolLabel"] = call.protocol || "";
            into[p + "SkipTarget"] = call.skipTarget !== undefined ? call.skipTarget : id;
            into[p + "LockoutTarget"] = call.lockoutTarget !== undefined ? call.lockoutTarget : id;
            into[p + "SkipRefusal"] = call.skipRefusal !== undefined ? call.skipRefusal : id > 0 ? 0 : refusedNoTalkgroup;
            into[p + "LockoutRefusal"] = call.lockoutRefusal !== undefined ? call.lockoutRefusal : id > 0 ? 0 : refusedNoTalkgroup;
            return into;
        }
        function publicationOrder(values) {
            var order = [];
            for (var slot of [1, 2])
                for (var key in values)
                    if (key.indexOf("slot" + slot) === 0)
                        order.push(key);
            if (values.leadSlot !== undefined)
                order.push("leadSlot");
            return order;
        }
        // Every name an action's accessible name takes, from now on.
        function recordNames(action) {
            var names = [];
            action.Accessible.nameChanged.connect(function () { names.push(action.Accessible.name); });
            return names;
        }

        // An action names the call it acts on from one reading of the lead and that slot (issue #1036): within one
        // publication it never takes a name that mixes the old lead with the new call, or the reverse, which TalkBack
        // would speak on a focused control.
        function test_action_names_follow_one_publication() {
            testContext.setHostRunning(true);
            // An earlier anonymous call on slot 1 while a named call on slot 2 leads; slot 1 gains its identity and,
            // earlier, takes the lead: the strip goes from slot 1's refusal to slot 2's Skip.
            setCall(1, {kind: kindVoice, protocol: "DMR"});
            setCall(2, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR"});
            testContext.setMetric("leadSlot", 2);
            var strip = item("otherSlotSkip");
            compare(strip.accessibleName, "Cannot skip on slot 1: the call has no talkgroup number");
            var stripNames = recordNames(strip);
            var values = callReadings(1, {kind: kindGroup, name: "Fireground", tg: "4101", id: 4101, protocol: "DMR"}, {});
            values.leadSlot = 1;
            testContext.publishMetrics(values, publicationOrder(values));
            compare(strip.accessibleName, "Skip this call on slot 2");
            for (var name of stripNames)
                verify(name === "Skip this call on slot 2" || name === "", "the strip's Skip was named " + name);

            // The named lead ends: the anonymous companion leads, and the hero's actions go straight to its refusal.
            // The strip, now slot 1's ended call, goes away unnamed: it never refuses for the slot it no longer shows.
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR"});
            setCall(2, {kind: kindVoice, protocol: "DMR"});
            testContext.setMetric("leadSlot", 1);
            var skip = item("skipButton");
            var avoid = item("avoidButton");
            compare(skip.accessibleName, "Skip this call");
            compare(strip.accessibleName, "Cannot skip on slot 2: the call has no talkgroup number");
            var skipNames = recordNames(skip);
            var avoidNames = recordNames(avoid);
            var goneStripNames = recordNames(strip);
            values = callReadings(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR", state: 3,
                                      skipTarget: 0, lockoutTarget: 0, skipRefusal: refusedEnded, lockoutRefusal: refusedEnded}, {});
            // Slot 2's call goes on in the same publication (its elapsed seconds advance), so its readings signal too,
            // before the lead's.
            callReadings(2, {kind: kindVoice, protocol: "DMR"}, values);
            values.slot2CallSeconds = 3;
            values.leadSlot = 2;
            testContext.publishMetrics(values, publicationOrder(values));
            compare(skip.accessibleName, "Cannot skip: the call has no talkgroup number");
            compare(avoid.accessibleName, "Cannot lock out: the call has no talkgroup number");
            for (var heard of skipNames.concat(avoidNames))
                verify(heard.indexOf("ended") < 0, "a hero action was named " + heard);
            compare(strip.accessibleName, "");
            for (var gone of goneStripNames)
                compare(gone, "", "the disappearing strip's Skip was named " + gone);
        }

        // The strip decides by the decoder's targets, never by the shown number: an M17 address encoding to 100 and an
        // EDACS talkgroup 654 refuse both actions with their own reasons; a private companion with a radio target is
        // skipped but not locked out.
        function test_strip_refuses_nonzero_unactionable_ids_data() {
            return [
                {tag: "m17-callsign", call: {kind: kindGroup, name: "KC1ABC", tg: "KC1ABC", id: 100, protocol: "M17", skipTarget: 0, lockoutTarget: 0,
                    skipRefusal: refusedCallsign, lockoutRefusal: refusedCallsign},
                    skip: "Cannot skip on slot 2: the call is addressed by callsign", lockout: "Cannot lock out on slot 2: the call is addressed by callsign"},
                {tag: "edacs", call: {kind: kindGroup, name: "654", tg: "654", id: 654, protocol: "EDACS", skipTarget: 0, lockoutTarget: 0,
                    skipRefusal: refusedProtocol, lockoutRefusal: refusedProtocol},
                    skip: "Cannot skip on slot 2: EDACS and ProVoice calls have no skip", lockout: "Cannot lock out on slot 2: EDACS and ProVoice calls have no lockout"},
                {tag: "private", call: {kind: kindPrivate, tg: "2001234", id: 2001234, src: "7001", protocol: "DMR"},
                    skip: "", lockout: "A private call has no talkgroup to lock out"}
            ];
        }
        function test_strip_refuses_nonzero_unactionable_ids(data) {
            testContext.setHostRunning(true);
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR"});
            setCall(2, data.call);
            testContext.setMetric("leadSlot", 1);
            var skip = item("otherSlotSkip");
            verify(skip.visible);
            waitForRendering(monitor);
            if (data.skip.length > 0) {
                verify(!skip.enabled, "the strip offers Skip");
                compare(skip.accessibleName, data.skip);
                mouseClick(skip);
                compare(testContext.skipSlotCalls(), 0);
            } else {
                verify(skip.enabled, "the strip refuses Skip of a call it can skip");
                compare(skip.accessibleName, "Skip this call on slot 2");
                mouseClick(skip);
                compare(testContext.skipSlotCalls(), 1);
                compare(testContext.lastSkipSlot(), 1);
            }
            mouseClick(item("otherSlotMore"));
            var menu = item("otherSlotMenu");
            tryCompare(menu, "visible", true);
            waitForRendering(monitor);
            verify(!item("otherSlotAvoid").enabled, "the strip's menu offers Lock out");
            compare(item("actionMenuDescription1").text, data.lockout);
            menu.activate(1);
            compare(testContext.lockoutSlotCalls(), 0);
        }

        // Two calls no party named, one on each slot: the hero's and the strip's disabled Skip each say which slot is
        // refused, so a screen reader can tell the two apart.
        function test_two_anonymous_slots_name_their_skip_apart() {
            testContext.setHostRunning(true);
            setCall(1, {kind: kindVoice, protocol: "DMR"});
            setCall(2, {kind: kindVoice, protocol: "DMR"});
            testContext.setMetric("leadSlot", 1);
            var hero = item("skipButton");
            var strip = item("otherSlotSkip");
            verify(!hero.enabled && !strip.enabled);
            compare(hero.accessibleName, "Cannot skip: the call has no talkgroup number");
            compare(strip.accessibleName, "Cannot skip on slot 2: the call has no talkgroup number");
            verify(hero.Accessible.name !== strip.Accessible.name, "the two disabled Skip buttons read the same");
        }

        // The strip's Skip and its menu's Avoid follow the same rule on an active companion call; when that call ends
        // the strip goes idle, its Skip hidden and out of the accessibility tree, and an open menu closes. The menu's
        // refusal names the action as its row reads, saved Lock out or session-only Avoid TG, and the slot.
        function test_strip_actions_refused_data() {
            return [
                {tag: "lock-out", persist: true, reason: "Cannot lock out on slot 2: the call has no talkgroup number"},
                {tag: "avoid", persist: false, reason: "Cannot avoid on slot 2: the call has no talkgroup number"}
            ];
        }
        function test_strip_actions_refused(data) {
            testContext.setHostRunning(true);
            testContext.setMetric("persistTgLockouts", data.persist);
            setCall(1, {kind: kindGroup, name: "Dispatch", tg: "456", id: 456, protocol: "DMR"});
            setCall(2, {kind: kindVoice, protocol: "DMR"});
            testContext.setMetric("leadSlot", 1);
            var skip = item("otherSlotSkip");
            verify(skip.visible);
            verify(!skip.enabled, "the strip offers Skip");
            compare(skip.accessibleName, "Cannot skip on slot 2: the call has no talkgroup number");
            waitForRendering(monitor);
            mouseClick(skip);
            skip.activate();
            compare(testContext.skipSlotCalls(), 0);

            var more = item("otherSlotMore");
            verify(more.enabled);
            mouseClick(more);
            var menu = item("otherSlotMenu");
            tryCompare(menu, "visible", true);
            waitForRendering(monitor);
            verify(!item("otherSlotAvoid").enabled, "the strip's menu offers Avoid");
            compare(item("actionMenuDescription1").text, data.reason);
            menu.activate(1);
            compare(testContext.lockoutSlotCalls(), 0);

            // The companion's reason changes with no ID, kind or target changing (an anonymous ProVoice call in its
            // place): the menu closes rather than speak the old reason.
            testContext.setMetric("slot2LockoutRefusal", refusedProtocol);
            tryCompare(menu, "visible", false);
            testContext.setMetric("slot2LockoutRefusal", refusedNoTalkgroup);
            mouseClick(more);
            tryCompare(menu, "visible", true);

            testContext.setMetric("slot2CallState", 3);
            tryCompare(menu, "visible", false);
            compare(item("otherSlotLabel").text, "SLOT 2 · idle");
            verify(!skip.visible);
            verify(skip.Accessible.ignored);
            compare(testContext.skipSlotCalls(), 0);
            compare(testContext.lockoutSlotCalls(), 0);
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
                {tag: "group-unlisted", call: {kind: kindGroup, name: "1234567", tg: "1234567", id: 1234567, src: "7001", protocol: "DMR"},
                    identity: "TG 1234567", privateTag: false},
                {tag: "edacs-all-call", call: {kind: kindGroup, name: "All call", tg: "All call", id: 0, src: "1010", protocol: "EDACS"},
                    identity: "All call", privateTag: false},
                {tag: "private-labelled", call: {kind: kindPrivate, name: "Dispatcher 7", tg: "2001234", id: 2001234, tgLabel: "Dispatcher 7", src: "7001", protocol: "DMR"},
                    identity: "Dispatcher 7", privateTag: true},
                {tag: "private-numeric", call: {kind: kindPrivate, name: "2001234", tg: "2001234", id: 2001234, src: "7001", protocol: "DMR"},
                    identity: "ID 2001234", privateTag: true},
                {tag: "private-unknown-destination", call: {kind: kindPrivate, src: "7001", protocol: "DMR"},
                    identity: "Private call", privateTag: true},
                {tag: "x2tdma-anonymous", call: {kind: kindVoice, protocol: "X2-TDMA"},
                    identity: "X2-TDMA call", privateTag: false},
                {tag: "dmr-anonymous", call: {kind: kindVoice, protocol: "DMR"},
                    identity: "DMR call", privateTag: false}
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
