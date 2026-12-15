// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Window
import QtTest
import "../../../src/ui/qt/qml" as Ui
import "../../../src/ui/qt/qml/Util.js" as Util

// Tap-to-tune is the one thing on this screen that moves hardware, and the two
// ways it can be wrong are both invisible to a C++ model test: a tap could map
// to the wrong frequency, or the trunking gate could be bound to something that
// never goes false. Both live in binding expressions and handler wiring.
Item {
    id: root

    width: 420
    height: 900

    Loader {
        id: screenLoader

        anchors.fill: parent
        source: uiDir + "/SpectrumScreen.qml"
    }

    TestCase {
        id: tc

        name: "SpectrumScreenTapToTune"
        when: windowShown

        property var area: null

        function initTestCase() {
            verify(screenLoader.item !== null, "SpectrumScreen.qml failed to load")
            tc.area = findChild(screenLoader.item, "spectrumTapArea")
            verify(tc.area !== null, "the gesture area is missing")
        }

        function init() {
            testContext.resetCommands()
            testContext.setMetric("tunerControlled",false)
            testContext.setMetric("trunkingEnabled",false)
            testContext.setMetric("scannerMode",false)
            testContext.setMetric("replayInput",false)
            testContext.setMetric("syncedHere",false)
            // Most cases are about what exploring can do; the screen defaults to
            // the other intent, where none of it is available.
            screenLoader.item.exploring = true
            screenLoader.item.hint = ""
            // The screen switches production on for itself; wait for the first frame.
            tryVerify(function () { return spectrum.hasData }, 5000,
                      "no spectrum frame arrived")
            spectrum.resetView()
        }

        // x of a frequency in the current view, in the gesture area's coordinates.
        function xOf(hz) {
            return ((hz - spectrum.viewLowHz) / spectrum.viewSpanHz) * tc.area.width
        }

        function test_01_the_screen_reads_the_tuned_frequency() {
            var readout = findChild(screenLoader.item, "spectrumCenterReadout")
            verify(readout !== null, "the frequency readout is missing")
            compare(readout.text, (spectrum.centerFreqHz / 1.0e6).toFixed(4) + " MHz")
        }

        // The readout is never elided, so at large text on a narrow phone the
        // status pill has to make room rather than sit on top of the digits.
        function test_01b_the_status_pill_never_covers_the_readout() {
            var screen = screenLoader.item
            var readout = findChild(screen, "spectrumCenterReadout")
            var pill = findChild(screen, "spectrumStatusPill")
            var widths = [360, 420]
            var scales = [1.0, 1.3, 1.6]
            for (var w = 0; w < widths.length; w++) {
                root.width = widths[w]
                for (var s = 0; s < scales.length; s++) {
                    Ui.Theme.fontScale = scales[s]
                    // The strip's rows move over more than one polish pass after a
                    // width or text-size change: judge the layout once it settles.
                    tryVerify(function () {
                        var r = readout.mapToItem(screen, 0, 0)
                        var p = pill.mapToItem(screen, 0, 0)
                        return r.x + readout.width <= p.x || p.y >= r.y + readout.height
                    }, 2000, "the pill covers the readout at " + widths[w] + " px, scale " + scales[s])
                    var r = readout.mapToItem(screen, 0, 0)
                    var p = pill.mapToItem(screen, 0, 0)
                    verify(p.x + pill.width <= screen.width, "the pill runs off screen at " + widths[w] + " px, scale " + scales[s])
                    verify(r.x + readout.width <= screen.width, "the readout runs off screen")
                }
            }
            root.width = 420
            Ui.Theme.resetFontScale()
        }

        // A fingertip is far wider than a channel, so a tap that lands near a
        // signal has to mean that signal. 18 kHz off is well inside the 25 kHz
        // snap window at 1x, and far enough out that a tap taken literally would
        // land a dozen bins away.
        function test_02_a_tap_beside_a_signal_snaps_onto_it() {
            var peak = testContext.spectrumPeakHz()
            mouseClick(tc.area, tc.xOf(peak - 18000), tc.area.height * 0.75)

            tryVerify(function () { return testContext.manualTuneCalls() === 1 }, 5000,
                      "the tap did not ask for a tune")
            var asked = testContext.lastManualTuneHz()
            // One bin of slack (1.5 kHz at this span) and no more.
            verify(Math.abs(asked - peak) <= 1500,
                   "tuned to " + asked + " but the peak is at " + peak)
        }

        // ...and the snap is a window, not a magnet. A tap on empty spectrum
        // must tune where the finger went down, or a deliberate move to a quiet
        // channel would be dragged back to whatever was loudest nearby.
        function test_02b_a_tap_far_from_a_signal_stays_where_it_landed() {
            var peak = testContext.spectrumPeakHz()
            var quiet = peak - 200000
            mouseClick(tc.area, tc.xOf(quiet), tc.area.height * 0.75)

            tryVerify(function () { return testContext.manualTuneCalls() === 1 }, 5000,
                      "the tap did not ask for a tune")
            var asked = testContext.lastManualTuneHz()
            verify(Math.abs(asked - quiet) <= 4000,
                   "tuned to " + asked + " but the tap was at " + quiet)
        }

        // The engine refuses the tune anyway, but a control that silently does
        // nothing is worse than one that is visibly unavailable. True under
        // trunking and under conventional scanner mode alike — both own the
        // tuner, and the screen is told only that something does.
        function test_03_trunking_makes_the_screen_view_only() {
            testContext.setMetric("tunerControlled",true)
            var pill = findChild(screenLoader.item, "spectrumStatusPill")
            verify(pill !== null, "the status pill is missing")
            tryVerify(function () { return screenLoader.item.viewOnly })

            mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.75)
            // Asserting an absence, so give the handler the passes it would need.
            tc.wait(50)
            compare(testContext.manualTuneCalls(), 0)

            testContext.setMetric("tunerControlled",false)
            tryVerify(function () { return !screenLoader.item.viewOnly })
        }

        // The other reason, and the one this screen decides for itself: a session
        // started from a saved system is a session about that system. Nothing owns
        // the tuner and the engine would accept the tune — the refusal is the
        // product's, so nothing but this binding enforces it.
        function test_03c_a_saved_system_session_is_view_only_with_nothing_holding_the_tuner() {
            var screen = screenLoader.item
            screen.exploring = false
            verify(screen.viewOnly, "a saved-system session offered tap-to-tune")
            verify(!screen.tunerHeld, "the fixture was not left with a free tuner")

            mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.75)
            tc.wait(50)
            compare(testContext.manualTuneCalls(), 0)

            // And the controls that only make sense while exploring are not there.
            var tuning = findChild(screen, "spectrumTuning")
            verify(tuning !== null, "the tuning row is missing entirely")
            verify(!tuning.visible, "a saved-system session showed the tuning controls")

            screen.exploring = true
            verify(!screen.viewOnly)
            tryVerify(function () { return tuning.visible })
        }

        // The way out of view-only. Nothing is holding the tuner here, so there is
        // nothing to warn about and the ask goes straight through.
        function test_03d_explore_from_here_asks_for_the_tuner() {
            var screen = screenLoader.item
            screen.exploring = false
            var button = findChild(screen, "spectrumExploreFromHere")
            verify(button !== null, "the explore-from-here button is missing")
            tryVerify(function () { return button.visible })

            var asked = 0
            screen.exploreFromHere.connect(function () { asked++ })
            button.clicked()

            compare(testContext.releaseTunerCalls(), 0, "nothing held the tuner; nothing to release")
            compare(asked, 1)
            screen.exploring = true
        }

        // Issue #575: an I/Q replay plays the tuning its capture recorded and the
        // engine refuses any other, so a replay is view-only whatever the session's
        // intent, and there is no way out of it to offer: no tuning controls, no
        // "Explore from here". It says why instead, in the engine's own words.
        function test_03g_a_replay_is_view_only_with_no_way_out() {
            var screen = screenLoader.item
            var tuning = findChild(screen, "spectrumTuning")
            var button = findChild(screen, "spectrumExploreFromHere")
            var reason = findChild(screen, "spectrumReplayReason")
            verify(tuning !== null && button !== null, "a tuning control is missing")
            verify(decoderHost.sessionActive, "the fixture has no session for the explore button to offer")
            try {
                for (var exploring of [true, false]) {
                    screen.exploring = exploring
                    testContext.setMetric("replayInput", true)
                    tryVerify(function () { return screen.viewOnly }, 2000, "a replay offered tuning")
                    verify(!tuning.visible, "a replay showed the tuning controls")
                    verify(!button.visible, "a replay offered to explore from here")
                    verify(!screen.tuneTo(spectrum.centerFreqHz + 100000), "tuneTo() asked a replay to retune")
                    verify(reason !== null && reason.visible, "a replay did not say why it is view-only")
                    compare(reason.text, "An I/Q replay cannot retune: it plays the tuning it recorded.")

                    mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.75)
                    tc.wait(50)
                    compare(testContext.manualTuneCalls(), 0)
                    compare(testContext.releaseTunerCalls(), 0)

                    testContext.setMetric("replayInput", false)
                    tryVerify(function () { return !reason.visible }, 2000, "the reason outlived the replay")
                    compare(screen.viewOnly, !exploring)
                }
            } finally {
                testContext.setMetric("replayInput", false)
                screen.exploring = true
            }
        }

        // Issue #743: an I/Q stream is a radio input DSD-neo cannot tune either
        // (tunable false): view-only with no way out, and the reason names the
        // program that picks its channel. Nothing a tap, a drag or Go to asks
        // reaches the engine.
        function test_03g2_an_iq_stream_is_view_only_with_its_reason() {
            var screen = screenLoader.item
            var tuning = findChild(screen, "spectrumTuning")
            var button = findChild(screen, "spectrumExploreFromHere")
            var resume = findChild(screen, "spectrumResumeScan")
            var reason = findChild(screen, "spectrumReplayReason")
            var sheet = findChild(screen, "spectrumGoToSheet")
            verify(tuning !== null && button !== null && resume !== null && sheet !== null, "a tuning control is missing")
            try {
                for (var exploring of [true, false]) {
                    screen.exploring = exploring
                    testContext.setMetric("tunable", false)
                    tryVerify(function () { return screen.viewOnly && screen.fixedInput }, 2000, "a stream offered tuning")
                    verify(!screen.goToAllowed, "a stream allowed Go to")
                    verify(!tuning.visible, "a stream showed the tuning controls")
                    verify(!button.visible, "a stream offered to explore from here")
                    verify(!screen.tuneTo(spectrum.centerFreqHz + 100000), "tuneTo() asked a stream to retune")
                    verify(reason !== null && reason.visible, "a stream did not say why it is view-only")
                    compare(reason.text, "An I/Q stream cannot retune: change the channel in the sending program.")
                    testContext.setMetric("scanPaused", true)
                    verify(!resume.visible, "a stream offered to resume a scan")
                    testContext.setMetric("scanPaused", false)

                    mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.75)
                    tc.wait(50)
                    compare(testContext.manualTuneCalls(), 0)
                    compare(testContext.releaseTunerCalls(), 0)
                    compare(testContext.tuneHzCalls(), 0)

                    testContext.setMetric("tunable", true)
                    tryVerify(function () { return !reason.visible }, 2000, "the reason outlived the stream")
                    compare(screen.viewOnly, !exploring)
                }
                // Audio input is not tunable either, but it is no radio: it is not a fixed input.
                testContext.setMetric("radioInput", false)
                testContext.setMetric("tunable", false)
                verify(!screen.fixedInput, "audio input read as a fixed radio input")
                // A stream that begins under Go to closes it, with no hint left behind.
                testContext.setMetric("radioInput", true)
                testContext.setMetric("tunable", true)
                screen.exploring = true
                sheet.open(spectrum.centerFreqHz)
                verify(sheet.visible)
                testContext.setMetric("tunable", false)
                tryVerify(function () { return !sheet.visible }, 2000, "Go to outlived the stream starting")
                compare(screen.hint, "", "a stream start left a tuning hint behind")
            } finally {
                sheet.visible = false
                testContext.setMetric("scanPaused", false)
                testContext.setMetric("radioInput", true)
                testContext.setMetric("tunable", true)
                screen.exploring = true
            }
        }

        // A replay that begins under the confirm sheet leaves nothing to confirm:
        // accepting would ask for a release the engine refuses.
        function test_03h_a_replay_closes_the_explore_confirm() {
            var screen = screenLoader.item
            screen.exploring = false
            testContext.setMetric("tunerControlled", true)
            try {
                tryVerify(function () { return screen.tunerHeld })
                findChild(screen, "spectrumExploreFromHere").clicked()
                var sheet = findChild(screen, "spectrumExploreConfirm")
                tryVerify(function () { return sheet.visible }, 2000, "the tap did not ask first")
                testContext.setMetric("replayInput", true)
                tryVerify(function () { return !sheet.visible }, 2000, "the confirm outlived the replay starting")
            } finally {
                findChild(screen, "spectrumExploreConfirm").visible = false
                testContext.setMetric("replayInput", false)
                testContext.setMetric("tunerControlled", false)
                screen.exploring = true
            }
        }

        // Nor is there anything left to go to: a Go to submitted under a replay
        // would answer "Cannot tune to ..." rather than the replay's reason.
        function test_03i_a_replay_closes_go_to() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            verify(sheet !== null, "the go-to sheet is missing")
            try {
                verify(!screen.viewOnly, "the fixture is not exploring")
                sheet.open(spectrum.centerFreqHz)
                verify(sheet.visible)
                testContext.setMetric("replayInput", true)
                tryVerify(function () { return !sheet.visible }, 2000, "Go to outlived the replay starting")
                compare(testContext.manualTuneCalls(), 0)
                compare(testContext.tuneHzCalls(), 0)
                compare(screen.hint, "", "a replay start left a tuning hint behind")
            } finally {
                sheet.visible = false
                testContext.setMetric("replayInput", false)
            }
        }

        // With a controller holding the tuner, taking it costs something the user
        // did not ask for — following calls across channels stops — so it is named
        // and confirmed rather than done on the tap.
        function test_03e_taking_the_tuner_from_a_controller_is_confirmed_first() {
            var screen = screenLoader.item
            screen.exploring = false
            testContext.setMetric("tunerControlled",true)
            testContext.setMetric("trunkingEnabled",true)
            tryVerify(function () { return screen.tunerHeld })

            var asked = 0
            screen.exploreFromHere.connect(function () { asked++ })

            var button = findChild(screen, "spectrumExploreFromHere")
            button.clicked()
            var sheet = findChild(screen, "spectrumExploreConfirm")
            verify(sheet !== null, "the confirm sheet is missing")
            tryVerify(function () { return sheet.visible }, 2000, "the tap did not ask first")
            compare(asked, 0, "the tuner was taken before the user confirmed")

            findChild(screen, "spectrumExploreConfirmAccept").clicked()
            tryVerify(function () { return !sheet.visible })
            compare(asked, 1)

            testContext.setMetric("tunerControlled",false)
            testContext.setMetric("trunkingEnabled",false)
            screen.exploring = true
        }

        // The way *into* view-only, and the inverse of the two cases above: having
        // found a control channel by hand, hand the tuner to trunking and let it
        // follow the system from there. Offered only where trunking has something
        // to follow — a lock on M17 is still a lock, and a button that does
        // nothing teaches the user that the app is broken.
        function test_03f_follow_this_system_hands_the_tuner_to_trunking() {
            var screen = screenLoader.item
            var button = findChild(screen, "spectrumFollowSystem")
            verify(button !== null, "the follow-this-system button is missing")

            // Exploring, but parked on noise: nothing to follow yet.
            screen.exploring = true
            testContext.setMetric("trunkableSync",false)
            tryVerify(function () { return !button.visible },
                      2000, "trunking was offered with nothing to follow")

            // A lock on a trunked protocol is what makes the offer real.
            testContext.setMetric("trunkableSync",true)
            tryVerify(function () { return button.visible },
                      2000, "a control channel did not bring up the offer")

            button.clicked()
            compare(testContext.setTrunkingCalls(), 1)
            compare(testContext.lastSetTrunking(), true, "the button asked to stop trunking")

            // And it is gone the moment there is nothing left to ask for: on a
            // saved system the tuner was never the user's to give, and once
            // trunking holds it the escape hatch is the only thing left to offer.
            screen.exploring = false
            tryVerify(function () { return !button.visible },
                      2000, "a saved-system session offered to start trunking")

            screen.exploring = true
            testContext.setMetric("tunerControlled",true)
            tryVerify(function () { return !button.visible },
                      2000, "trunking was offered while something already held the tuner")

            testContext.setMetric("tunerControlled",false)
            testContext.setMetric("trunkableSync",false)
        }

        // The monitor's copy of this line is underneath this layer, so a refused
        // tune would otherwise be silent here.
        function test_03b_the_engine_answer_is_visible_on_this_screen() {
            var toast = findChild(screenLoader.item, "spectrumToast")
            verify(toast !== null, "the engine-message line is missing")

            testContext.setMetric("uiMessage", "")
            tryVerify(function () { return !toast.visible })

            testContext.setMetric("uiMessage", "Trunking active: tap-to-tune disabled")
            tryVerify(function () { return toast.visible })

            testContext.setMetric("uiMessage", "")
            tryVerify(function () { return !toast.visible })
        }

        // Issue #671: the scan readings a case sets, put back to "no scan".
        function setScan(kind, running, paused, resumable) {
            testContext.setMetric("scanKind", kind)
            testContext.setMetric("scanRotationActive", running)
            testContext.setMetric("scanPaused", paused)
            testContext.setMetric("scanResumable", resumable)
            testContext.setMetric("operatorTuned", paused)
        }
        function clearScan() {
            setScan(0, false, false, false)
            testContext.setMetric("tunerControlled", false)
            testContext.setMetric("trunkingEnabled", false)
            testContext.setMetric("scannerMode", false)
            testContext.setMetric("scanEntryCount", 0)
            var screen = screenLoader.item
            findChild(screen, "spectrumGoToSheet").visible = false
            findChild(screen, "spectrumExploreConfirm").visible = false
            screen.scanList = false
            screen.exploring = true
            screen.hint = ""
        }

        // A scan list's spectrum watches, as a saved system's does, and a tap
        // still cannot move the receiver. A typed frequency can: the scan
        // owning the tuner is all that stands in the way, Go to says what Tune
        // will cost, and Tune sends the frequency entry, which pauses the scan.
        function test_03j_go_to_pauses_a_running_scan_list() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            var opener = findChild(screen, "spectrumGoToOpen")
            var note = findChild(screen, "spectrumGoToScanNote")
            verify(opener !== null && note !== null, "a Go to part is missing")
            try {
                screen.exploring = false
                screen.scanList = true
                // A trunked target parked by the scan has trunking on.
                testContext.setMetric("tunerControlled", true)
                testContext.setMetric("trunkingEnabled", true)
                setScan(2, true, false, false)
                tryVerify(function () { return screen.viewOnly })
                verify(opener.enabled, "Go to was not offered with only the scan in the way")

                mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.75)
                tc.wait(50)
                compare(testContext.manualTuneCalls(), 0, "a tap tuned under the scan")

                sheet.open(851015625)
                verify(note.visible, "Tune did not say it pauses the scan")
                compare(note.text,
                        "Tuning pauses the scan. A frequency in the scan's list moves the scan there and holds it, "
                        + "with that entry's settings.")
                findChild(screen, "spectrumGoToField").text = "154.0000"
                findChild(screen, "spectrumGoToConfirm").clicked()
                verify(!sheet.visible)
                compare(testContext.tuneHzCalls(), 1)
                compare(testContext.lastTuneHz(), 154000000)
                compare(testContext.manualTuneCalls(), 0)
                compare(screen.hint, "", "an accepted Go to was answered as refused")

                // The decoder pauses the scan: Go to stays, with nothing more to warn about.
                testContext.setMetric("tunerControlled", false)
                testContext.setMetric("trunkingEnabled", false)
                setScan(2, false, true, true)
                tryVerify(function () { return screen.goToAllowed })
                sheet.open(154000000)
                verify(!note.visible, "a paused scan has nothing left to pause")
            } finally {
                clearScan()
            }
        }

        // A saved system that scans its channels is still that system: its scan
        // keeps Go to closed until Explore from here, as before. Once the
        // operator has paused it (from the monitor's Go to, the terminal or the
        // API) a typed frequency only moves the paused session, and Resume scan
        // is offered here too, and only while there is something to resume.
        function test_03k_a_saved_systems_scan_and_resume_scan() {
            var screen = screenLoader.item
            var opener = findChild(screen, "spectrumGoToOpen")
            var resume = findChild(screen, "spectrumResumeScan")
            var explore = findChild(screen, "spectrumExploreFromHere")
            verify(resume !== null, "the resume button is missing")
            try {
                screen.exploring = false
                testContext.setMetric("tunerControlled", true)
                testContext.setMetric("scannerMode", true)
                setScan(1, true, false, false)
                tryVerify(function () { return screen.viewOnly })
                verify(!opener.enabled, "a saved system's scan offered Go to")
                verify(!resume.visible, "a running scan offered a resume")
                verify(explore.visible, "the way out of view-only is missing")

                testContext.setMetric("tunerControlled", false)
                testContext.setMetric("scannerMode", false)
                setScan(1, false, true, true)
                tryVerify(function () { return resume.visible })
                verify(opener.enabled, "a paused scan kept Go to closed")
                verify(screen.viewOnly, "a paused saved system took taps")
                verify(explore.visible, "Explore from here went with the pause")
                compare(resume.text, "Resume scan")
                verify(resume.enabled)
                resume.clicked()
                compare(testContext.resumeScanCalls(), 1)

                // A -Y resume already waiting on its first channel: nothing to ask for twice.
                testContext.setMetric("scanResumable", false)
                tryVerify(function () { return !resume.enabled })

                // Exploring the paused session: the resume sits over the tuning controls.
                testContext.setMetric("scanResumable", true)
                screen.exploring = true
                var tuning = findChild(screen, "spectrumTuning")
                tryVerify(function () { return tuning.visible })
                verify(resume.visible, "the resume went with the tuning controls")
                var r = resume.mapToItem(screen, 0, 0)
                var t = tuning.mapToItem(screen, 0, 0)
                verify(r.y + resume.height <= t.y, "the resume overlaps the tuning controls")
            } finally {
                clearScan()
            }
        }

        // A scan list Go to paused is the operator's to tune by hand (Main makes
        // the session an Explore one for the hold): taps and drags work, the
        // picture is no longer VIEW ONLY, there is nothing to Explore from, and
        // Resume scan sits over the tuning controls.
        function test_03p_a_paused_scan_list_tunes_by_hand() {
            var screen = screenLoader.item
            var pill = findChild(screen, "spectrumStatusPill")
            var explore = findChild(screen, "spectrumExploreFromHere")
            var resume = findChild(screen, "spectrumResumeScan")
            try {
                screen.scanList = true
                screen.exploring = true
                setScan(2, false, true, true)
                tryVerify(function () { return !screen.viewOnly })
                verify(pill.children[0].text !== "VIEW ONLY", "a paused scan list read VIEW ONLY")
                verify(!explore.visible, "a paused scan list offered Explore from here")
                verify(resume.visible, "a paused scan list offered no resume")
                verify(screen.goToAllowed)
                mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.75)
                tryVerify(function () { return testContext.manualTuneCalls() === 1 }, 5000, "the tap did not tune")
            } finally {
                clearScan()
            }
        }

        // B19: another owner taking the tuner under an open Go to closes it and
        // says why, rather than leaving a Tune that answers "Cannot tune to ...".
        function test_03l_go_to_closes_with_the_reason_when_trunking_takes_the_tuner() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            try {
                verify(!screen.viewOnly, "the fixture is not exploring")
                sheet.open(spectrum.centerFreqHz)
                verify(sheet.visible)
                // One snapshot carries both; the fake publishes them one at a time, the owner first.
                testContext.setMetric("trunkingEnabled", true)
                testContext.setMetric("tunerControlled", true)
                tryVerify(function () { return !sheet.visible }, 2000, "Go to outlived trunking taking the tuner")
                compare(screen.hint, "Go to closed: trunking has the tuner")
                compare(testContext.tuneHzCalls(), 0)
            } finally {
                clearScan()
            }
        }

        // A scan changing hands under the sheet is not that: a scan list's own
        // scan resuming leaves Go to open, now with the line about the pause it
        // would cause. A saved system's scan resuming closes it, as it was never
        // Go to's to override.
        function test_03m_go_to_under_a_scan_changing_hands() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            var note = findChild(screen, "spectrumGoToScanNote")
            try {
                screen.exploring = false
                screen.scanList = true
                setScan(2, false, true, true)
                tryVerify(function () { return screen.goToAllowed })
                sheet.open(spectrum.centerFreqHz)
                verify(!note.visible)
                // One snapshot carries these; the fake publishes them one at a time, the scan first.
                setScan(2, true, false, false)
                testContext.setMetric("tunerControlled", true)
                tryVerify(function () { return note.visible }, 2000, "the resumed scan's pause was not named")
                verify(sheet.visible, "a scan list's own scan resuming closed Go to")
                compare(screen.hint, "")
                sheet.visible = false

                screen.scanList = false
                testContext.setMetric("tunerControlled", false)
                setScan(1, false, true, true)
                tryVerify(function () { return screen.goToAllowed })
                sheet.open(spectrum.centerFreqHz)
                setScan(1, true, false, false)
                testContext.setMetric("scannerMode", true)
                testContext.setMetric("tunerControlled", true)
                tryVerify(function () { return !sheet.visible }, 2000, "a saved system's resumed scan left Go to open")
                compare(screen.hint, "Go to closed: the scan has the tuner")
            } finally {
                clearScan()
            }
        }

        // Explore from here under a running scan pauses it now, and the confirm
        // says so -- and how to get it back.
        function test_03n_the_explore_confirm_names_the_pause() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumExploreConfirm")
            var text = findChild(screen, "spectrumExploreConfirmText")
            verify(text !== null, "the confirm text is missing")
            try {
                screen.exploring = false
                testContext.setMetric("tunerControlled", true)
                setScan(2, true, false, false)
                tryVerify(function () { return screen.tunerHeld })
                findChild(screen, "spectrumExploreFromHere").clicked()
                tryVerify(function () { return sheet.visible })
                compare(text.text, "This pauses the scan. Resume scan picks it up again; the scan list itself is unchanged.")
                setScan(1, true, false, false)
                compare(text.text, "This pauses stepping through the channel list. Resume scan picks it up again; the saved system itself is unchanged.")
                setScan(0, false, false, false)
                testContext.setMetric("trunkingEnabled", true)
                compare(text.text, "This stops following calls across channels for now. The saved system itself is unchanged.")
            } finally {
                clearScan()
            }
        }

        // A trunk scan keeps its targets while paused: handing its tuner to
        // trunking is not on offer, Resume scan is.
        function test_03o_follow_this_system_waits_out_a_paused_trunk_scan() {
            var screen = screenLoader.item
            var button = findChild(screen, "spectrumFollowSystem")
            try {
                testContext.setMetric("trunkableSync", true)
                tryVerify(function () { return button.visible })
                setScan(2, false, true, true)
                tryVerify(function () { return !button.visible }, 2000, "a paused trunk scan offered trunking")
                setScan(1, false, true, true)
                tryVerify(function () { return button.visible }, 2000, "a paused -Y list lost Follow this system")
            } finally {
                testContext.setMetric("trunkableSync", false)
                clearScan()
            }
        }

        // Panning inside the span is free; only a pan that ran out of capture
        // bandwidth asks the hardware to move, and only once, on release.
        function test_04_panning_inside_the_span_never_retunes() {
            spectrum.zoom = 4.0
            spectrum.viewOffsetHz = 100000
            compare(spectrum.edgeOvershootHz, 0)
            tc.wait(50)
            compare(testContext.manualTuneCalls(), 0)
        }

        function test_05_panning_past_the_edge_reports_the_overshoot() {
            spectrum.zoom = 1.0
            spectrum.viewOffsetHz = 400000
            // Fully zoomed out there is nowhere to go, so all of it is overshoot.
            verify(spectrum.edgeOvershootHz > 0)
            spectrum.clearOvershoot()
            compare(spectrum.edgeOvershootHz, 0)
        }

        // A pinch that moves the signal out from under the fingers reads as
        // broken, so the anchor frequency has to survive the zoom.
        function test_07_a_pinch_zooms_around_its_anchor() {
            var screen = screenLoader.item
            spectrum.resetView()
            screen.pinchStartZoom = spectrum.zoom
            screen.pinchAnchorX = 0.25
            var anchorHz = spectrum.viewLowHz + (0.25 * spectrum.viewSpanHz)

            screen.applyPinch(4.0)

            compare(spectrum.zoom, 4.0)
            var afterHz = spectrum.viewLowHz + (0.25 * spectrum.viewSpanHz)
            verify(Math.abs(afterHz - anchorHz) < 1.0,
                   "the anchor moved from " + anchorHz + " to " + afterHz)

            // And the model owns the limit, whatever the fingers ask for.
            screen.applyPinch(100.0)
            compare(spectrum.zoom, 8.0)
            screen.applyPinch(0.001)
            compare(spectrum.zoom, 1.0)
            spectrum.resetView()
        }

        // A drag is free while it stays inside the capture span, and asks for
        // exactly one retune when it runs off the edge — on release, not per frame.
        function test_08_a_drag_retunes_once_and_only_off_the_edge() {
            var screen = screenLoader.item
            spectrum.zoom = 4.0
            screen.panStartOffsetHz = spectrum.viewOffsetHz

            // Well inside the span: many drag frames, no retune.
            for (var i = 1; i <= 5; i++)
                screen.applyPan(-i * 4, 400)
            verify(spectrum.edgeOvershootHz === 0, "an interior drag reported overshoot")
            screen.endPan(false)
            compare(testContext.manualTuneCalls(), 0)

            // Off the edge: still no retune until the finger lifts.
            screen.panStartOffsetHz = spectrum.viewOffsetHz
            for (var j = 1; j <= 5; j++)
                screen.applyPan(-j * 400, 400)
            verify(spectrum.edgeOvershootHz > 0, "a drag off the edge reported no overshoot")
            compare(testContext.manualTuneCalls(), 0)

            screen.endPan(false)
            compare(testContext.manualTuneCalls(), 1)
            compare(spectrum.edgeOvershootHz, 0)
            spectrum.resetView()
        }

        // The retune has to land where the finger was heading. Zoomed in, the
        // viewport is already carried toward one end of the span before it runs
        // out of capture, so tuning to the overshoot alone would land short and
        // snap the view backwards, away from the band being dragged toward.
        function test_08b_an_edge_drag_tunes_to_where_the_view_was_asking_to_be() {
            var screen = screenLoader.item
            spectrum.resetView()
            spectrum.zoom = 4.0
            screen.panStartOffsetHz = spectrum.viewOffsetHz

            screen.applyPan(-2000, 400)
            var granted = spectrum.viewOffsetHz
            var overshoot = spectrum.edgeOvershootHz
            verify(granted > 0, "the drag was fully absorbed by the overshoot")
            verify(overshoot > 0, "the drag never reached the edge")

            screen.endPan(false)
            compare(testContext.manualTuneCalls(), 1)
            var want = spectrum.centerFreqHz + granted + overshoot
            verify(Math.abs(testContext.lastManualTuneHz() - want) <= 1,
                   "tuned to " + testContext.lastManualTuneHz() + " but the view was asking for " + want)
            spectrum.resetView()
        }

        // A pinch takes the drag handler's grab, which deactivates it exactly as
        // a release does. The drift before the second finger landed is not a
        // request to move the receiver — and at 1x every drift is overshoot, so
        // acting on it would retune on the way into every zoom.
        function test_08c_a_pinch_stealing_the_drag_never_retunes() {
            var screen = screenLoader.item
            spectrum.resetView()
            screen.panStartOffsetHz = spectrum.viewOffsetHz

            // A few pixels of drift at 1x, where there is nowhere to pan.
            screen.applyPan(-20, 400)
            verify(spectrum.edgeOvershootHz !== 0, "a 1x drag reported no overshoot")

            screen.endPan(true)
            compare(testContext.manualTuneCalls(), 0)
            compare(spectrum.edgeOvershootHz, 0)
            spectrum.resetView()
        }

        // Tapping only reaches what is already on screen. Getting anywhere else
        // means walking the band, and a step that did not overlap would hide a
        // signal sitting on the seam from both screens it straddles.
        function test_09_a_step_moves_one_overlapping_screenful() {
            var screen = screenLoader.item
            var from = spectrum.centerFreqHz

            screen.stepBy(1)
            compare(testContext.manualTuneCalls(), 1)
            var up = testContext.lastManualTuneHz()
            verify(up > from, "stepping up went down")
            verify(Math.abs((up - from) - (spectrum.spanHz * 0.9)) <= 1,
                   "stepped " + (up - from) + " Hz, not one overlapping span")

            testContext.resetCommands()
            screen.stepBy(-1)
            compare(testContext.manualTuneCalls(), 1)
            verify(Math.abs((from - testContext.lastManualTuneHz()) - (spectrum.spanHz * 0.9)) <= 1)
        }

        // Walking off the top of a band leads into spectrum this app decodes
        // nothing in, so the walk comes back round instead. The receiver cannot be
        // driven to a band edge from here, which is exactly why the arithmetic is
        // its own function.
        function test_10_stepping_wraps_inside_the_band() {
            var screen = screenLoader.item
            var band = screen.band
            verify(band !== null, "the fixture centre is outside every known band")
            var step = spectrum.spanHz * 0.9

            // Mid-band, a step is just a step.
            var mid = (band.low + band.high) / 2
            verify(Math.abs(screen.nextStepHz(mid, 1) - (mid + step)) <= 1)
            verify(Math.abs(screen.nextStepHz(mid, -1) - (mid - step)) <= 1)

            // At the top, it comes back to the bottom — and lands inside the band
            // rather than exactly on its edge, so the first screenful is spectrum.
            var top = screen.nextStepHz(band.high - (step / 2), 1)
            verify(top < band.high, "stepped past the top of the band to " + top)
            verify(top > band.low, "wrapped onto the very edge of the band")
            verify(top < mid, "the wrap did not come back round")

            var bottom = screen.nextStepHz(band.low + (step / 2), -1)
            verify(bottom > band.low, "stepped below the bottom of the band to " + bottom)
            verify(bottom < band.high)
            verify(bottom > mid, "the downward wrap did not come back round")

            // Off-band — 250 MHz is in none of them — there is nothing to wrap
            // against, and a walk that snapped into some other band would move the
            // radio somewhere it was never pointed.
            var away = 250.0e6
            verify(Math.abs(screen.nextStepHz(away, 1) - (away + step)) <= 1)
            verify(Math.abs(screen.nextStepHz(away, -1) - (away - step)) <= 1)
        }

        // The sweep is stepping repeated until something is found; the finding is
        // the whole point, so it has to stop on it rather than walk past.
        function test_11_a_sweep_steps_until_the_decoder_finds_something() {
            var screen = screenLoader.item
            screen.startSweep()
            verify(screen.sweeping, "the sweep did not start")

            screen.sweepTick()
            compare(testContext.manualTuneCalls(), 1, "a dwell with nothing found did not move on")
            verify(screen.sweeping)

            testContext.setMetric("syncedHere",true)
            tryVerify(function () { return metrics.syncedHere })
            screen.sweepTick()
            verify(!screen.sweeping, "the sweep walked past a signal")
            compare(testContext.manualTuneCalls(), 1, "the sweep moved off what it found")
            verify(screen.hint.length > 0, "the sweep stopped without saying why")

            testContext.setMetric("syncedHere",false)
        }

        // Touching the spectrum is taking over. A sweep still running underneath
        // would move the radio off whatever was just chosen, seconds later.
        function test_12_touching_the_spectrum_stops_a_sweep() {
            var screen = screenLoader.item
            screen.startSweep()
            verify(screen.sweeping)

            mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.75)
            tryVerify(function () { return !screen.sweeping }, 2000, "the sweep survived a tap")

            // As does losing the right to tune at all.
            screen.startSweep()
            verify(screen.sweeping)
            testContext.setMetric("tunerControlled",true)
            tryVerify(function () { return !screen.sweeping }, 2000,
                      "the sweep survived the tuner being taken")
            testContext.setMetric("tunerControlled",false)
        }

        // Hopping to the next carrier, and — the part that is easy to get wrong —
        // doing nothing at all when there is not one.
        function test_13_the_signal_hop_lands_on_a_carrier_or_says_it_cannot() {
            var screen = screenLoader.item
            var peak = testContext.spectrumPeakHz()
            var direction = peak > spectrum.centerFreqHz ? 1 : -1

            screen.hopToSignal(direction)
            compare(testContext.manualTuneCalls(), 1, "the hop asked for nothing")
            verify(Math.abs(testContext.lastManualTuneHz() - peak) <= 4000,
                   "hopped to " + testContext.lastManualTuneHz() + " but the peak is at " + peak)

            // The other way there is only noise, and a hop that fell back to the
            // current centre would retune the radio to where it already is.
            testContext.resetCommands()
            screen.hopToSignal(-direction)
            compare(testContext.manualTuneCalls(), 0, "an empty band still moved the radio")
            verify(screen.hint.length > 0, "an empty band said nothing")
        }

        // Typing a frequency is how someone leaves the neighbourhood entirely.
        function test_14_go_to_tunes_to_a_typed_frequency() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            verify(sheet !== null, "the go-to sheet is missing")

            sheet.open(spectrum.centerFreqHz)
            verify(sheet.visible)

            findChild(screen, "spectrumGoToField").text = "154.0000"
            findChild(screen, "spectrumGoToConfirm").clicked()

            verify(!sheet.visible, "the sheet stayed open after tuning")
            // The frequency entry every frontend shares (issue #671), not a tap's tune.
            compare(testContext.tuneHzCalls(), 1)
            compare(testContext.lastTuneHz(), 154000000)
            compare(testContext.manualTuneCalls(), 0, "Go to sent a tap's tune")
        }

        // Both tunes take a uint, so the bound is checked on the value that is
        // sent, after rounding: 0.25 and 4294967295.75 pass a check on the raw
        // number and round to 0 and to 2^32 (0 again as a uint).
        function test_14d_a_tune_rounds_before_it_checks_the_uint_range() {
            var screen = screenLoader.item
            verify(!screen.viewOnly && screen.goToAllowed, "the fixture cannot tune")
            var taps = testContext.manualTuneCalls()
            var typed = testContext.tuneHzCalls()
            for (var bad of [0.25, 0.49, 4294967295.5, 4294967295.75, 4294967296, -1, NaN]) {
                verify(!screen.tuneTo(bad), "tuneTo() sent " + bad)
                verify(!screen.goTo(bad), "goTo() sent " + bad)
            }
            compare(testContext.manualTuneCalls(), taps, "an out-of-range tap tune was sent")
            compare(testContext.tuneHzCalls(), typed, "an out-of-range Go to was sent")

            verify(screen.tuneTo(0.5))
            compare(testContext.lastManualTuneHz(), 1)
            verify(screen.goTo(4294967295.25))
            compare(testContext.lastTuneHz(), 4294967295)
            verify(screen.tuneTo(4294967295))
            compare(testContext.lastManualTuneHz(), 4294967295)
            compare(testContext.manualTuneCalls(), taps + 2)
            compare(testContext.tuneHzCalls(), typed + 1)
        }

        // Go to opens on the tuned frequency to the Hz, so confirming it without
        // an edit stays where the radio is rather than moving to its 10 Hz
        // rounding (851015625 Hz read as 851.01563 MHz).
        function test_14a_go_to_opens_on_the_frequency_to_the_hz() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            try {
                sheet.open(851015625)
                compare(findChild(screen, "spectrumGoToField").text, "851.015625")
                findChild(screen, "spectrumGoToConfirm").clicked()
                compare(testContext.tuneHzCalls(), 1)
                compare(testContext.lastTuneHz(), 851015625)
            } finally {
                sheet.visible = false
            }
        }

        function shownDiscard(item) {
            if (!item || !item.visible)
                return null
            if (item.accessibleName === "Discard changes?")
                return item
            for (var child of item.children) {
                var found = shownDiscard(child)
                if (found)
                    return found
            }
            return null
        }

        // A frequency being typed is not lost to Cancel or Back: Go to asks
        // first. The frequency it opened on is not an edit, and a question left
        // open goes with the sheet when a replay closes it. A tap beside the
        // panel is not a way out at all (issue #718): Go to is a form.
        function test_14b_go_to_asks_before_dropping_a_typed_frequency_data() {
            return [{tag: "cancel", method: "cancel"}, {tag: "back", method: "back"}]
        }
        function test_14c_go_to_keeps_on_a_side_tap() {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            try {
                sheet.open(spectrum.centerFreqHz)
                waitForRendering(sheet)
                verify(!sheet.hitsPanel(4, sheet.height / 2), "the side margin lies outside the panel")
                mouseClick(sheet, 4, sheet.height / 2)
                wait(50)
                verify(sheet.visible, "an untouched Go to stays open")
                findChild(screen, "spectrumGoToField").text = "154.0000"
                mouseClick(sheet, 4, sheet.height / 2)
                wait(50)
                verify(sheet.visible, "a typed Go to stays open")
                verify(!shownDiscard(sheet), "and asks nothing")
                var cancel = findChild(screen, "spectrumGoToCancel")
                verify(cancel !== null && cancel.visible, "Go to offers a visible Cancel")
                verify(cancel.height >= Ui.Theme.minimumTouchSize)
                compare(testContext.manualTuneCalls(), 0)
                compare(testContext.tuneHzCalls(), 0)
            } finally {
                sheet.visible = false
            }
        }
        function test_14b_go_to_asks_before_dropping_a_typed_frequency(data) {
            var screen = screenLoader.item
            var sheet = findChild(screen, "spectrumGoToSheet")
            var dismiss = function () {
                if (data.method === "back")
                    verify(Ui.Navigation.back(sheet.Window.window))
                else
                    findChild(screen, "spectrumGoToCancel").activate()
            }
            try {
                sheet.open(spectrum.centerFreqHz)
                waitForRendering(sheet)
                dismiss()
                tryVerify(function () { return !sheet.visible }, 2000, "an untouched Go to stayed open")
                verify(!shownDiscard(screen))
                sheet.open(spectrum.centerFreqHz)
                waitForRendering(sheet)
                findChild(screen, "spectrumGoToField").text = "154.0000"
                dismiss()
                verify(sheet.visible, "the typed frequency survives the dismissal")
                var discard = shownDiscard(sheet)
                verify(discard !== null)
                findChild(discard, "discardDialogKeep").activate()
                compare(findChild(screen, "spectrumGoToField").text, "154.0000")
                dismiss()
                findChild(shownDiscard(sheet), "discardDialogDiscard").activate()
                verify(!sheet.visible)
                compare(testContext.manualTuneCalls(), 0, "a discarded frequency never tunes")
                compare(testContext.tuneHzCalls(), 0, "a discarded frequency never tunes")
                // Asked, then closed by a replay starting: the question goes too.
                sheet.open(spectrum.centerFreqHz)
                findChild(screen, "spectrumGoToField").text = "154.0000"
                dismiss()
                verify(shownDiscard(sheet) !== null)
                testContext.setMetric("replayInput", true)
                tryVerify(function () { return !sheet.visible }, 2000)
                testContext.setMetric("replayInput", false)
                sheet.open(spectrum.centerFreqHz)
                verify(!shownDiscard(sheet), "the old question does not come back with the sheet")
                compare(Ui.Navigation.topModal, sheet)
            } finally {
                sheet.visible = false
                testContext.setMetric("replayInput", false)
            }
        }

        // The engine reports every step of a sweep with a three-second message; at
        // this cadence the line would never clear and would read as a fault.
        function test_15_the_engine_message_is_hidden_while_sweeping() {
            var screen = screenLoader.item
            var toast = findChild(screen, "spectrumToast")
            testContext.setMetric("uiMessage", "Applied: tuned -> 851.000000 MHz")
            tryVerify(function () { return toast.visible })

            screen.startSweep()
            tryVerify(function () { return !toast.visible }, 2000,
                      "the per-step message stayed up through the sweep")

            screen.stopSweep()
            testContext.setMetric("uiMessage", "")
        }

        // A waterfall shows where energy is and says nothing about whether any of
        // it is being decoded. On a band being swept that is the only question,
        // and "which protocol" is the answer to why a real signal is silent.
        function test_16_the_strip_says_whether_the_decoder_is_locked() {
            var screen = screenLoader.item
            var label = findChild(screen, "spectrumSyncLabel")
            verify(label !== null, "the sync label is missing")

            testContext.setMetric("syncedHere",false)
            tryVerify(function () { return label.text === "NO SYNC" },
                      2000, "an unlocked decoder did not say so")

            testContext.setMetric("syncLabel","DMR")
            testContext.setMetric("syncedHere",true)
            tryVerify(function () { return label.text === "DMR" },
                      2000, "a locked decoder did not name what it locked to")

            testContext.setMetric("syncedHere",false)
            testContext.setMetric("syncLabel","")
        }

        // A call in progress is the payoff, and it belongs next to the lock that
        // produced it rather than on a screen the user has to leave this one for.
        function test_17_the_strip_shows_a_call_in_progress() {
            var screen = screenLoader.item
            var call = findChild(screen, "spectrumCallLabel")
            verify(call !== null, "the call label is missing")
            verify(!call.visible, "an idle screen showed a call")

            testContext.setMetric("slot1TgText","1201")
            testContext.setMetric("slot1CallState",2)
            tryVerify(function () { return call.visible && call.text === "1201" },
                      2000, "an active call did not reach the strip")

            // A call whose target has not decoded has no target text (the view
            // leaves it empty, never "0", issue #773): nothing to name.
            testContext.setMetric("slot1TgText","")
            tryVerify(function () { return !call.visible }, 2000,
                      "an unidentified call was shown with a target")

            testContext.setMetric("slot1CallState",0)
            testContext.setMetric("slot1TgText","")
            tryVerify(function () { return !call.visible })
        }

        // An active call on slot 1 whose target has not decoded (a private call heard source-first, a DMR call whose
        // IDs could not be read) leaves slot 2's talkgroup named: the first active call that has a target is.
        function test_17a_an_unnamed_slot_1_call_leaves_slot_2_named() {
            var call = findChild(screenLoader.item, "spectrumCallLabel")
            try {
                testContext.setMetric("slot1TgText","")
                testContext.setMetric("slot1CallState",2)
                testContext.setMetric("slot2TgText","456")
                testContext.setMetric("slot2CallState",2)
                tryVerify(function () { return call.visible && call.text === "456" }, 2000,
                          "slot 1's empty target hid slot 2's talkgroup")
                testContext.setMetric("slot1TgText","1201")
                tryVerify(function () { return call.visible && call.text === "1201" }, 2000,
                          "slot 1's talkgroup is no longer named first")
            } finally {
                testContext.setMetric("slot1CallState",0)
                testContext.setMetric("slot1TgText","")
                testContext.setMetric("slot2CallState",0)
                testContext.setMetric("slot2TgText","")
            }
        }

        // A standing frequency offset is the symptom of a PPM correction that does
        // not match this dongle — the one setting nobody can verify when they type
        // it. Shown only once something is locked, because before that it is noise.
        function test_17b_the_strip_shows_a_frequency_offset_worth_acting_on() {
            var screen = screenLoader.item
            var cfo = findChild(screen, "spectrumCfoLabel")
            verify(cfo !== null, "the offset label is missing")

            testContext.setMetric("syncedHere",false)
            testContext.setMetric("cfoHz",900.0)
            tryVerify(function () { return !cfo.visible }, 2000,
                      "an offset was shown with nothing locked")

            testContext.setMetric("syncedHere",true)
            tryVerify(function () { return cfo.visible && cfo.text === "900 Hz" }, 2000,
                      "a large offset was not shown")

            // A few Hz is normal and is not worth a reading.
            testContext.setMetric("cfoHz",4.0)
            tryVerify(function () { return !cfo.visible }, 2000,
                      "a negligible offset was still reported")

            testContext.setMetric("cfoHz",0.0)
            testContext.setMetric("syncedHere",false)
        }

        // An SNR that rounds to zero reads "0.0 dB", never "-0.0 dB" (issue #669).
        function test_snr_rounding_to_zero_has_no_sign() {
            var snr = findChild(screenLoader.item, "spectrumSnr")
            verify(snr !== null, "the SNR label is missing")
            testContext.setMetric("snrValid", true)
            testContext.setMetric("snrDb", -0.04)
            tryCompare(snr, "text", "0.0 dB")
            testContext.setMetric("snrDb", -3.26)
            tryCompare(snr, "text", "-3.3 dB")
            testContext.setMetric("snrValid", false)
            testContext.setMetric("snrDb", 0.0)
        }

        function setIdentity(protocol, tokens, text, live) {
            testContext.setMetric("carrierIdentityProtocol", protocol)
            testContext.setMetric("carrierIdentityTokens", tokens)
            testContext.setMetric("carrierIdentityText", text)
            testContext.setMetric("carrierIdentityLive", live)
        }

        function clearIdentity() {
            tc.setIdentity("", [], "", false)
            testContext.setMetric("syncedHere", false)
            testContext.setMetric("syncLabel", "")
            testContext.setMetric("radioInput", true)
            testContext.setMetric("slot1CallState", 0)
            testContext.setMetric("slot1TgText", "")
            testContext.setMetric("cfoHz", 0.0)
            root.width = 420
            Ui.Theme.resetFontScale()
        }

        // The right edge of an item, in the strip's coordinates.
        function rightIn(strip, item) {
            return item.mapToItem(strip, item.width, 0).x
        }

        // Discovering systems means telling one site from the next: the colour
        // code, NAC or RAN the carrier sent goes on the line under the lock.
        function test_17c_the_strip_names_the_system_on_this_carrier() {
            var screen = screenLoader.item
            var identity = findChild(screen, "spectrumIdentityLabel")
            verify(identity !== null, "the identity line is missing")
            tc.clearIdentity()
            compare(identity.text, "", "a carrier with no identity showed one")

            testContext.setMetric("syncLabel", "DMR")
            testContext.setMetric("syncedHere", true)
            tc.setIdentity("DMR", ["CC 1", "Rest LSN 3"], "DMR · CC 1 · Rest LSN 3 · Capacity Plus", true)
            tryVerify(function () { return identity.text === "CC 1 · Rest LSN 3" }, 2000,
                      "a live identity was not shown under its lock: " + identity.text)
            compare(identity.color, Ui.Theme.textPrimary)
            verify(identity.Accessible.name.indexOf("CC 1") >= 0, "the identity has no accessible name")
            verify(identity.Accessible.name.indexOf("last heard") < 0)

            // Lost: what was last heard here, dimmed and named, since line 1 no
            // longer says which protocol it belongs to.
            testContext.setMetric("syncedHere", false)
            tryVerify(function () { return identity.text === "DMR · CC 1 · Rest LSN 3" }, 2000,
                      "a retained identity did not name its protocol: " + identity.text)
            compare(identity.color, Ui.Theme.textSubdued)
            verify(identity.Accessible.name.indexOf("last heard") >= 0, "a retained identity read as live")

            // A sync hold naming another protocol is the same case.
            testContext.setMetric("syncLabel", "YSF")
            testContext.setMetric("syncedHere", true)
            tc.setIdentity("DMR", ["CC 1", "Rest LSN 3"], "DMR · CC 1 · Rest LSN 3", false)
            tryVerify(function () { return identity.text === "DMR · CC 1 · Rest LSN 3" }, 2000,
                      "an identity was attributed to the protocol on line 1")
            tc.clearIdentity()
        }

        // Whole tokens or none: "SYS" cut from its value is worse than no "SYS".
        function test_17d_a_narrow_strip_drops_whole_tokens() {
            var screen = screenLoader.item
            var identity = findChild(screen, "spectrumIdentityLabel")
            var lines = findChild(screen, "spectrumStatusLines")
            var tokens = ["NAC 293", "SYS 348", "RFSS 3", "SITE 21", "WACN BEE00"]
            tc.clearIdentity()
            testContext.setMetric("syncLabel", "P25")
            testContext.setMetric("syncedHere", true)
            tc.setIdentity("P25", tokens, "P25 · NAC 293 · SYS 348 · RFSS 3 · SITE 21 · WACN BEE00", true)

            var widths = [420, 360, 300, 240]
            for (var w = 0; w < widths.length; w++) {
                root.width = widths[w]
                tryVerify(function () { return identity.text.length > 0 })
                wait(0)
                var text = identity.text
                var cut = text.length > 2 && text.slice(-2) === " …"
                var shown = (cut ? text.slice(0, -2) : text).split(" · ")
                for (var i = 0; i < shown.length; i++)
                    compare(shown[i], tokens[i], "token " + i + " was cut at " + widths[w] + " px: " + text)
                compare(cut, shown.length < tokens.length, "an ellipsis disagrees with what was dropped: " + text)
                verify(identity.implicitWidth <= lines.width + 0.5,
                       "the line overflows at " + widths[w] + " px: " + identity.implicitWidth + " > " + lines.width)
                verify(!identity.truncated, "the Text elided a token at " + widths[w] + " px")
            }
            verify(identity.text.slice(-2) === " …", "the narrowest strip kept every token")
            tc.clearIdentity()
        }

        // Issue #802 B12: a textual target and a carrier's identity come off
        // the air, so a "<b>" in them is drawn and measured as written, never
        // as markup (the identity line fits whole tokens by their raw width).
        function verifyDrawnAsWritten(text, tag) {
            var mirror = Qt.createQmlObject("import QtQuick; Text { visible: false; textFormat: Text.PlainText }", root)
            mirror.font = text.font
            mirror.text = text.text
            var plainWidth = mirror.implicitWidth
            mirror.destroy()
            verify(Math.abs(text.implicitWidth - plainWidth) <= 0.5, tag + " draws as written: " + text.implicitWidth + " vs " + plainWidth)
            compare(text.textFormat, Text.PlainText, tag + " is plain text")
        }
        function test_17e_received_text_draws_as_written() {
            var screen = screenLoader.item
            var call = findChild(screen, "spectrumCallLabel")
            var identity = findChild(screen, "spectrumIdentityLabel")
            tc.clearIdentity()
            try {
                testContext.setMetric("slot1TgText", "<b>KC1ABC</b>")
                testContext.setMetric("slot1CallState", 2)
                tryCompare(call, "text", "<b>KC1ABC</b>")
                verifyDrawnAsWritten(call, "the call label")
                testContext.setMetric("syncLabel", "M17")
                testContext.setMetric("syncedHere", true)
                tc.setIdentity("M17", ["<b>CAN</b> 7"], "M17 · <b>CAN</b> 7", true)
                tryCompare(identity, "text", "<b>CAN</b> 7")
                verifyDrawnAsWritten(identity, "the identity line")
            } finally {
                tc.clearIdentity()
            }
        }

        // The ellipsis needs room too: a first token that fits only without it
        // is shown alone rather than handed to the Text to cut.
        function test_17d2_the_ellipsis_never_cuts_a_token_that_fits() {
            var fm = { advanceWidth: function (s) { return s.length * 10 } }
            var tokens = ["SITE 255 [FF]", "SYS 3"]
            compare(Util.fitTokens(tokens, 135, fm, " · ", " …"), "SITE 255 [FF]")
            compare(Util.fitTokens(tokens, 150, fm, " · ", " …"), "SITE 255 [FF] …")
            compare(Util.fitTokens(tokens, 210, fm, " · ", " …"), "SITE 255 [FF] · SYS 3")
            // Wider than the line on its own: the Text elides it.
            compare(Util.fitTokens(tokens, 100, fm, " · ", " …"), "SITE 255 [FF] …")
            compare(Util.fitTokens([], 100, fm, " · ", " …"), "")
        }

        // Both lines end where the Radio button begins; with no button, at the
        // strip's edge. The talkgroup gives way first, then the offset.
        function test_17e_both_lines_stay_clear_of_the_radio_button() {
            var screen = screenLoader.item
            var strip = findChild(screen, "spectrumStatusStrip")
            var lines = findChild(screen, "spectrumStatusLines")
            var button = findChild(screen, "spectrumRadioButton")
            var call = findChild(screen, "spectrumCallLabel")
            var cfo = findChild(screen, "spectrumCfoLabel")
            var identity = findChild(screen, "spectrumIdentityLabel")
            tc.clearIdentity()
            testContext.setMetric("syncLabel", "P25")
            testContext.setMetric("syncedHere", true)
            testContext.setMetric("cfoHz", -900.0)
            testContext.setMetric("slot1TgText", "Fire Dispatch North Mutual Aid 3")
            testContext.setMetric("slot1CallState", 2)
            tc.setIdentity("P25", ["NAC 293", "SYS 348", "RFSS 3", "SITE 21", "WACN BEE00"], "P25 · NAC 293", true)

            var widths = [420, 360]
            for (var w = 0; w < widths.length; w++) {
                root.width = widths[w]
                tryVerify(function () { return button.visible && call.visible })
                wait(0)
                var edge = button.mapToItem(strip, 0, 0).x
                verify(tc.rightIn(strip, lines) <= edge, "the lines run under the button at " + widths[w] + " px")
                verify(tc.rightIn(strip, call) <= tc.rightIn(strip, lines) + 0.5,
                       "the talkgroup overflows at " + widths[w] + " px")
                verify(call.truncated || call.width >= call.implicitWidth, "the talkgroup neither fits nor elides")
                if (cfo.visible)
                    verify(tc.rightIn(strip, cfo) <= tc.rightIn(strip, lines) + 0.5)
                verify(identity.implicitWidth <= lines.width + 0.5)
            }

            testContext.setMetric("radioInput", false)
            tryVerify(function () { return !button.visible })
            verify(Math.abs(tc.rightIn(strip, lines) - strip.width) < 0.5, "without the button the lines stopped short")
            tc.clearIdentity()
        }

        // Large text grows the strip instead of overlapping the waterfall, and
        // the first line stays put whether or not the second has anything to say.
        function test_17f_large_text_grows_the_strip_and_line_one_holds_still() {
            var screen = screenLoader.item
            var strip = findChild(screen, "spectrumStatusStrip")
            var lines = findChild(screen, "spectrumStatusLines")
            var sync = findChild(screen, "spectrumSyncLabel")
            var area = findChild(screen, "spectrumTapArea")
            var button = findChild(screen, "spectrumRadioButton")
            tc.clearIdentity()
            testContext.setMetric("syncLabel", "DMR")
            testContext.setMetric("syncedHere", true)
            wait(0)
            var height = strip.height
            compare(height, button.height, "the strip grew at the default text size")
            var before = sync.mapToItem(strip, 0, 0).y

            tc.setIdentity("DMR", ["CC 1", "Rest LSN 3"], "DMR · CC 1 · Rest LSN 3", true)
            tryVerify(function () { return findChild(screen, "spectrumIdentityLabel").text.length > 0 })
            wait(0)
            compare(strip.height, height, "an identity changed the strip's height")
            compare(sync.mapToItem(strip, 0, 0).y, before, "line 1 moved when line 2 filled")

            var scales = [1.3, 1.6]
            for (var s = 0; s < scales.length; s++) {
                Ui.Theme.fontScale = scales[s]
                wait(0)
                verify(strip.height >= lines.implicitHeight, "two lines do not fit at " + scales[s])
                verify(area.mapToItem(strip, 0, 0).y >= lines.implicitHeight, "the waterfall overlaps the lines at " + scales[s])
            }
            tc.clearIdentity()
        }

        // Gain, squelch, modulation and decode are what decide whether a signal
        // on the waterfall becomes audio. Reaching them used to mean stopping the
        // session, so the panel is available even where tuning is not.
        function test_18_the_radio_panel_opens_in_both_intents() {
            var screen = screenLoader.item
            var button = findChild(screen, "spectrumRadioButton")
            var panel = findChild(screen, "radioSheet")
            verify(button !== null, "the radio button is missing")
            verify(panel !== null, "the radio panel is missing")

            screen.exploring = false
            tryVerify(function () { return screen.viewOnly })
            verify(button.visible, "a view-only session hid the radio settings")

            screen.exploring = true
            verify(button.visible)
            verify(!panel.visible)
            panel.open()
            verify(panel.visible)
            findChild(screen, "radioSheetDone").clicked()
            verify(!panel.visible)
        }

        // Each control asks the engine for an absolute value. It derives that value
        // from what the engine reports, except while one of its own requests is
        // still outstanding — which it must, or taps inside one poll are lost.
        function test_19_the_radio_panel_changes_the_radio() {
            var screen = screenLoader.item
            var panel = findChild(screen, "radioSheet")
            panel.open()

            testContext.setMetric("tunerGainDb",30)
            tryVerify(function () { return metrics.tunerGainDb === 30 })
            findChild(screen, "radioGainUp").clicked()
            compare(testContext.lastGainDb(), 31)

            // Taps land faster than the 250 ms mirror is republished, and the
            // command is a coalescible setter: stepping from the reading would have
            // every tap inside one poll ask for the same value, and the queue would
            // merge them into one. Five taps have to be five steps.
            for (var i = 0; i < 4; i++)
                findChild(screen, "radioGainUp").clicked()
            compare(testContext.lastGainDb(), 35)
            compare(findChild(screen, "radioGainValue").text, "35 dB")

            // And down from what was asked for, not from the stale reading.
            findChild(screen, "radioGainDown").clicked()
            compare(testContext.lastGainDb(), 34)

            // The request only stands in for the reading while it is outstanding: a
            // command can be refused, and the panel must not go on showing a gain
            // the radio never took.
            panel.forgetRequests()
            compare(findChild(screen, "radioGainValue").text, "30 dB")

            // Clamped to what the tuner actually offers, so the panel cannot ask
            // for a gain the backend will only refuse — and a step that changes no
            // setting is not sent at all, because every accepted gain command
            // restarts the dongle and drops the audio and the spectrum with it.
            testContext.setMetric("tunerGainDb",49)
            tryVerify(function () { return metrics.tunerGainDb === 49 })
            panel.forgetRequests()
            var atCeiling = testContext.gainCalls()
            findChild(screen, "radioGainUp").clicked()
            compare(testContext.gainCalls(), atCeiling,
                    "a step at the ceiling restarted the dongle to change nothing")
            testContext.setMetric("tunerGainDb",0)
            tryVerify(function () { return metrics.tunerGainDb === 0 })
            panel.forgetRequests()
            var atFloor = testContext.gainCalls()
            findChild(screen, "radioGainDown").clicked()
            compare(testContext.gainCalls(), atFloor,
                    "a step at the floor restarted the dongle to change nothing")

            findChild(screen, "radioSquelchUp").clicked()
            verify(Math.abs(testContext.lastSquelchDb() - (-115)) < 0.001)

            // A squelch that is off has to say so. Rendered as "-120 dB" there was
            // no way to tell it from a threshold set at the display floor, and no
            // way to ask for it back once stepped away from.
            panel.forgetRequests()
            testContext.setMetric("squelchOff", true)
            tryVerify(function () { return metrics.squelchOff === true })
            var squelchReadout = findChild(screen, "radioSquelchValue")
            compare(squelchReadout.text, "off")

            var atOff = testContext.squelchCalls()
            findChild(screen, "radioSquelchDown").clicked()
            compare(testContext.squelchCalls(), atOff,
                    "a step below off asked the dongle for something")

            findChild(screen, "radioSquelchUp").clicked()
            verify(Math.abs(testContext.lastSquelchDb() - (-120)) < 0.001)

            // And stepping down past the floor asks for off, rather than pinning
            // at a threshold the user cannot get out of.
            panel.forgetRequests()
            testContext.setMetric("squelchOff", false)
            tryVerify(function () { return metrics.squelchOff === false })
            compare(squelchReadout.text, "-120 dB")
            findChild(screen, "radioSquelchDown").clicked()
            compare(testContext.lastSquelchDb(), 0)
            compare(squelchReadout.text, "off")
            panel.forgetRequests()

            // PPM is chosen once, by someone with no way to tell if it was right.
            findChild(screen, "radioPpmUp").clicked()
            compare(testContext.lastPpm(), 1)
            findChild(screen, "radioPpmDown").clicked()
            compare(testContext.lastPpm(), 0)
            panel.forgetRequests()
            findChild(screen, "radioPpmDown").clicked()
            compare(testContext.lastPpm(), -1)

            // QPSK is the simulcast answer, and picking it must ask for that state
            // rather than for "the other one".
            findChild(screen, "radioModulation").selected(1)
            compare(testContext.lastModulation(), 1)
            findChild(screen, "radioModulation").selected(0)
            compare(testContext.lastModulation(), 0)

            // GFSK is a state the session arrives in on its own — the DMR and
            // EDACS/ProVoice presets select it — so it has to be offered as a
            // choice too, or the first press above is a one-way door out of it.
            compare(findChild(screen, "radioModulation").model.length, 3)
            findChild(screen, "radioModulation").selected(2)
            compare(testContext.lastModulation(), 2)

            // And it has to read back as itself rather than as C4FM, or the
            // control claims a modulation the decoder is not on.
            testContext.setMetric("modulation", 2)
            compare(findChild(screen, "radioModulation").currentIndex, 2)
            testContext.setMetric("modulation", 0)

            // Every one of those presses has to leave the panel open. The scrim
            // dismisses on a tap, and a handler on the panel cannot stop that —
            // handlers never take exclusive grabs — so the scrim has to decide by
            // where the tap landed, or the panel closes on its own first button.
            verify(panel.visible, "the panel closed while its controls were used")
            verify(panel.hitsPanel(root.width / 2, root.height / 2),
                   "the panel does not claim its own centre")
            verify(!panel.hitsPanel(root.width / 2, 4),
                   "the panel claimed the scrim above it")

            panel.visible = false
            testContext.setMetric("tunerGainDb",30)
        }

        // The chips must send the preset the flag means, and the modulation chip
        // must not appear among them at all — it changes nothing here.
        function test_20_the_decode_chips_send_a_preset() {
            var screen = screenLoader.item
            var panel = findChild(screen, "radioSheet")
            panel.open()

            verify(findChild(screen, "radioDecode_P25 LSM") === null,
                   "the simulcast modulation chip appeared as a decode choice")

            var dmr = findChild(screen, "radioDecode_DMR")
            verify(dmr !== null, "the DMR chip is missing")
            dmr.clicked()
            // DSDCFG_MODE_DMR. The mapping behind this is the production one, so
            // the number is the enum's own — if it ever renumbers, this fails and
            // someone has to look at what else reads it.
            compare(testContext.lastDecodeMode(), 4)

            // Selection reads the engine, not the tap: the fixture reports auto,
            // so Auto is the chip that shows as chosen.
            var auto = findChild(screen, "radioDecode_Auto")
            verify(auto !== null, "the auto chip is missing")
            verify(auto.selected, "the panel did not show the engine's own mode")
            verify(!dmr.selected, "a tapped chip showed as chosen before the engine agreed")

            panel.visible = false
        }

        // TapHandlers never take exclusive grabs, so a tap on a sheet also lands
        // on the spectrum behind it. Left alone, every press of a button on the
        // radio panel also retunes the receiver — the panel closes and the radio
        // has moved somewhere nobody asked for.
        function test_21_a_tap_on_a_sheet_never_reaches_the_spectrum() {
            var screen = screenLoader.item
            var sheets = [findChild(screen, "radioSheet"),
                          findChild(screen, "spectrumGoToSheet"),
                          findChild(screen, "spectrumExploreConfirm")]

            for (var i = 0; i < sheets.length; i++) {
                verify(sheets[i] !== null, "a sheet is missing")
                testContext.resetCommands()
                sheets[i].visible = true
                verify(screen.sheetOpen, "an open sheet did not shield the spectrum")

                // Straight through the middle of the panel, where its own controls are.
                mouseClick(tc.area, tc.xOf(testContext.spectrumPeakHz()), tc.area.height * 0.5)
                tc.wait(50)
                compare(testContext.manualTuneCalls(), 0,
                        "a tap on a sheet retuned the receiver behind it")

                sheets[i].visible = false
            }
            verify(!screen.sheetOpen)
        }

        // The axis has to follow the viewport, not freeze on the first frame.
        function test_06_the_axis_labels_follow_the_zoom() {
            spectrum.resetView()
            var wide = spectrum.axisTicks(5)
            verify(wide.length > 0, "no axis labels at 1x")

            spectrum.zoom = 8.0
            var tight = spectrum.axisTicks(5)
            verify(tight.length > 0, "no axis labels at 8x")
            // A narrower window means finer steps between labels.
            verify(tight[0].freqHz !== wide[0].freqHz || tight.length !== wide.length,
                   "the axis did not change with the zoom")
            spectrum.resetView()
        }

        // Where the receiver is, on a picture whose whole point is showing where
        // signals are. The frame's center bin IS the tuned frequency, so at 1x
        // this sits mid-screen and only moves once the view is panned or zoomed.
        function test_22_the_marker_sits_where_the_receiver_is() {
            var marker = findChild(screenLoader.item, "spectrumTunerMarker")
            verify(marker !== null, "the tuner marker is missing")
            verify(marker.onScreen, "the marker is off screen at rest")
            verify(Math.abs(marker.xFraction - 0.5) < 0.01,
                   "at rest the marker is at " + marker.xFraction + ", not mid-screen")

            // Pan the viewport and the marker must travel with the spectrum.
            spectrum.zoom = 4.0
            spectrum.viewOffsetHz = spectrum.spanHz * 0.1
            var want = (spectrum.centerFreqHz - spectrum.viewLowHz) / spectrum.viewSpanHz
            verify(Math.abs(marker.xFraction - want) < 0.001,
                   "panned, the marker is at " + marker.xFraction + " not " + want)
            spectrum.resetView()
        }

        // The column is the channel the demodulator is filtering, so it has to be
        // that wide against the view — not a fixed number of pixels that would lie
        // at every zoom but one.
        function test_23_the_channel_column_is_as_wide_as_the_channel() {
            var marker = findChild(screenLoader.item, "spectrumTunerMarker")
            testContext.setMetric("channelBandwidthHz", 12500)
            var want = 12500 / spectrum.viewSpanHz
            verify(Math.abs(marker.bandWidthFraction - want) < 1e-6,
                   "column is " + marker.bandWidthFraction + " of the view, want " + want)

            // Zoomed 4x the same channel covers four times the screen.
            spectrum.zoom = 4.0
            want = 12500 / spectrum.viewSpanHz
            verify(Math.abs(marker.bandWidthFraction - want) < 1e-6, "the column ignored the zoom")
            spectrum.resetView()
        }

        // Before the demodulator reports a profile there is no honest width to
        // draw. The line still says where the receiver is; the column says nothing
        // rather than claiming zero width.
        function test_24_an_unknown_channel_width_draws_no_column() {
            var marker = findChild(screenLoader.item, "spectrumTunerMarker")
            testContext.setMetric("channelBandwidthHz", 0)
            compare(marker.bandWidthFraction, 0)
            verify(marker.onScreen, "the marker vanished with the column")
            testContext.setMetric("channelBandwidthHz", 12500)
        }

        // Zoomed in and panned to the far edge, the receiver is genuinely not on
        // screen. Drawing the marker clamped to the edge would put it on a carrier
        // it is not tuned to, so it hides and an edge hint points the way back.
        function test_25_the_marker_hides_when_the_receiver_is_off_screen() {
            var marker = findChild(screenLoader.item, "spectrumTunerMarker")
            spectrum.zoom = 8.0
            spectrum.viewOffsetHz = spectrum.spanHz
            verify(!marker.onScreen, "the marker claims to be on screen at the far edge")
            var hint = findChild(screenLoader.item, "spectrumTunerEdgeHint")
            verify(hint !== null && hint.visible, "nothing points back toward the receiver")
            spectrum.resetView()
            verify(marker.onScreen, "the marker did not come back")
        }

        // Locked to a saved system, or with trunking holding the tuner, is
        // exactly when "what am I on?" matters most — so the marker belongs to
        // the picture, not to the tuning controls that disappear in view-only.
        function test_25b_the_marker_survives_view_only() {
            var marker = findChild(screenLoader.item, "spectrumTunerMarker")
            testContext.setMetric("tunerControlled", true)
            verify(screenLoader.item.viewOnly, "the screen did not go view-only")
            verify(marker.visible && marker.onScreen, "the marker vanished in view-only")
            testContext.setMetric("tunerControlled", false)
        }

        // The fractions are covered; the pixels are not. Dropping the centring term
        // would leave every other marker case green while the column sat half its own
        // width off the carrier it is naming.
        function test_25c_the_column_is_centred_on_the_hairline() {
            var marker = findChild(screenLoader.item, "spectrumTunerMarker")
            var column = findChild(screenLoader.item, "spectrumTunerColumn")
            var hairline = findChild(screenLoader.item, "spectrumTunerHairline")
            verify(column !== null && hairline !== null, "the marker's parts are missing")
            verify(Math.abs((column.x + column.width / 2) - (hairline.x + hairline.width / 2)) <= 1,
                   "the column centre is at " + (column.x + column.width / 2)
                   + " but the hairline is at " + (hairline.x + hairline.width / 2))
        }

        // The rail looked like a slider and was not one — you could not drag it,
        // and it clamped to a band the tuner reaches far outside of. It is now a
        // coarse tuner over a local window, and the ONLY hard stops are the
        // tuner's own.
        function test_26_the_rail_window_follows_the_receiver() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            verify(rail !== null, "the band rail is missing")
            verify(Math.abs(rail.lowHz - (rail.tunedHz - rail.windowHz / 2)) < 1,
                   "the window is not centred on the receiver")
            verify(Math.abs((rail.highHz - rail.lowHz) - rail.windowHz) < 1,
                   "the window is not one window wide")
        }

        // One retune, on release. A tune per drag frame would block the engine
        // thread up to 500 ms each time.
        function test_27_a_rail_drag_retunes_once_on_release() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            var from = rail.tunedHz

            rail.beginDrag()
            for (var i = 1; i <= 5; i++)
                rail.dragBy(i * 20, 400)
            compare(testContext.manualTuneCalls(), 0)

            var want = rail.pendingHz
            verify(want > from, "dragging right did not walk up the band")
            rail.endDrag(false)
            compare(testContext.manualTuneCalls(), 1)
            verify(Math.abs(testContext.lastManualTuneHz() - want) <= 1,
                   "tuned to " + testContext.lastManualTuneHz() + " but the rail asked for " + want)
        }

        // The big mono readout is the number being steered, so it has to show the
        // pending frequency — and show that it is pending.
        function test_28_the_readout_previews_the_pending_frequency() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            var readout = findChild(screenLoader.item, "spectrumCenterReadout")
            var atRest = readout.text

            rail.beginDrag()
            rail.dragBy(120, 400)
            verify(readout.text !== atRest, "the readout ignored the drag")
            verify(readout.text.indexOf((rail.pendingHz / 1.0e6).toFixed(2)) === 0,
                   "the readout shows " + readout.text + " not the pending " + rail.pendingHz)
            compare(testContext.manualTuneCalls(), 0)

            rail.endDrag(false)
            verify(!rail.dragging, "the rail is still dragging after release")
        }

        // A second drag started while the first one's retune is still in flight has
        // to carry on from the frequency the rail is showing. Seeded from tunedHz
        // instead, the knob snaps back to where the receiver still is and the nudge
        // is measured from a frequency the user has already left — so fine-tuning a
        // move undoes it.
        function test_28b_a_drag_during_a_settle_continues_from_the_preview() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            var before = rail.tunedHz

            rail.beginDrag()
            rail.dragBy(120, 400)
            var firstWant = rail.pendingHz
            rail.endDrag(false)
            verify(rail.settling, "the rail did not hold the preview through the retune")
            compare(rail.settleHz, firstWant)

            // The engine has not landed yet: tunedHz is still the old frequency.
            compare(rail.tunedHz, before)
            rail.beginDrag()
            compare(rail.dragStartHz, firstWant)
            compare(rail.pendingHz, firstWant)
            rail.dragBy(40, 400)
            verify(rail.pendingHz > firstWant,
                   "the second drag went to " + rail.pendingHz + ", behind the first at " + firstWant)
            rail.endDrag(true)
        }

        // A tune the screen turned down leaves nothing to wait for, so the preview
        // must not sit on a frequency nobody is on until the timeout gives up.
        function test_28c_a_refused_tune_drops_the_preview() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            rail.beginDrag()
            rail.dragBy(120, 400)
            rail.endDrag(false)
            verify(rail.settling, "the accepted tune did not hold the preview")

            rail.cancelSettle()
            verify(!rail.settling, "the refused tune kept the preview")
            compare(rail.displayHz, rail.tunedHz)
        }

        // A drag that ended for any reason other than the finger lifting is not a
        // request to move the receiver.
        function test_29_a_cancelled_rail_drag_never_retunes() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            rail.beginDrag()
            rail.dragBy(200, 400)
            rail.endDrag(true)
            compare(testContext.manualTuneCalls(), 0)
        }

        // The tuner's own limits are the only wall. Dragging past one stops there
        // rather than offering a frequency nothing can reach.
        function test_30_the_rail_clamps_at_the_tuner_limits() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            rail.beginDrag()
            rail.dragBy(-100000, 400)
            verify(Math.abs(rail.pendingHz - 24.0e6) <= 1,
                   "a huge drag down landed at " + rail.pendingHz + ", not the tuner's low limit")
            rail.endDrag(true)

            rail.beginDrag()
            rail.dragBy(100000, 400)
            verify(Math.abs(rail.pendingHz - 1766.0e6) <= 1,
                   "a huge drag up landed at " + rail.pendingHz + ", not the tuner's high limit")
            rail.endDrag(true)
        }

        // Near a tuner limit the window stops sliding and the knob moves off centre
        // instead — the alternative is a window running off the end of what the
        // hardware can reach, with the receiver still nominally in the middle of it.
        function test_30b_the_window_stops_at_the_tuner_ends_and_the_knob_moves() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            var was = rail.tunedHz

            rail.tunedHz = 30.0e6
            verify(Math.abs(rail.lowHz - 24.0e6) <= 1, "the window ran below the tuner's low end")
            verify(Math.abs((rail.highHz - rail.lowHz) - rail.windowHz) <= 1,
                   "the window narrowed instead of sliding")

            rail.tunedHz = 1760.0e6
            verify(Math.abs(rail.highHz - 1766.0e6) <= 1, "the window ran above the tuner's high end")
            verify(Math.abs((rail.highHz - rail.lowHz) - rail.windowHz) <= 1,
                   "the window narrowed instead of sliding")

            rail.tunedHz = was
        }

        // Touching the rail is taking over, exactly like touching the spectrum.
        function test_31_grabbing_the_rail_stops_a_sweep() {
            var screen = screenLoader.item
            var rail = findChild(screen, "spectrumBandRail")
            screen.startSweep()
            verify(screen.sweeping, "the sweep did not start")
            rail.beginDrag()
            verify(!screen.sweeping, "the sweep survived a rail grab")
            rail.endDrag(true)
        }

        // The handler itself, not just the arithmetic behind it. Every other rail case
        // calls the drag functions directly, so deleting the DragHandler would leave
        // them all green — and a rail that looks draggable and is not is precisely the
        // defect this control was built to remove.
        function test_33_the_rail_handler_is_actually_wired() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            mouseDrag(rail, rail.width * 0.5, rail.height / 2, rail.width * 0.25, 0)
            tryVerify(function () { return testContext.manualTuneCalls() === 1 }, 5000,
                      "dragging the rail itself never asked for a tune")
        }

        // The number being steered must not snap back to the old frequency the instant
        // the finger lifts. A retune blocks the engine up to 500 ms, and a readout that
        // reverts and then re-applies reads as the drag having been refused.
        //
        // The final assignment below sets rail.tunedHz directly, which detaches its
        // binding to screen.tunedHz for the rest of the run (a known trap already in
        // play by test_30b above) — and unlike test_30b, this does not restore the
        // original value afterward, so it leaves the rail off by the drag amount for
        // anything that runs later. Kept last in the file so nothing added below it
        // casually assumes the binding still lives.
        //
        // That said, "last in the file" is not "last to run": TestCase sorts its
        // test_* functions in ascending alphabetical order of their name rather than
        // file order (TestCase.qml documents this), and "test_32" sorts and runs
        // before "test_33" regardless of which is written first. test_33 tolerates
        // running afterward on purpose — it only asserts that dragging the handle asks
        // for one tune and never reads rail.tunedHz, so the value this test leaves
        // behind does not reach it.
        function test_32_the_preview_holds_through_the_release() {
            var rail = findChild(screenLoader.item, "spectrumBandRail")
            var readout = findChild(screenLoader.item, "spectrumCenterReadout")
            rail.beginDrag()
            rail.dragBy(120, 400)
            var want = rail.pendingHz
            rail.endDrag(false)

            verify(rail.settling, "the rail stopped previewing the moment the drag ended")
            verify(Math.abs(rail.displayHz - want) <= 1,
                   "after release the rail shows " + rail.displayHz + ", not the requested " + want)
            verify(readout.text.indexOf((want / 1.0e6).toFixed(2)) === 0,
                   "the readout reverted to " + readout.text + " before the tune landed")

            // The tuner arriving is what ends the preview.
            rail.tunedHz = want
            verify(!rail.settling, "the preview outlived the tune landing")
        }
    }
}
