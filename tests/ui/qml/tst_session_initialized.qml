// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest

Item {
    id: testRoot
    width: 420
    height: 900
    property var app: null
    SignalSpy {
        id: recencyWrites
        target: savedSystems
        signalName: "dataChanged"
    }
    // Pointed at prefs by init(), once prefs is the real AppPrefs. Bound to
    // prefs, they followed it to the fixture's plain map between cases, which
    // has no such signals ("Signal '…' not found").
    SignalSpy {
        id: kindWrites
        signalName: "lastStartedKindChanged"
    }
    SignalSpy {
        id: uidWrites
        signalName: "lastStartedUidChanged"
    }
    TestCase {
        name: "SessionInitializedBookkeeping"
        when: windowShown
        function initTestCase() {
            testContext.useLifecycleHost(true, true);
            var mainQml = testContext.androidMainQml();
            verify(mainQml.length > 0,
                   "androidMainQml() requires readable Main.qml with exactly one Qt.platform.os occurrence");
            app = Qt.createQmlObject(mainQml, testRoot, uiDir + "/Main.qml");
            verify(app !== null, "Failed to create the Android Main.qml test fixture");
        }
        function init() {
            testContext.useLifecycleHost(true, true);
            kindWrites.target = prefs;
            uidWrites.target = prefs;
            testContext.setNotificationPermissionNeeded(false);
            prefs.backgroundListening = true;
            prefs.notificationExplained = false;
            while (savedSystems.count > 0)
                savedSystems.remove(0);
            prefs.lastStartedKind = "";
            prefs.lastStartedUid = "";
            savedSystems.add({
                name: "First",
                sourceType: "rtltcp",
                host: "127.0.0.1",
                port: 1234,
                freqMhz: "851.5"
            });
            savedSystems.add({
                name: "Second",
                sourceType: "rtltcp",
                host: "127.0.0.1",
                port: 1234,
                freqMhz: "852.5"
            });
            verify(recencyWrites.valid && kindWrites.valid && uidWrites.valid);
            recencyWrites.clear();
            kindWrites.clear();
            uidWrites.clear();
        }
        function cleanup() {
            findChild(app, "notificationExplanation").visible = false;
            prefs.notificationExplained = true;
            prefs.backgroundListening = true;
            testContext.setNotificationPermissionNeeded(false);
            kindWrites.target = null;
            uidWrites.target = null;
            testContext.useLifecycleHost(false);
            while (savedSystems.count > 0)
                savedSystems.remove(0);
        }
        function test_notification_explanation_gate_data() {
            return [
                { tag: "permission-needed", needed: true, explained: false, background: true, shown: true },
                { tag: "permission-granted-or-pre-33", needed: false, explained: false, background: true, shown: false },
                { tag: "already-explained", needed: true, explained: true, background: true, shown: false },
                { tag: "background-off", needed: true, explained: false, background: false, shown: false }
            ];
        }
        function test_notification_explanation_gate(data) {
            testContext.setNotificationPermissionNeeded(data.needed);
            compare(decoderHost.notificationPermissionNeeded, data.needed);
            prefs.notificationExplained = data.explained;
            prefs.backgroundListening = data.background;
            app.startSystem(0);
            var explanation = findChild(app, "notificationExplanation");
            verify(explanation !== null);
            verify(!explanation.visible, "wait for successful initialization");
            testContext.emitSessionInitialized();
            compare(explanation.visible, data.shown);
            compare(prefs.notificationExplained, data.explained, "checking permission must not mark it explained");
            verifyRecencyWrites(1);
        }
        function test_permission_granted_before_later_session() {
            testContext.setNotificationPermissionNeeded(true);
            app.startSystem(0);
            testContext.emitSessionInitialized();
            var explanation = findChild(app, "notificationExplanation");
            verify(explanation.visible);
            explanation.visible = false;
            decoderHost.stop();
            testContext.setNotificationPermissionNeeded(false);
            compare(decoderHost.notificationPermissionNeeded, false);
            // Leave the explanation preference false to exercise the permission
            // refresh independently of the sheet's once-explained behaviour.
            compare(prefs.notificationExplained, false);
            app.startSystem(0);
            testContext.emitSessionInitialized();
            verify(!explanation.visible);
            compare(prefs.notificationExplained, false);
        }
        function test_invalid_saved_system_error_sentences_data() {
            return [
                {
                    tag: "frequency",
                    fields: {
                        freqMhz: "invalid"
                    },
                    sentence: "“First” has no valid frequency. Edit the source to correct it."
                },
                {
                    tag: "ppm",
                    fields: {
                        ppm: "invalid"
                    },
                    sentence: "“First” has an invalid PPM correction. Edit the source to correct it."
                },
                {
                    tag: "basic",
                    fields: {
                        encKeyType: "basic",
                        encKeyValue: "invalid"
                    }
                },
                {
                    tag: "hex",
                    fields: {
                        encKeyType: "hex",
                        encKeyValue: "invalid"
                    }
                },
                {
                    tag: "rc4",
                    fields: {
                        encKeyType: "rc4",
                        encKeyValue: "invalid"
                    }
                },
                {
                    tag: "scrambler",
                    fields: {
                        encKeyType: "scrambler",
                        encKeyValue: "invalid"
                    }
                },
                {
                    tag: "key-type",
                    fields: {
                        encKeyType: "unknown",
                        encKeyValue: "invalid"
                    }
                },
                {
                    tag: "key-conflict",
                    fields: {
                        encKeyType: "basic",
                        encKeyValue: "0",
                        keyCsvPath: "keys.csv"
                    }
                },
                {
                    tag: "force-mode",
                    fields: {
                        encForceKey: 3
                    }
                },
                {
                    tag: "am-needs-radio",
                    fields: {
                        sourceType: "tcp",
                        decodeFlag: "-fM"
                    },
                    sentence: "“First” decodes AM, which needs a radio source: network and file audio arrives already demodulated. Edit the source to correct it."
                },
                {
                    tag: "tetra-needs-iq",
                    fields: {
                        sourceType: "tcp",
                        decodeFlag: "-fT"
                    },
                    sentence: "“First” decodes TETRA, which needs a radio source or a symbol capture (.bin): network audio and audio files arrive already demodulated. Edit the source to correct it."
                },
                {
                    // Issue #806: an Airspy decodes TETRA at 72 kHz, so off it
                    // the start names the bandwidth, as on USB and rtl_tcp.
                    tag: "tetra-rate-airspy",
                    fields: {
                        sourceType: "airspy",
                        decodeFlag: "-fT",
                        bandwidthKhz: 48
                    },
                    sentence: "“First” decodes TETRA, which needs a bandwidth of 72 kHz. Set the source's bandwidth to 72 kHz, or choose App default."
                },
                {
                    // Issue #803 (D-B2): an rtl_tcp radio decodes TETRA only at 72 kHz.
                    tag: "tetra-rate-bandwidth",
                    fields: {
                        decodeFlag: "-fT",
                        bandwidthKhz: 48
                    },
                    sentence: "“First” decodes TETRA, which needs a bandwidth of 72 kHz. Set the source's bandwidth to 72 kHz, or choose App default."
                },
                {
                    // Issue #580: a restored replay system, here a TETRA one, has no recording yet.
                    tag: "recording-missing",
                    fields: {
                        sourceType: "file",
                        filePath: "",
                        decodeFlag: "-fT"
                    },
                    sentence: "The recording for “First” is missing. Edit the system and choose its recording again."
                },
                {
                    tag: "am-bandwidth",
                    fields: {
                        decodeFlag: "-fM",
                        bandwidthKhz: 6
                    },
                    sentence: "“First” decodes AM, whose 6 kHz channel needs a DSP bandwidth of 8 kHz or more. Set the source's bandwidth, or the default bandwidth in Settings, to 8, 12, 16, 24, 48 or 72 kHz."
                }
            ];
        }
        function test_invalid_saved_system_error_sentences(data) {
            savedSystems.update(0, data.fields);
            var uid = savedSystems.get(0).uid;
            app.startSystem(0);
            compare(app.startError, data.sentence || "“First” has an invalid decryption configuration. Edit the source to correct it.");
            compare(decoderHost.running, false);
            compare(savedSystems.getByUid(uid).lastHeard, 0);
            compare(prefs.lastStartedUid, "");
        }
        // A decryption profile whose key file is gone: the start says so,
        // with the profile's own repair, not the source's.
        function test_unusable_profile_start_error() {
            var keys = testContext.writeFixtureCsv("start-profile-keys.csv", "1,0123456789\n");
            verify(keys.length > 0);
            verify(decryptionProfiles.saveProfile({
                uid: "start-keys-gone",
                label: "Keys gone",
                protocol: "p25",
                mode: "automatic",
                keySource: "csv",
                legacyCsvPath: keys,
                legacyCsvHex: true
            }).ok);
            savedSystems.update(0, {
                decryptionProfileUid: "start-keys-gone"
            });
            verify(testContext.blockPath(keys, true));
            app.startSystem(0);
            verify(testContext.blockPath(keys, false));
            compare(app.startError, "“First” cannot start: A profile file is missing or cannot be read. Edit the profile and reselect its key source.");
            compare(decoderHost.running, false);
            savedSystems.update(0, {
                decryptionProfileUid: "",
                encKeyType: "basic",
                encKeyValue: "invalid"
            });
            verify(decryptionProfiles.removeProfile("start-keys-gone").ok);
            // Any other encryption refusal keeps the source's wording.
            app.startSystem(0);
            compare(app.startError, "“First” has an invalid decryption configuration. Edit the source to correct it.");
        }
        // Issue #524: an AM system whose own bandwidth is unset runs at the app-wide
        // default, which a change in Settings can move below what AM filters.
        function test_am_bandwidth_from_the_app_default() {
            var saved = prefs.bandwidthKhz;
            prefs.bandwidthKhz = 6;
            savedSystems.update(0, {
                decodeFlag: "-fM"
            });
            app.startSystem(0);
            prefs.bandwidthKhz = saved;
            compare(app.startError, "“First” decodes AM, whose 6 kHz channel needs a DSP bandwidth of 8 kHz or more. Set the source's bandwidth, or the default bandwidth in Settings, to 8, 12, 16, 24, 48 or 72 kHz.");
            compare(decoderHost.running, false);
        }
        function test_only_initialized_session_updates_recency() {
            var uid = savedSystems.get(1).uid;
            app.startSystem(1);
            compare(savedSystems.getByUid(uid).lastHeard, 0);
            compare(prefs.lastStartedKind, "");
            // The engine can still be initializing while the list is edited.
            savedSystems.remove(0);
            testContext.emitSessionInitialized();
            verify(savedSystems.getByUid(uid).lastHeard > 0);
            compare(prefs.lastStartedKind, "saved");
            compare(prefs.lastStartedUid, uid);
        }
        function test_prohibited_extra_option_message_data() {
            return [
                {
                    tag: "key display",
                    token: "--show-keys"
                },
                {
                    tag: "grouped input",
                    token: "-Fiother-input"
                },
                {
                    tag: "grouped trunking",
                    token: "-FTZ"
                }
            ];
        }
        function test_prohibited_extra_option_message(data) {
            var sys = savedSystems.get(0);
            sys.extraArgs = data.token;
            app.startWithMap(sys, 0);
            verify(app.startError.indexOf("prohibited extra option") >= 0);
            verify(app.startError.indexOf("each short option separately") >= 0);
            verify(app.startError.indexOf(sys.extraArgs) < 0);
            verify(app.startError.indexOf("PPM") < 0);
            compare(savedSystems.get(0).lastHeard, 0);
        }
        function test_late_initialization_after_grace_failure() {
            app.startSystem(0);
            verify(decoderHost.running);
            testContext.setLifecyclePhase(4);
            compare(savedSystems.get(0).lastHeard, 0);
            testContext.setLifecyclePhase(2);
            verifyRecencyWrites(0);
            testContext.emitSessionInitialized();
            verifyRecencyWrites(1);
        }
        function runningAtStartCases() {
            return [
                {
                    tag: "running-edge",
                    runningAtStart: false
                },
                {
                    tag: "running-on-return",
                    runningAtStart: true
                }
            ];
        }
        function verifyRecencyWrites(count) {
            compare(recencyWrites.count, count);
            compare(kindWrites.count, count);
            compare(uidWrites.count, count);
            if (count === 0) {
                compare(savedSystems.get(0).lastHeard, 0);
                compare(prefs.lastStartedKind, "");
                compare(prefs.lastStartedUid, "");
            } else {
                verify(savedSystems.get(0).lastHeard > 0);
                compare(prefs.lastStartedKind, "saved");
                compare(prefs.lastStartedUid, savedSystems.get(0).uid);
            }
        }
        function startRunningHost(signalsInitialized, data) {
            testContext.useLifecycleHost(true, signalsInitialized, data.runningAtStart);
            compare(decoderHost.signalsSessionInitialized, signalsInitialized);
            app.startSystem(0);
            verify(decoderHost.running);
            verify(app.sessionSystem !== null);
            if (!data.runningAtStart)
                testContext.setLifecyclePhase(2);
        }
        function test_signaling_host_running_before_failed_initialization_data() {
            return runningAtStartCases();
        }
        function test_signaling_host_running_before_failed_initialization(data) {
            startRunningHost(true, data);
            verifyRecencyWrites(0);
            testContext.setLifecyclePhase(4);
            verifyRecencyWrites(0);
            decoderHost.stop();
            verifyRecencyWrites(0);
        }
        function test_signaling_host_waits_for_successful_initialization_data() {
            return runningAtStartCases();
        }
        function test_signaling_host_waits_for_successful_initialization(data) {
            startRunningHost(true, data);
            verifyRecencyWrites(0);
            testContext.emitSessionInitialized();
            verifyRecencyWrites(1);
            testContext.setLifecyclePhase(2);
            testContext.emitSessionInitialized();
            verifyRecencyWrites(1);
        }
        function test_running_host_without_initialization_signal_data() {
            return runningAtStartCases();
        }
        function test_running_host_without_initialization_signal(data) {
            startRunningHost(false, data);
            verifyRecencyWrites(1);
            testContext.setLifecyclePhase(2);
            verifyRecencyWrites(1);
        }
        function test_failed_start_does_not_update_recency() {
            app.startSystem(0);
            verify(decoderHost.running);
            decoderHost.stop();
            compare(savedSystems.get(0).lastHeard, 0);
            compare(prefs.lastStartedUid, "");
        }
    }
}
