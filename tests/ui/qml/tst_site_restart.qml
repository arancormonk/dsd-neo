// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtTest
Item {
    width: 420; height: 900
    Loader { id: loader; source: uiDir + "/Main.qml" }
    TestCase {
        name: "SiteRestart"
        when: windowShown
        function init() {
            testContext.useLifecycleHost(true, true)
            testContext.setDelayedStop(true)
            prefs.setLocationFix(0, 0, 0)
            while (savedSystems.count) savedSystems.remove(0)
            for (var i = 0; i < 2; i++)
                savedSystems.add({name:"Site " + i, sourceType:"rtltcp", host:"127.0.0.1", port:1234,
                                  freqMhz:"851.5", rrSid:12, rrSiteId:100+i})
            loader.item.startSystem(0)
            testContext.setLifecyclePhase(2)
        }
        function cleanup() {
            findChild(loader.item, "siteChooserSheet").visible = false
            loader.item.cancelPendingRestart()
            testContext.setDelayedStop(false)
            prefs.setLocationFix(0, 0, 0)
            testContext.useLifecycleHost(false)
            while (savedSystems.count) savedSystems.remove(0)
        }
        function visualNamed(item, name) {
            if (!item) return null
            if (item.objectName === name) return item
            var children = item.children || []
            for (var i = 0; i < children.length; ++i) {
                var found = visualNamed(children[i], name)
                if (found) return found
            }
            return item.contentItem ? visualNamed(item.contentItem, name) : null
        }
        function clickChooserEntry(name) {
            var button = null
            tryVerify(function() { button = visualNamed(loader.item.contentItem, name); return button !== null })
            var chooser = findChild(loader.item, "siteChooserSheet")
            verify(button !== null && chooser !== null)
            tryCompare(button, "visible", true)
            tryCompare(button, "enabled", true)
            waitForRendering(button)
            verify(button.width >= 44 && button.height >= 44, "Site entry must have a touch target")
            mouseClick(button, button.width / 2, button.height / 2)
            tryCompare(chooser, "visible", true)
            compare(chooser.groupUid, savedSystems.get(0).uid)
        }
        function test_retry_saved_after_failure() {
            testContext.setLifecyclePhase(4)
            decoderHost.requestLocalDeviceAccess()
            loader.item.startSystem(0)
            compare(decoderHost.sessionState, 1)
            testContext.setLifecyclePhase(2)
            compare(loader.item.sessionSystem.uid, savedSystems.get(0).uid)
        }
        function test_failed_chooser_recovery() {
            testContext.setDelayedStop(false)
            testContext.setLifecyclePhase(4)
            var chooser = findChild(loader.item, "siteChooserSheet")
            chooser.openFor(0)
            var recover = findChild(chooser, "siteRecoverButton")
            verify(recover !== null)
            verify(recover.visible)
            recover.clicked()
            compare(decoderHost.sessionState, 0)
            chooser.choose(1)
            compare(decoderHost.sessionState, 1)
            compare(loader.item.sessionSystem.uid, savedSystems.get(1).uid)
        }
        function test_nearby_back_chooser_reopen() {
            testContext.setLifecyclePhase(0)
            // Onboarding not done, Home never shows, so opening RadioReference
            // over the chooser hides no Listen that would close it: only the
            // chooser's own handling of a new location owner retires its
            // request, whatever an earlier test file left in prefs.
            var onboardingDone = prefs.onboardingDone
            prefs.onboardingDone = false
            try {
                nearbyBackChooserReopen()
            } finally {
                prefs.onboardingDone = onboardingDone
            }
        }
        function nearbyBackChooserReopen() {
            loader.item.radioReferenceOpen = true
            radioReference.lookupNearby()
            verify(radioReference.busy)
            findChild(loader.item, "radioReferenceScreen").closed()
            verify(!radioReference.busy)
            var chooser = findChild(loader.item, "siteChooserSheet")
            chooser.openFor(0)
            chooser.useLocation()
            var first = chooser.locationId
            verify(first > 0)
            // A new D3 owner explicitly retires the chooser, even before dismissal.
            loader.item.radioReferenceOpen = true
            verify(chooser.visible, "the chooser still owns its request")
            compare(chooser.locationId, first)
            radioReference.lookupNearby()
            compare(chooser.locationId, 0)
            verify(radioReference.busy)
            loader.item.radioReferenceOpen = false
            verify(!radioReference.busy)
            // Back on Listen the chooser opens again (a screen that hides Listen closes it).
            chooser.openFor(0)
            verify(chooser.visible)
            chooser.useLocation()
            verify(chooser.locationId > first)
            chooser.visible = false
            compare(chooser.locationId, 0)
        }
        function test_home_entry_opens_chooser() {
            testContext.setDelayedStop(false)
            decoderHost.stop()
            var onboardingDone = prefs.onboardingDone
            prefs.onboardingDone = true
            try {
                clickChooserEntry("homeSiteChooserButton")
            } finally {
                prefs.onboardingDone = onboardingDone
            }
        }
        function test_running_entry_opens_chooser() {
            clickChooserEntry("runningSiteChooserButton")
        }
        function test_waits_for_idle_and_resolves_uid() {
            var uid = savedSystems.get(1).uid
            loader.item.restartSite(uid)
            compare(decoderHost.sessionState, 3)
            wait(10)
            compare(loader.item.sessionSystem.uid, savedSystems.get(0).uid)
            savedSystems.remove(0)
            testContext.setLifecyclePhase(0)
            tryCompare(decoderHost, "sessionState", 1)
            compare(loader.item.sessionSystem.uid, uid)
            compare(loader.item.pendingRestart, null)
        }
        function test_nearest_from_running_session_waits_for_idle() {
            savedSystems.update(0, {siteLat:42,siteLon:-91,hasSitePos:true})
            savedSystems.update(1, {siteLat:41,siteLon:-91,hasSitePos:true})
            var uid = savedSystems.get(1).uid
            var chooser = findChild(loader.item, "siteChooserSheet")
            chooser.openFor(0)
            chooser.useLocation()
            decoderHost.locationResult(chooser.locationId, true, 41.01, -91, 25, Date.now(), false, "", "", "")
            compare(chooser.nearest, 1)
            var action = findChild(chooser, "nearestSiteButton")
            verify(action.enabled)
            action.clicked()
            compare(decoderHost.sessionState, 3)
            compare(loader.item.sessionSystem.uid, savedSystems.get(0).uid)
            savedSystems.remove(0)
            testContext.setLifecyclePhase(0)
            tryCompare(decoderHost, "sessionState", 1)
            compare(loader.item.sessionSystem.uid, uid)
            compare(loader.item.pendingRestart, null)
        }
        // B8: a switch to a site its start would refuse (here an rtl_tcp server the endpoint rule refuses) is checked
        // before the running session stops: it keeps running and the chooser says why, from a row and from the
        // nearest-site button.
        function test_refused_switch_keeps_the_session() {
            savedSystems.update(0, {siteLat:42,siteLon:-91,hasSitePos:true})
            savedSystems.update(1, {siteLat:41,siteLon:-91,hasSitePos:true, host:"bad host"})
            var running = savedSystems.get(0).uid
            var chooser = findChild(loader.item, "siteChooserSheet")
            chooser.openFor(0)
            compare(decoderHost.sessionState, 2)
            var refusal = loader.item.savedSwitchRefusal(savedSystems.get(1).uid)
            verify(refusal.length > 0, "the endpoint is refused")
            compare(loader.item.savedSwitchRefusal(running), "", "a valid site is not")
            findChild(chooser, "siteSwitch1").clicked()
            compare(decoderHost.sessionState, 2, "the session was stopped")
            compare(loader.item.pendingRestart, null)
            verify(chooser.visible)
            compare(findChild(chooser, "siteSwitchRefusal1").text, refusal)
            chooser.useLocation()
            decoderHost.locationResult(chooser.locationId, true, 41.01, -91, 25, Date.now(), false, "", "", "")
            compare(chooser.nearest, 1)
            findChild(chooser, "nearestSiteButton").clicked()
            compare(decoderHost.sessionState, 2)
            compare(loader.item.pendingRestart, null)
            compare(findChild(chooser, "nearestSwitchRefusal").text, refusal)
            compare(loader.item.sessionSystem.uid, running)
        }
        // B8 with the whole build: options its argument check refuses (an option missing its value) are refused
        // before the running session stops too, not only the receiver checks.
        function test_switch_refused_by_the_build_keeps_the_session() {
            savedSystems.update(1, {extraArgs: "-v"})
            compare(sessionArgs.build(savedSystems.get(1)).error, "extra-incomplete")
            var running = savedSystems.get(0).uid
            var chooser = findChild(loader.item, "siteChooserSheet")
            chooser.openFor(0)
            compare(decoderHost.sessionState, 2)
            var refusal = loader.item.savedSwitchRefusal(savedSystems.get(1).uid)
            compare(refusal, sessionArgs.build(savedSystems.get(1)).errorText, "the build's own sentence")
            verify(refusal.length > 0)
            findChild(chooser, "siteSwitch1").clicked()
            compare(decoderHost.sessionState, 2, "the session was stopped")
            compare(loader.item.pendingRestart, null)
            verify(chooser.visible)
            compare(findChild(chooser, "siteSwitchRefusal1").text, refusal)
            compare(loader.item.sessionSystem.uid, running)
        }
        // Issue #1044: an argument the decoder's own check refuses (an option it does not know) is refused before the
        // running session stops, with the sentence that names the field and no card instruction.
        function test_switch_refused_by_the_decoder_check_keeps_the_session() {
            savedSystems.update(1, {extraArgs: "--bogus"})
            var built = sessionArgs.build(savedSystems.get(1), "saved")
            compare(built.error, "extra-structure")
            var running = savedSystems.get(0).uid
            var chooser = findChild(loader.item, "siteChooserSheet")
            chooser.openFor(0)
            compare(decoderHost.sessionState, 2)
            var refusal = loader.item.savedSwitchRefusal(savedSystems.get(1).uid)
            compare(refusal, built.shortText)
            verify(refusal.indexOf("Unrecognized option (argument 1)") > 0, refusal)
            findChild(chooser, "siteSwitch1").clicked()
            compare(decoderHost.sessionState, 2, "the session was stopped")
            compare(loader.item.pendingRestart, null)
            compare(findChild(chooser, "siteSwitchRefusal1").text, refusal)
            compare(loader.item.sessionSystem.uid, running)
        }
        function test_deleted_uid_cannot_start_shifted_row() {
            loader.item.restartSite(savedSystems.get(1).uid)
            savedSystems.remove(1)
            testContext.setLifecyclePhase(0)
            wait(10)
            compare(decoderHost.sessionState, 0)
            compare(loader.item.pendingRestart, null)
        }
        function test_cancelled_by_keyboard() {
            loader.item.restartSite(savedSystems.get(1).uid)
            keyClick(Qt.Key_Escape)
            compare(loader.item.pendingRestart, null)
            testContext.setLifecyclePhase(0)
            wait(10)
            compare(decoderHost.sessionState, 0)
        }
        function test_failed_stop_cancels_restart() {
            loader.item.restartSite(savedSystems.get(1).uid)
            testContext.setLifecyclePhase(4)
            compare(loader.item.pendingRestart, null)
        }
    }
}
