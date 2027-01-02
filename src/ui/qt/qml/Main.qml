// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import QtQuick.Window
import DsdNeo
import "Util.js" as Util

Window {
    id: mainRoot

    // A desktop's window is shown by its program, once it has its size and place there.
    visible: !Desktop.on
    width: 420
    height: 900
    minimumWidth: Desktop.on ? 420 : 0
    minimumHeight: Desktop.on ? 560 : 0
    title: qsTr("DSD-neo")
    color: Theme.bg
    // The one platform read in this file (the QML tests stand in Android for it).
    readonly property bool onAndroid: Qt.platform.os === "android"

    // The screen has two modes with one principle carried over from the old UI:
    // idle is for choosing what to hear, and the moment a session is asked for the
    // screen becomes about the session. The tab shell stays instantiated underneath
    // so nothing typed or scrolled is lost when a session ends.
    readonly property bool monitorMode: decoderHost ? decoderHost.sessionActive : false
    readonly property bool running: decoderHost ? decoderHost.running : false
    readonly property bool transitioning: decoderHost ? decoderHost.transitioning : false
    readonly property string hostFailure: decoderHost ? decoderHost.failureText : ""
    // A start the UI refused before the host was ever asked (bad saved config).
    property string startError: ""
    property var attemptedSource: null
    property string completionMessage: ""
    function sourceLabel() {
        var source = attemptedSource ? attemptedSource.system : null;
        if (!source)
            return "";
        if (attemptedSource.kind === "config")
            return source.detail;
        var label = source.sourceType === "airspy" ? qsTr("Airspy R2 / Mini") : source.sourceType === "rtltcp" ? "RTL-TCP " + source.host + ":" + source.port : source.sourceType === "tcp" ? "TCP audio " + source.host + ":" + source.port : source.sourceType === "udp" ? qsTr("UDP audio port %1").arg(source.port) : source.sourceType === "file" ? qsTr("Replay: %1").arg(source.filePath.substring(source.filePath.lastIndexOf('/') + 1)) : qsTr("USB RTL-SDR");
        return source.extraArgs ? qsTr("Configured source: %1 (Advanced arguments are also in use)").arg(label) : label;
    }
    function failureMessage() {
        var host = decoderHost;
        var kind = host.inputFailureKind || 0;
        if (startError.length)
            return startError;
        // The answer to the access request a start waits on, not the last
        // session's failure: that session is over, and this is what holds the
        // start up now ("USB permission denied").
        if (usbAccessText.length)
            return usbAccessText;
        if (receiverNoticeText.length)
            return receiverNoticeText;
        if (kind === 1)
            return qsTr("Connection refused. Check the server address, port, and whether the server is running.");
        if (kind === 2)
            return qsTr("Connection timed out. Check the server and network connection.");
        if (kind === 3)
            return qsTr("The host could not be found. Check its name or enter its IP address.");
        if (kind === 4)
            return qsTr("The network connection could not be opened.");
        if (kind === 5)
            return qsTr("The replay file could not be opened. Reselect an available, supported file.");
        if (kind === 7)
            return qsTr("The receiver could not be opened or stopped receiving. Check its USB connection and settings.");
        // A config file's entry is not set up here: the decoder says what is wrong with it.
        if (kind === 6 && attemptedSource && attemptedSource.kind === "config" && hostFailure.length)
            return hostFailure;
        if (kind === 6)
            return qsTr("The source configuration could not be applied. Review its settings and imported files.");
        // Kinds 8 and up belong to the start attempt itself, never to an
        // earlier session (android/run_status.h AttemptFailureKind).
        if (kind === 8)
            return Desktop.text(qsTr("The previous session is still stopping. Tap Retry to start this one once it has stopped."), qsTr("The previous session is still stopping. Click Retry to start this one once it has stopped."));
        if (kind === 9)
            return Desktop.text(qsTr("The decoder did not respond in time, so the session was not started. Tap Retry, or open Details if this keeps happening."), qsTr("The decoder did not respond in time, so the session was not started. Click Retry, or open Details if this keeps happening."));
        // The service's text names the refused option or argument; a retry
        // fails the same way until the arguments change.
        if (kind === 15)
            return qsTr("%1 Check Extra decoder arguments in this system and in Settings.").arg(decoderHost.failureText);
        var serialFailure = serialStartFailure(false);
        if (serialFailure.length)
            return serialFailure;
        var receiverFailure = receiverStartFailure(false);
        if (receiverFailure.length)
            return receiverFailure;
        // A desktop's decoder is in this process, and its text is the error itself.
        if (host.closeQuits === true && hostFailure.length)
            return hostFailure;
        return awaitingUsbAccess ? usbAccessText : qsTr("The source could not be started. Review its settings or open Details.");
    }
    /**
     * A start that could not take its USB receiver before the session began
     * (kinds 10-12, android/run_status.h): the receiver went away, lost its
     * permission, or could not be reopened. Worded for the card, whose Retry
     * asks for the receiver again, or for Signal search's own screen (@p search),
     * where the search is started again from its controls. Empty for any other
     * failure.
     */
    function receiverStartFailure(search) {
        var kind = decoderHost ? decoderHost.inputFailureKind || 0 : 0;
        if (kind < 10 || kind > 12)
            return "";
        var type = attemptedSource && attemptedSource.system ? attemptedSource.system.sourceType : "";
        var receiver = type === "airspy" ? qsTr("Airspy") : type === "usb" ? qsTr("RTL-SDR") : qsTr("The receiver");
        if (search) {
            if (kind === 10)
                return qsTr("%1 needs USB permission again, so Signal search was not started. Start the search again, then allow access when asked.").arg(receiver);
            if (kind === 11)
                return qsTr("%1 could not be reopened, so Signal search was not started. Start the search again, or unplug it and plug it back in if this keeps happening.").arg(receiver);
            return qsTr("%1 is no longer connected, so Signal search was not started. Plug it back in, then start the search again.").arg(receiver);
        }
        if (kind === 10)
            return Desktop.text(qsTr("%1 needs USB permission again, so the session was not started. Tap Retry, then allow access when asked."), qsTr("%1 needs USB permission again, so the session was not started. Click Retry, then allow access when asked.")).arg(receiver);
        if (kind === 11)
            return Desktop.text(qsTr("%1 could not be reopened, so the session was not started. Tap Retry, or unplug it and plug it back in if this keeps happening."), qsTr("%1 could not be reopened, so the session was not started. Click Retry, or unplug it and plug it back in if this keeps happening.")).arg(receiver);
        return Desktop.text(qsTr("%1 is no longer connected, so the session was not started. Plug it back in, then tap Retry."), qsTr("%1 is no longer connected, so the session was not started. Plug it back in, then click Retry.")).arg(receiver);
    }
    /**
     * A start that named an RTL-SDR serial no single dongle carries (kinds 13
     * and 14, android/run_status.h): two readable dongles carry it, or none
     * attached does. The service's own text leads, since only it knows which
     * serial the session asked for and what to change; the card adds its
     * Retry, Signal search's screen (@p search) its own restart. Empty for any
     * other failure.
     */
    function serialStartFailure(search) {
        var kind = decoderHost ? decoderHost.inputFailureKind || 0 : 0;
        if (kind !== 13 && kind !== 14)
            return "";
        var reason = decoderHost.failureText;
        return search ? qsTr("%1 Then start the search again.").arg(reason) : Desktop.text(qsTr("%1 Then tap Retry."), qsTr("%1 Then click Retry.")).arg(reason);
    }
    /**
     * A start attempt's own failure (kinds 8-15, android/run_status.h) worded
     * for Signal search's screen, which has no Retry or Details: the search is
     * started again from its controls. Empty for any other failure.
     */
    function searchStartFailure() {
        var kind = decoderHost ? decoderHost.inputFailureKind || 0 : 0;
        if (kind === 8)
            return qsTr("The previous session is still stopping, so Signal search was not started. Start the search again once it has stopped.");
        if (kind === 9)
            return qsTr("The decoder did not respond in time, so Signal search was not started. Start the search again, or open Diagnostics in Settings if this keeps happening.");
        if (kind === 15)
            return qsTr("%1 Check Extra decoder arguments in Settings, then start the search again.").arg(decoderHost.failureText);
        var serialFailure = serialStartFailure(true);
        return serialFailure.length ? serialFailure : receiverStartFailure(true);
    }
    // #647 D2a: the host's word on the last session's receiver, scoped to that
    // session. Listen gives it a notice once the session is over; while it
    // winds down, the Monitor's pill says LOST.
    readonly property var receiverHealth: decoderHost && decoderHost.receiverHealth ? decoderHost.receiverHealth : ({state: "ok", source: ""})
    readonly property bool receiverEnded: (receiverHealth.state === "lost" || receiverHealth.state === "failed") && !(decoderHost && decoderHost.sessionActive)
    /**
     * Why the last session stopped, when its receiver ended it, and what gets
     * it back. Reconnect resumes the attempt Main started; after an Activity
     * recreation there is none, so the notice says to start it again after
     * Reconnect. @p search words it for Signal search's own screen, where the
     * search is started again from its controls. A stalled RTL-SDR the app
     * could not recover in place owes a USB reset, which the next open does
     * (#782): its notice says so. Nothing blames the cable: the stream stopped,
     * and the app cannot know why.
     */
    function receiverNotice(search) {
        var lost = receiverHealth.state === "lost";
        var resets = receiverHealth.source === "usb";
        var receiver = receiverHealth.source === "airspy" ? qsTr("Airspy") : resets ? qsTr("RTL-SDR") : qsTr("The receiver");
        if (search) {
            if (lost)
                return Util.fill(qsTr("%1 was unplugged, so %2 stopped. Plug it back in, then start the search again."), [receiver, qsTr("Signal search")]);
            return Util.fill(resets ? qsTr("%1 stopped sending samples, so %2 stopped. Start the search again to reset it.") : qsTr("%1 stopped sending samples, so %2 stopped. Start the search again."), [receiver, qsTr("Signal search")]);
        }
        var attempt = attemptedSource;
        if (!attempt) {
            if (lost)
                return Util.fill(Desktop.text(qsTr("%1 was unplugged, so %2 stopped. Plug it back in, tap Reconnect, then start it again."), qsTr("%1 was unplugged, so %2 stopped. Plug it back in, click Reconnect, then start it again.")), [receiver, qsTr("the session")]);
            return Util.fill(resets ? Desktop.text(qsTr("%1 stopped sending samples, so %2 stopped. Tap Reconnect to reset it, then start it again."), qsTr("%1 stopped sending samples, so %2 stopped. Click Reconnect to reset it, then start it again.")) : Desktop.text(qsTr("%1 stopped sending samples, so %2 stopped. Tap Reconnect, then start it again."), qsTr("%1 stopped sending samples, so %2 stopped. Click Reconnect, then start it again.")), [receiver, qsTr("the session")]);
        }
        var session = attempt.kind !== "explore" ? attempt.system.name || qsTr("the session") : attempt.system.signalSearch ? qsTr("Signal search") : qsTr("Explore");
        if (lost)
            return Util.fill(Desktop.text(qsTr("%1 was unplugged, so %2 stopped. Plug it back in, then tap Reconnect."), qsTr("%1 was unplugged, so %2 stopped. Plug it back in, then click Reconnect.")), [receiver, session]);
        return Util.fill(resets ? Desktop.text(qsTr("%1 stopped sending samples, so %2 stopped. Tap Reconnect to reset it and start again."), qsTr("%1 stopped sending samples, so %2 stopped. Click Reconnect to reset it and start again.")) : Desktop.text(qsTr("%1 stopped sending samples, so %2 stopped. Tap Reconnect to start again."), qsTr("%1 stopped sending samples, so %2 stopped. Click Reconnect to start again.")), [receiver, session]);
    }
    readonly property string receiverNoticeText: receiverEnded ? receiverNotice(false) : ""
    // Whether the failure on screen is that notice: Reconnect on Listen, the search's own wording there.
    readonly property bool receiverNoticeShown: receiverNoticeText.length > 0 && failureText === receiverNoticeText
    function retrySource() {
        if (decoderHost.sessionActive || decoderHost.transitioning)
            return;
        if (!attemptedSource) {
            // D2a: a recreated Activity names the running session (the
            // acceptedStart pref pair) but holds no start to repeat, so
            // Reconnect only asks for that receiver again; the notice says to
            // start it after.
            // Issue #924: by the serial that session's start was accepted with.
            if (receiverEnded)
                decoderHost.requestLocalDeviceAccessForSource(receiverHealth.source, adoptedDeviceSerial());
            return;
        }
        // The attempt itself, not just its kind: a failed Signal search start
        // is retried as a search, and an Explore-here start as that frequency.
        // It replaces any restart waiting, a roam's included (#786). Issue
        // #924: the map as it was given (input), never the one the app
        // receiver made of it, so the retry runs on the receiver set now.
        cancelPendingRestart("retry");
        pendingRestart = {
            kind: attemptedSource.kind,
            uid: attemptedSource.uid,
            companions: attemptedSource.companions || [],
            system: attemptedSource.input || attemptedSource.system,
            remember: attemptedSource.remember !== false
        };
        if (decoderHost.sessionState === 4)
            decoderHost.stop();
        if (decoderHost.sessionState === 0)
            Qt.callLater(finishPendingRestart);
    }
    // The failure card's X: the user has read it, so it stays down until the
    // next start, and the attempt behind it is given up so it can never start
    // later.
    function dismissFailureCard() {
        dismissedFailure = failureText;
        decoderHost.dismissFailure();
    }
    // B10: a successful save of the saved system or scan list (@p kind
    // "saved" or "scan") whose @p uid the failure card names takes the card
    // down as its X does: it reported settings that were just replaced, and it
    // shows on every Listen tab. A card naming anything else stays.
    // The source saved is the one the failure is about: the companion list a
    // refusal named, which Edit source opens (repairUid), else the one
    // attempted. Saving the unaffected primary leaves a companion's failure
    // up; Retry keeps the primary.
    function dismissFailureFor(kind, uid) {
        if (showFailure && attemptedSource && attemptedSource.kind === kind && uid.length > 0
                && (attemptedSource.repairUid || attemptedSource.uid) === uid)
            dismissFailureCard();
    }
    /**
     * Issue #924 (design 7): whether the failure on the card is the
     * receiver's own, at run time rather than a refusal: the access request a
     * start waits on (no such device, access denied), an RTL-TCP server the
     * session could not reach (kinds 1-4), a receiver that could not be
     * opened (kind 7), or a USB receiver the start could not take (kinds
     * 10-14, android/run_status.h).
     */
    function receiverFailedAtRun(attempt) {
        if (mainRoot.startError.length > 0)
            return false;
        // Gate r3 H6: the receiver unplugged or stopped mid-session, which a
        // run can end on with no input failure: the notice Home shows.
        if (mainRoot.usbAccessText.length > 0 || mainRoot.receiverNoticeShown)
            return true;
        var kind = decoderHost ? decoderHost.inputFailureKind || 0 : 0;
        if (kind >= 1 && kind <= 4)
            return attempt.system.sourceType === "rtltcp";
        return kind === 7 || (kind >= 10 && kind <= 14);
    }
    /**
     * Where the failure card's Edit source mends the failed attempt (design
     * 7): "sites" for an avoided site, whose avoid only its site list clears
     * (A-B5); on a start the app receiver ran, "receiver" (Settings'
     * Receiver sheet) for its refusals and its failures at run time;
     * "appExtras" (Settings' Extra decoder arguments) for what the app's own
     * options refused, on any start (issue #1044); "item" (what was started,
     * in its own editor) for anything else, and for a receiver failure As
     * saved.
     */
    function failureRepair() {
        var attempt = attemptedSource;
        if (!attempt)
            return "item";
        if (attempt.category === "sites")
            return "sites";
        // Issue #1044 (B3): the app's own extra options are mended in
        // Settings on every start, As saved included: the source's editor
        // cannot change them.
        if (attempt.category === "appExtras")
            return "appExtras";
        if (attempt.overridden !== true)
            return "item";
        if (attempt.category === "receiver" || mainRoot.receiverFailedAtRun(attempt))
            return "receiver";
        return attempt.category === "appExtras" ? "appExtras" : "item";
    }
    /**
     * Settings, idle, where @p repair ("receiver" or "appExtras") is mended:
     * the Receiver sheet open over its row, or the Extra decoder arguments,
     * each brought into view by the screen that owns it once it shows.
     */
    function openSettingsFor(repair) {
        currentTab = 2;
        var reveal = repair === "receiver" ? "revealReceiver" : "revealExtraArgs";
        if (typeof settingsRoot[reveal] === "function")
            Qt.callLater(function () {
                settingsRoot[reveal](true);
            });
    }
    function editFailedSource() {
        cancelPendingRestart("edit");
        if (!attemptedSource)
            return;
        var repair = mainRoot.failureRepair();
        // What was started, as it was given: never the map the app receiver made of it.
        var input = attemptedSource.input || attemptedSource.system;
        if (repair === "receiver" || repair === "appExtras") {
            mainRoot.openSettingsFor(repair);
        } else if (repair === "sites") {
            var site = savedSystems.rowForUid(attemptedSource.uid);
            if (site < 0)
                startError = qsTr("This source was removed. Choose another saved source.");
            else
                mainRoot.openSiteChooser(site);
        } else if (input && input.signalSearch) {
            // A failed search is edited where it was set up.
            mainRoot.openSignalSearchOn(input);
        } else if (attemptedSource.kind === "explore" && input && attemptedSource.remember === false) {
            // A failed Explore here is edited as that attempt: its receiver
            // and frequency, still not where Explore resumes.
            openExploreSetupOn(input);
        } else if (attemptedSource.kind === "explore") {
            openExploreSetup(mainRoot.isAttempt(input) ? input : null);
        } else {
            // A companion list a start refused is edited itself.
            var uid = attemptedSource.repairUid || attemptedSource.uid;
            var row = attemptedSource.kind === "scan" ? scanLists.rowForUid(uid) : savedSystems.rowForUid(uid);
            if (row < 0) {
                startError = qsTr("This source was removed. Choose another saved source.");
                return;
            }
            if (attemptedSource.kind === "scan") {
                scanListEditor.openFor(row);
                scanListOpen = true;
            } else {
                wizard.openForEdit(row);
                wizardOpen = true;
            }
        }
    }
    // Set while a USB start is blocked on device access, so the platform's live
    // detail ("USB permission denied", "No RTL-SDR attached") reaches the screen
    // as it changes — the permission dialog answers long after the tap that
    // asked. Cleared when access is granted (which resumes the pending start
    // below), when the banner is dismissed, when another system starts, or when
    // Signal search abandons the start it asked for.
    property bool awaitingUsbAccess: false
    // WP-D4: a restart waits for confirmed Idle and resolves stable identity then.
    property var pendingRestart: null
    // #831: a restart from the moment it is asked for until its start has
    // landed (the session runs, or the start failed or never began). The
    // request itself is cleared before its start, which ignores
    // autoStartBlocked, so a document from another app waits on both.
    property bool restartStarting: false
    readonly property bool restartInFlight: pendingRestart !== null || restartStarting
    function settleRestartStart() {
        if (restartStarting && decoderHost.sessionState !== 1)
            restartStarting = false;
    }
    // #786: why a restart waiting is given up. A user decision -- another
    // start ("start"), Retry ("retry"), a restore ("restore"), a close for a
    // restart ("close"), the failure card's X ("dismiss"), a failed session
    // ("failed") or (issue #924) an app receiver that moves the start waiting
    // on USB access to another receiver ("receiver") -- replaces any restart,
    // a GPS roam's too, which it cancels through siteRoaming. Incidental
    // navigation -- Back ("back"), any input the site chooser's guard sees
    // ("interaction"), opening the sites ("sites"), moving between screens
    // ("navigate"), Edit source ("edit") or the window closing ("window") --
    // gives up a site restart the user asked for but leaves a roam's, which
    // ends only through siteRoaming. "roamStart" is the roam's own start,
    // which clears what is left of it. No reason is a user decision.
    readonly property var roamCancellingReasons: ["start", "retry", "restore", "close", "dismiss", "failed", "receiver"]
    function cancelPendingRestart(reason) {
        var why = reason || "start";
        if (roamCancellingReasons.indexOf(why) >= 0)
            siteRoaming.cancel(why);
        else if (why !== "roamStart" && pendingRestart && pendingRestart.kind === "roam")
            return;
        // A site restart the user asked for, given up: a pick it carried holds nothing.
        if (pendingRestart && pendingRestart.kind !== "roam")
            siteRoaming.forgetSiteChoice();
        pendingRestart = null;
        leavingSearch = false;
    }
    /**
     * GPS roaming (#786): the session is about to stop for roam @p roamId's
     * switch to saved site @p uid. The restart is recorded first (a host that
     * stops at once reports Idle inside the stop), and runs once the decoder
     * is idle (startRoam()).
     */
    function roamToSite(roamId, uid) {
        pendingStart = null;
        pendingStartRow = -1;
        pendingStartRemember = true;
        pendingStartRoam = null;
        awaitingUsbAccess = false;
        pendingRestart = {
            kind: "roam",
            roamId: roamId,
            uid: uid
        };
    }
    // Roam @p roamId's start, after siteRoaming's checks pass: the site as it
    // is saved now, carrying the user stop generation and the foreground epoch
    // the switch was decided under, through the one saved-start gate.
    function startRoam(roamId) {
        var plan = siteRoaming.startPlan(roamId);
        if (plan.ok)
            startSavedByUid(plan.uid, {
                roamId: roamId,
                expectedStopGeneration: plan.expectedStopGeneration,
                expectedForegroundEpoch: plan.expectedForegroundEpoch
            });
    }
    // Issue #940: which accepted session this is, counted up at every start
    // this window accepts and at an adopted one.
    property int sessionSerial: 0
    // Whether the running session is one this window did not start (a
    // recreated Activity found it running): only such a session's capture is
    // adopted from the snapshot.
    property bool sessionAdopted: false
    /**
     * Whether a start of start map @p sys (on the receiver it runs on, the
     * app receiver applied) must first wait for USB access: a local RTL-SDR
     * or Airspy on a host that brokers USB, which does not hold that
     * receiver open now. A saved serial no spec can carry asks for no device
     * (the start refuses it with the reason).
     */
    function usbAccessNeeded(sys) {
        var kind = String(sys.sourceType || "");
        var serial = mainRoot.wantedDeviceSerial(sys);
        var named = kind !== "usb" || Util.rtlSerialValid(serial);
        return (kind === "usb" || kind === "airspy") && named && decoderHost.localDeviceBrokered
            && (!decoderHost.localDeviceReady || decoderHost.localDeviceSource !== kind
                || (serial.length > 0 && !mainRoot.sameDeviceSerial(kind, decoderHost.localDeviceSerial, serial)));
    }
    readonly property string captureAccessText: qsTr("Start listening to this system once to give DSD-neo access to its receiver, then start recording.")
    /**
     * Issue #940: why saved system @p uid cannot "Start and record I/Q", or
     * empty: a session runs (the capture belongs to a start, and nothing
     * restarts for one), the checks an ordinary start of it runs before any
     * USB request (savedSwitchRefusal()), what a capture needs beyond them
     * (sessionArgs.captureRefusal(): a local RTL-SDR, rtl_tcp or Airspy
     * receiver, and no typed input the decoder would open instead), and, on
     * a USB receiver, access the app holds already: a recording start never
     * waits on a permission prompt.
     */
    function captureStartRefusal(uid) {
        if (decoderHost.sessionState !== 0 && decoderHost.sessionState !== 4)
            return qsTr("Stop listening first: a capture begins with its system's start.");
        var refusal = mainRoot.savedSwitchRefusal(uid);
        if (refusal.length)
            return refusal;
        var saved = savedSystems.get(savedSystems.rowForUid(uid));
        refusal = sessionArgs.captureRefusal(saved);
        if (refusal.length)
            return refusal;
        return mainRoot.usbAccessNeeded(sessionArgs.withAppReceiver(saved)) ? mainRoot.captureAccessText : "";
    }
    // Whether saved system @p uid is offered "Start and record I/Q": its
    // receiver (the app receiver applied) is a local RTL-SDR, rtl_tcp or Airspy.
    function captureOffered(uid) {
        var row = savedSystems.rowForUid(uid);
        if (row < 0)
            return false;
        var sys = sessionArgs.withAppReceiver(savedSystems.get(row));
        return ["usb", "rtltcp", "airspy"].indexOf(String(sys.sourceType || "")) >= 0;
    }
    // What a saved site's More offers to start with a recording (HomeScreen.captureAction).
    function captureAction(uid) {
        if (!mainRoot.captureOffered(uid))
            return null;
        return {
            refusal: mainRoot.captureStartRefusal(uid),
            description: qsTr("Saves the receiver's raw signal, up to %1, until you stop listening.").arg(Util.iqLimitText(iqRecorder.maxMb))
        };
    }
    // "Start and record I/Q" on saved system @p uid, in one turn: refused as
    // captureStartRefusal() says, on Home's failure card as a start's
    // refusal is; else a folder is reserved at once and the system's
    // ordinary start carries it (startSavedByUid()). Nothing can come between
    // the checks, the reservation and the start.
    function startRecordingByUid(uid) {
        var refusal = mainRoot.captureStartRefusal(uid);
        if (refusal.length) {
            mainRoot.refuseRecordingStart(uid, refusal);
            return;
        }
        var capture = iqRecorder.recordStart(uid);
        if (!capture) {
            mainRoot.refuseRecordingStart(uid, iqRecorder.notice);
            return;
        }
        mainRoot.startSavedByUid(uid, null, capture);
        iqRecorder.startReturned();
    }
    function refuseRecordingStart(uid, text) {
        var row = savedSystems.rowForUid(uid);
        var refused = row < 0 ? null : savedSystems.get(row);
        mainRoot.refuseStart(text, refused ? {kind: "saved", uid: uid, input: refused, category: "item"} : null);
    }
    IqRecorder {
        id: iqRecorder
        objectName: "iqRecorder"
        store: captures
        host: decoderHost
        maxMb: prefs.iqCaptureMaxMb || 1024
        sessionSerial: mainRoot.sessionSerial
        adoptable: mainRoot.sessionAdopted
        snapshotActive: decoderHost.sessionActive && metrics.iqCaptureActive === true
        snapshotPath: decoderHost.sessionActive ? String(metrics.iqCapturePath || "") : ""
        decoderNotice: metrics.uiMessage || ""
    }
    // What the store measures and shows recording: the capture the snapshot has on, under the decoder's own limit.
    Binding {
        target: captures
        property: "livePath"
        value: iqRecorder.snapshotActive ? iqRecorder.snapshotPath : ""
    }
    // The session's own capture, on or already off (an adopted one too): never inspected while it is named. Until the
    // running session's options snapshot is read, which folder it writes is unknown: nothing is inspected.
    Binding {
        target: captures
        property: "sessionCapturePath"
        value: iqRecorder.snapshotPath
    }
    Binding {
        target: captures
        property: "snapshotKnown"
        value: !decoderHost.sessionActive || metrics.optionsKnown === true
    }
    Binding {
        target: captures
        property: "snapshotLimitBytes"
        value: iqRecorder.snapshotPath.length > 0 ? Number(metrics.iqCaptureMaxBytes || 0) : 0
    }
    // Measured once a second only while a screen shows the capture's size or the
    // storage it fills (the Radio sheet, Captures, Settings' usage line).
    Binding {
        target: captures
        property: "watching"
        value: (sessionRadio.visible || mainRoot.capturesOpen || mainRoot.sessionDestination === "settings")
            && iqRecorder.snapshotActive
    }
    // The roam a start waiting for USB access belongs to ({roamId,
    // expectedStopGeneration, expectedForegroundEpoch}), or null: the grant
    // resumes it through its checks, a refusal ends it.
    property var pendingStartRoam: null
    // DecoderHost::DevicePermission (LocalDeviceFailureKind): the user refused USB access.
    readonly property int usbDevicePermission: 4
    Connections {
        target: siteRoaming
        function onSwitchRequested(roamId, uid) {
            mainRoot.roamToSite(roamId, uid);
        }
        // Whatever ended it (done, cancelled, refused), nothing of it may start later.
        function onTransactionEnded(roamId, outcome) {
            if (mainRoot.pendingRestart && mainRoot.pendingRestart.kind === "roam" && mainRoot.pendingRestart.roamId === roamId)
                mainRoot.pendingRestart = null;
            if (mainRoot.pendingStartRoam && mainRoot.pendingStartRoam.roamId === roamId) {
                mainRoot.pendingStartRoam = null;
                mainRoot.awaitingUsbAccess = false;
                mainRoot.pendingStart = null;
                mainRoot.pendingStartRow = -1;
                mainRoot.pendingStartRemember = true;
            }
        }
    }
    // What roaming judges the running session by: the saved system it runs
    // as (none for a scan, Explore or an operator hold) and the decoder's
    // snapshot. Every operator command that changes what the session follows
    // reaches it as it is queued.
    Binding {
        target: siteRoaming
        property: "facts"
        value: ({
                savedUid: mainRoot.sessionSavedSystemUid,
                trunking: metrics.trunkingEnabled === true,
                radioInput: metrics.radioInput === true,
                replayInput: metrics.replayInput === true,
                scanKind: metrics.scanKind || 0,
                operatorTuned: metrics.operatorTuned === true,
                heldTg: metrics.heldTg || 0,
                callBusy: metrics.callBusy === true,
                optionsKnown: metrics.optionsKnown === true
            })
    }
    Connections {
        target: commands
        ignoreUnknownSignals: true
        function onOperatorIntentSubmitted(kind) {
            siteRoaming.noteOperatorIntent(kind);
        }
    }
    // Set while Signal search waits for its session to stop before a handoff
    // (leaveSearchFor()). The search screen stays the root until the decoder is
    // idle and says it is stopping. Back cancels the handoff, back to that
    // screen and its controls, so a stop that never finishes cannot lock it.
    property bool leavingSearch: false
    // Whether the restart was taken.
    function restartSite(uid) {
        // Refused before cancelling: a restart that cannot run leaves a
        // handoff already waiting alone.
        if (decoderHost.sessionState !== 2 || savedSystems.rowForUid(uid) < 0)
            return false;
        cancelPendingRestart("start");
        pendingStart = null;
        pendingStartRow = -1;
        pendingStartRemember = true;
        awaitingUsbAccess = false;
        pendingRestart = {
            uid: uid
        };
        decoderHost.stop();
        return true;
    }
    // Issue #644: what the channel the operator tuned to can be started as,
    // with its own settings: each scan-list row on it (its list, held on that
    // row), then each saved system on it, once each. Offered while the session
    // is the operator's to tune; a channel map's row, a disabled entry or a
    // draft list's starts nothing, and is not offered. A scan-list session the
    // operator paused or released (from the moment it reads as exploring, before
    // the decoder reports the tune) keeps its lists: a row the session would take
    // is reached in place (the entry's tune, which resumes the scan there and
    // holds it; sessionRowsAt()), and nothing that would restart the session is
    // offered.
    readonly property var listenActions: mainRoot.exploring && decoderHost.sessionActive
        ? mainRoot.listenActionsAt(metrics.centerFreqHz, metrics.channelBandwidthHz) : []
    function listenActionsAt(hz, width) {
        if (typeof knownFrequencies === "undefined" || !(hz > 0))
            return [];
        if (mainRoot.sessionScanList)
            return mainRoot.listenLabels(mainRoot.sessionRowsAt(hz, width));
        // Read so the actions follow a list or system edited meanwhile.
        var revision = knownFrequencies.revision;
        var rows = [], systems = [], seen = {};
        for (var match of knownFrequencies.tunedMatches(hz, width)) {
            if (!match.selectable)
                continue;
            if (match.source === "system") {
                var system = savedSystems.getByUid(String(match.systemUid || ""));
                if (system && system.uid && !seen[system.uid]) {
                    seen[system.uid] = true;
                    var avoided = qsTr("Avoided; remove the avoid in its site list to start it");
                    systems.push({key: "saved", uid: system.uid, name: match.name, protocolLabel: match.protocolLabel,
                        enabled: !system.avoidSite, description: system.avoidSite ? avoided : ""});
                }
            } else {
                var list = scanLists.getByUid(match.listUid);
                if (list && list.uid)
                    rows.push({key: "scan", listUid: match.listUid, targetId: match.targetId, name: match.name,
                        protocolLabel: match.protocolLabel});
            }
        }
        return mainRoot.listenLabels(rows.concat(systems));
    }
    // The targets the scan-list session scans, as it started them: read once,
    // when its start is accepted, from the target files that start wrote, and
    // kept with the accepted start (prefs.acceptedStartTargets) for a recreated
    // Activity, so a list edited, saved or deleted since changes nothing here
    // (the session still runs what it started with).
    property var sessionTargets: []
    // Issue #903: the saved system behind each target id the scan-list
    // session runs, read when its start is accepted from every target file
    // that start wrote, before the engine keeps only an id's first: an id a
    // frequency entry, an imported target file or another saved system also
    // gives is no one's.
    function sessionTargetOwners() {
        return mainRoot.sessionScanList && typeof knownFrequencies !== "undefined"
            && typeof scanListStarter !== "undefined"
            ? knownFrequencies.sessionTargetOwners(mainRoot.sessionLists.map(function (list) {
                return {uid: list.uid || "", path: scanListStarter.sessionCsvPath(list),
                    targetSource: list.targetSource || "entries", entries: list.entries || []};
            })) : ({});
    }
    function captureSessionTargets() {
        mainRoot.sessionTargets = mainRoot.sessionScanList && typeof knownFrequencies !== "undefined"
            && typeof scanListStarter !== "undefined"
            ? knownFrequencies.sessionTargets(mainRoot.sessionLists.map(function (list) {
                return {uid: list.uid || "", name: list.name || "", path: scanListStarter.sessionCsvPath(list)};
            })) : [];
    }
    // The channels the session's own targets put the tuned frequency @p hz on,
    // @p width wide: the nearest frequency some target on it covers @p hz at
    // (its width or the channel's, the narrower). The in-place Listen sends
    // only that frequency, so it names the row the scan's entry match takes
    // there (dsd_engine_scan_entry_match()): of the rows the engine says it
    // could pick now (metrics.scanTargetEligible, published in the session's
    // target order: a list switched on, not avoided, a width the DSP rate can
    // filter), the one it takes as on air (metrics.scanTargetOnAir: parked,
    // its park landed, not paused; published with the rest), else the first
    // in list order. With none it would take, or nothing published yet,
    // nothing is offered: the scan would refuse the frequency. One tune per
    // frequency.
    function sessionRowsAt(hz, width) {
        var eligible = metrics.scanTargetEligible || [];
        var targets = mainRoot.sessionTargets;
        if (eligible.length !== targets.length)
            return [];
        var channel = width > 0 ? width : 12500;
        var centres = [], nearest = Infinity;
        for (var target of targets) {
            var distance = Math.abs(hz - target.frequencyHz);
            if (distance > Math.min(channel, target.width) / 2)
                continue;
            if (distance + 0.5 < nearest) {
                centres = [];
                nearest = distance;
            }
            if (Math.abs(distance - nearest) < 0.5 && centres.indexOf(target.frequencyHz) < 0)
                centres.push(target.frequencyHz);
        }
        var rows = [];
        var onAir = metrics.scanTargetOnAir;
        for (var centre of centres) {
            var pick = null;
            for (var i = 0; i < targets.length; ++i) {
                var row = targets[i];
                if (row.frequencyHz !== centre || eligible[i] !== true)
                    continue;
                if (pick === null || i === onAir)
                    pick = row;
            }
            if (pick !== null)
                rows.push({key: "tune", hz: centre, name: pick.name, protocolLabel: pick.protocolLabel});
        }
        return rows;
    }
    // Each action's text and spoken name. Two of one kind that would read the
    // same say their protocols: "Gate (NXDN96)", "Gate (NXDN48)".
    function listenLabels(actions) {
        var counts = {};
        for (var action of actions)
            counts[action.key + "/" + action.name] = (counts[action.key + "/" + action.name] || 0) + 1;
        return actions.map(function (action) {
            var shown = counts[action.key + "/" + action.name] > 1 && action.protocolLabel
                ? Util.fill(qsTr("%1 (%2)"), [action.name, action.protocolLabel]) : action.name;
            var start = qsTr("Start “%1”").arg(shown);
            return Object.assign(action, {
                text: action.key === "saved" ? start : shown,
                accessibleName: action.key === "saved" ? start : qsTr("Listen to %1 with its settings").arg(shown)
            });
        });
    }
    /**
     * Listen to @a action, one of listenActions, with its own settings: a
     * scan-list row starts its list held on that row, for that start only
     * (startWithMap() options.holdTarget); a saved system starts as itself.
     * The session on now stops first, as a site restart does, and the start
     * runs once the decoder is idle. A row of a paused scan-list session's own
     * lists is the entry's tune instead (RTL_SET_FREQ at the row's frequency):
     * the scan resumes there and holds it, and the session stays.
     */
    function listenWith(action, offered, checked) {
        if (!action || action.enabled === false)
            return;
        if (action.key === "tune") {
            commands.tuneHz(action.hz);
            return;
        }
        // Issue #1044 (B1): checked again as it is picked, before the
        // session stops (Settings can change while the menu is open): one
        // that cannot start is shown, disabled and saying why, among the
        // actions it was picked from (@p offered), checked again, whatever
        // the tuning is now. @p checked: requestListen() has just checked it.
        if (!checked && mainRoot.listenRefusal(action).length) {
            mainRoot.showListenMenu(mainRoot.checkedListenActions(offered || [action]));
            return;
        }
        cancelPendingRestart("start");
        pendingStart = null;
        pendingStartRow = -1;
        pendingStartRemember = true;
        awaitingUsbAccess = false;
        pendingRestart = action.key === "saved" ? {
            uid: action.uid
        } : {
            kind: "scan",
            uid: action.listUid,
            companions: [],
            holdTarget: action.targetId
        };
        if (decoderHost.sessionState === 0)
            finishPendingRestart();
        else
            decoderHost.stop();
    }
    // The tuned channel's action: the one there is at once, else the menu of
    // them, as they stand when it opens. One that cannot run (an avoided saved
    // system) opens the menu too, whose row shows it disabled and says why.
    function requestListen() {
        var offered = mainRoot.listenActions;
        if (offered.length === 1 && offered[0].enabled !== false) {
            // One action at once: checked once, held as it starts, and run
            // on that verdict; refused, the menu shows why.
            var refusal = mainRoot.listenRefusal(offered[0]);
            if (refusal.length)
                mainRoot.showListenMenu([Object.assign({}, offered[0], {enabled: false, description: refusal, refused: true})]);
            else
                mainRoot.listenWith(offered[0], offered, true);
        } else if (offered.length > 0) {
            mainRoot.showListenMenu(mainRoot.checkedListenActions(offered));
        }
    }
    function showListenMenu(actions) {
        listenMenu.actions = actions.slice();
        listenMenu.visible = true;
    }
    /**
     * Issue #1044 (B1): why Listen @p action cannot replace the running
     * session, or empty: a saved system's start checks (savedSwitchRefusal())
     * or its scan list's, held on the row (scanSwitchRefusal()). The in-place
     * tune of a scan-list session's own row always can.
     */
    function listenRefusal(action) {
        if (action.key === "saved")
            return mainRoot.savedSwitchRefusal(action.uid);
        if (action.key === "scan")
            return mainRoot.scanSwitchRefusal(action.listUid, action.targetId);
        return "";
    }
    /**
     * @p actions as Listen offers them now: each that cannot start, disabled,
     * its reason as its description, as an avoided site is. Checked when
     * Listen is asked for, not as the tuning moves: a check builds the
     * start's arguments.
     */
    function checkedListenActions(actions) {
        // A list is checked once for its rows: their holds are ids a start
        // can carry (offered only then), and the pick checks the one picked,
        // held, again (listenWith()).
        var lists = Object.create(null); // keyed by list uid, which may be any text ("constructor")
        return actions.map(function (action) {
            // An avoided site stays as offered; one refused by an earlier
            // check is checked again.
            if (action.enabled === false && !action.refused)
                return action;
            var refusal;
            if (action.key === "scan") {
                if (!(action.listUid in lists))
                    lists[action.listUid] = mainRoot.scanSwitchRefusal(action.listUid, "");
                refusal = lists[action.listUid] || mainRoot.listTargetRefusal(action.listUid, action.targetId);
            } else {
                refusal = mainRoot.listenRefusal(action);
            }
            // A check can have read the lists again: it is offered as it is called now.
            var now = mainRoot.listenActions.find(function (other) {
                return other.key === action.key && other.uid === action.uid && other.listUid === action.listUid && other.targetId === action.targetId;
            });
            return Object.assign({}, action, now || {}, refusal.length ? {enabled: false, description: refusal, refused: true}
                                                            : {enabled: true, description: "", refused: false});
        });
    }
    function finishPendingRestart() {
        if (!pendingRestart || decoderHost.sessionState !== 0)
            return;
        var request = pendingRestart;
        restartStarting = true;
        pendingRestart = null;
        startPendingRestart(request);
        settleRestartStart();
    }
    function startPendingRestart(request) {
        if (request.kind === "roam") {
            startRoam(request.roamId);
            return;
        }
        if (request.leaveSearch) {
            // The search has stopped: its screen gives way to what replaces it.
            leavingSearch = false;
            signalSearchScreen.localFailure = "";
            mainRoot.signalSearchOpen = false;
        }
        if (request.kind === "explore") {
            if (request.system && request.system.signalSearch && mainRoot.isAttempt(request.system)) {
                mainRoot.retrySearch(request.system);
            } else if (request.system && request.system.signalSearch) {
                // A search starts from its screen: its ranges are armed there.
                // Issue #924: As saved, on the receiver it remembers, which a
                // search started on an app receiver did not change.
                if (mainRoot.appReceiverSet)
                    mainRoot.openSignalSearchOn(request.system);
                else
                    mainRoot.openSignalSearch();
                signalSearchScreen.startSearch();
            } else if (request.system && request.remember === false) {
                // Explore here: that detection's frequency, without becoming
                // where Explore resumes, on the receiver attached now. Issue
                // #924: the detection as it was found is the attempt Retry
                // repeats, whatever receiver this start resolves it to.
                mainRoot.startWithMap(mainRoot.onAttachedReceiver(request.system), -1, false, {
                    remember: false,
                    input: request.system
                });
            } else if (mainRoot.isAttempt(request.system)) {
                mainRoot.startWithMap(mainRoot.onAttachedReceiver(request.system), -1, false, {
                    input: request.system
                });
            } else {
                startExploring();
            }
            return;
        }
        if (request.kind === "config")
            startConfigEntry(request.uid);
        else if (request.kind === "scan")
            startScanByUid(request.uid, request.companions || [], request.holdTarget || "");
        else
            startSavedByUid(request.uid);
    }
    /** Why saved system @p uid cannot start now, or empty when it can. */
    function savedStartRefusal(uid) {
        var row = savedSystems.rowForUid(uid);
        if (row < 0)
            return sessionArgs.changedLists() || qsTr("This source was removed. Choose another source.");
        var system = savedSystems.get(row);
        if (system.avoidSite)
            return sessionArgs.changedLists() || qsTr("“%1” is avoided. Remove the avoid in its site list to start it.").arg(system.name);
        return "";
    }
    /**
     * Issue #924: start attempt @p fields ({kind, uid, input, ...}) as the
     * failure card reads it. input is the map as it was given, which Retry
     * starts again; system the map the start runs, on the app receiver while
     * one is set, which the card names; overridden whether the app receiver
     * replaced its receiver; category who mends its refusal, "" until one is
     * known (failureRepair()).
     */
    function attemptOf(fields) {
        var input = fields.input || fields.system || null;
        return Object.assign({
            companions: [],
            remember: true,
            category: "",
            system: input ? sessionArgs.withAppReceiver(input) : null,
            overridden: !!input && sessionArgs.appReceiverApplies(input)
        }, fields, {
            input: input
        });
    }
    /**
     * Refuse a start the way a failed start is shown: on Home's failure card,
     * scrolled into view even over a failure already there (a pin can be
     * tapped with the body scrolled). @p attempt ({kind: "saved"|"scan", uid,
     * input}, or null when nothing is left to name) is what the card's Retry
     * asks again and its Edit source opens: its category, when it has one,
     * says where (failureRepair()). The refused start is the newest one, so a
     * start still waiting (on USB access, or on the decoder to idle) is
     * dropped and cannot run after it. Callers check the transition guard
     * first.
     */
    function refuseStart(message, attempt) {
        dropPendingStarts("start");
        attemptedSource = attempt ? mainRoot.attemptOf(attempt) : null;
        // As startWithMap() does for a new attempt: a finished replay's card
        // goes with the attempt it names, or its Play again would retry this
        // refused target. The session bookkeeping it also resets stays, since
        // nothing starts here and a late initialization of the last session
        // still counts.
        completionMessage = "";
        dismissedFailure = "";
        startError = message;
        revealFailure();
        // revealFailure() scrolls Home to the top only on a brokered host; a
        // refusal is revealed on the desktop too.
        if (!decoderHost.localDeviceBrokered)
            homeScreen.revealTop();
    }
    /**
     * Why a running session should not be stopped to start saved system
     * @p uid, or empty: the saved start's own refusal, then the checks its
     * start runs before any USB request (startRefusal(): the receiver's
     * (issue #924), then the whole build of its arguments on the receiver it
     * would run on, an incomplete extra option, a key or profile that cannot
     * be used, an argument the decoder refuses (issue #1044)), which change
     * nothing. Signal search's handoff, the site chooser's switches and
     * Listen with its settings ask before anything stops; the start checks
     * again, for what changes while the session stops.
     */
    function savedSwitchRefusal(uid) {
        var refusal = savedStartRefusal(uid);
        if (refusal.length)
            return refusal;
        var saved = savedSystems.get(savedSystems.rowForUid(uid));
        return sessionArgs.changedStart(saved, "saved").errorText
            || mainRoot.switchRefusalText(mainRoot.startRefusal(saved, false, [], "", "saved"), saved.name);
    }
    /**
     * Issue #1044: the failure a screen with its own start controls (Signal
     * search) shows: none the user dismissed; a structural refusal without
     * the card's "tap Retry", which it has no button for; anything else as
     * Home's card says it.
     */
    function screenFailureText() {
        var text = mainRoot.failureText;
        // One the user dismissed is down until the next start, here too.
        if (text.length > 0 && mainRoot.dismissedFailure === text)
            return "";
        // A structural refusal without the card's instruction, while it is
        // the error on screen: a later sentence over it reads as is.
        var attempt = mainRoot.attemptedSource;
        var structural = attempt && attempt.shortText && mainRoot.startError.length > 0
            && attempt.shortFor === mainRoot.startError && text === mainRoot.startError;
        return structural ? attempt.shortText : text;
    }
    /**
     * Issue #1044: the sentence for @p refused (startRefusal()'s answer for a
     * start of @p name), or empty for none, where a switch was asked for
     * while a session runs (the site chooser, Signal search, the Listen
     * menu): a structural refusal without the failure card's instruction.
     */
    function switchRefusalText(refused, name) {
        if (!refused)
            return "";
        return refused.shortText ? refused.shortText : mainRoot.startErrorText(refused, name);
    }
    // Why scan list @p listUid, as it is now, cannot be held on @p targetId, one of its own entries; empty for no target,
    // and for one of a file, which the start reads.
    function listTargetRefusal(listUid, targetId) {
        var list = scanLists.getByUid(listUid);
        if (!targetId || !list || !list.uid || list.targetSource === "csv")
            return "";
        return (list.entries || []).some(function (entry) {
            return entry.uid === targetId && entry.enabled !== false;
        }) ? "" : qsTr("This entry was removed from its list, or switched off there.");
    }
    /**
     * Issue #1044 (B1): why scan list @p listUid cannot start held on
     * @p targetId in place of the running session, or empty: a removed or
     * draft list, then its start's checks with the hold.
     */
    function scanSwitchRefusal(listUid, targetId) {
        var list = scanLists.getByUid(listUid);
        if (!list || !list.uid)
            return sessionArgs.changedLists() || qsTr("This source was removed. Choose another source.");
        if (list.isDraft)
            return sessionArgs.changedLists() || scanListStarter.draftRefusal;
        var changed = sessionArgs.changedStart(list, "scan").errorText || mainRoot.listTargetRefusal(listUid, targetId);
        if (changed)
            return changed;
        var refused = mainRoot.startRefusal(list, true, [], targetId || "", "scan");
        return refused ? refused.shortText || refused.error : "";
    }
    /**
     * Leave Signal search for another session, as one operation.
     *
     * @a request is {kind: "explore", system, remember: false} or
     * {kind: "saved", uid}. The search's own start is abandoned first (its arm
     * and any USB-access wait, so a late grant cannot turn the replacement into
     * a search), the screen closes, and the request runs once the decoder is
     * idle; until then the search screen stays, saying it is stopping
     * (leavingSearch). A saved system is checked before anything stops, the
     * refusal shown on the search screen, and again when it starts.
     */
    function leaveSearchFor(request) {
        if (request.kind === "saved") {
            var refusal = savedSwitchRefusal(request.uid);
            if (refusal.length) {
                signalSearchScreen.localFailure = refusal;
                return;
            }
        } else if (request.kind === "explore" && request.system && request.remember === false
                   && !request.system.signalSearch) {
            // Explore here, as finishPendingRestart() starts it (on the
            // receiver attached now, and the app receiver): refused on the
            // search screen before the search stops; its start checks again.
            var here = mainRoot.onAttachedReceiver(request.system);
            var hereRefused = mainRoot.startRefusal(here, false, [], "", "");
            if (hereRefused) {
                signalSearchScreen.localFailure = mainRoot.switchRefusalText(hereRefused, here.name);
                return;
            }
        }
        abandonSignalSearchStart();
        cancelPendingRestart("start");
        // Pinned open, as Stop pins it: a screen Activity recreation reopened
        // is only bound to status.owned, which the search clears before the
        // decoder is idle, and Back must leave the stopped search on it.
        mainRoot.signalSearchOpen = true;
        var state = decoderHost.sessionState;
        pendingRestart = Object.assign({
            leaveSearch: true
        }, request);
        if (state === 0) {
            finishPendingRestart();
            return;
        }
        leavingSearch = true;
        // Stopping: finished on Idle, as any pending restart is.
        if (state === 1 || state === 2 || state === 4)
            decoderHost.stop();
    }
    /**
     * Explore here: the detection's own receiver settings, mode and gain, as
     * systemForHit() recorded them (R3#9): its start resolves them against
     * the receiver attached now, and Retry against the one attached then.
     */
    function exploreHereSystem(hit, screenSource) {
        var source = mainRoot.sessionSystem && mainRoot.sessionSystem.signalSearch ? mainRoot.sessionSystem : screenSource;
        var system = Object.assign({}, signalSearchScreen.searchModel.systemForHit(hit, source));
        system.name = qsTr("Exploring");
        system.trunking = false;
        delete system.signalSearch;
        delete system.searchUnresolved;
        delete system.uid;
        return system;
    }
    /**
     * A copy of @p system on receiver kind @p kind, keeping the settings that
     * kind takes. An Airspy's own settings (its serial among them) only go
     * with an Airspy, and an RTL-SDR's serial only with a USB dongle; a switch
     * to an Airspy drops an RTL's PPM, bias tee and tuner gain, since an
     * Airspy takes its gains and tee from its own map.
     */
    function onReceiver(system, kind) {
        var moved = Object.assign({}, system);
        if (kind !== moved.sourceType) {
            moved.sourceType = kind;
            if (kind === "airspy") {
                moved.gainDb = -1;
                delete moved.ppm;
                delete moved.biasTee;
            }
        }
        if (moved.sourceType !== "airspy")
            delete moved.airspy;
        if (moved.sourceType !== "usb")
            delete moved.rtlSerial;
        return moved;
    }
    /** The USB serial a start of @p system asks for: its Airspy's or its RTL-SDR's, or empty for any device. */
    function wantedDeviceSerial(system) {
        if (system.sourceType === "airspy")
            return String((system.airspy || {}).serial || "");
        return system.sourceType === "usb" ? String(system.rtlSerial || "") : "";
    }
    /**
     * Whether the connected device's serial @p connected is the @p wanted one
     * of receiver kind @p kind: an Airspy's without case (its hex serial), an
     * RTL-SDR's exactly, as the decoder matches it.
     */
    function sameDeviceSerial(kind, connected, wanted) {
        if (kind === "airspy")
            return String(connected).toUpperCase() === String(wanted).toUpperCase();
        return String(connected) === String(wanted);
    }
    /** A copy of @p system on the receiver attached now, as every Explore start resolves it (rtl_tcp stays). */
    function onAttachedReceiver(system) {
        return mainRoot.onReceiver(system, mainRoot.effectiveSource(system.sourceType));
    }

    // ---- Issue #924: the app receiver ----
    // The receiver Settings sets for every radio start ({kind, rtlSerial,
    // host, port, airspy, damaged}), read once per change; none where prefs
    // has no such reading.
    readonly property var appReceiver: prefs.appReceiver || ({})
    // Whether one is set, a damaged one included: a radio start then runs on
    // it, or is refused for it.
    readonly property bool appReceiverSet: appReceiver.damaged === true || String(appReceiver.kind || "").length > 0
    onAppReceiverChanged: mainRoot.dropStartOnOtherReceiver()
    /** Whether @p kind is a radio, the sources an app receiver stands in for. */
    function radioKind(kind) {
        return kind === "usb" || kind === "airspy" || kind === "rtltcp";
    }
    // The source the session runs on ({kind, rtlSerial, host, port, airspy,
    // filePath}): the receiver the app built for its start (R22: the map on
    // the app receiver while one is set, else the saved row's; arguments
    // that choose another input are the decoder's to judge), kept with the
    // accepted start (prefs.acceptedStartReceiver) for a recreated Activity.
    // Never the app receiver as it is now, which is the next start's. {}
    // before any.
    property var sessionReceiver: ({})
    /**
     * The fields a system map names radio @p receiver ({kind, ...}) by: its
     * kind and the dongle's serial, the Airspy's settings or the server; {}
     * for no radio.
     */
    function receiverFields(receiver) {
        var kind = receiver ? String(receiver.kind || "") : "";
        if (kind === "usb")
            return {sourceType: kind, rtlSerial: String(receiver.rtlSerial || "")};
        if (kind === "airspy")
            return {sourceType: kind, airspy: Object.assign({}, receiver.airspy || {})};
        if (kind === "rtltcp")
            return {sourceType: kind, host: String(receiver.host || ""), port: Number(receiver.port) || 0};
        return {};
    }
    /**
     * The fields a system map names the source @p receiver ({kind, ...})
     * stands for by: a radio's (receiverFields()), TCP audio's server, UDP
     * audio's port, a file's path (which the accepted start keeps, as no argv
     * names it as a file). {} for one not known that far.
     */
    function sourceFields(receiver) {
        var fields = mainRoot.receiverFields(receiver);
        var kind = receiver ? String(receiver.kind || "") : "";
        if (fields.sourceType)
            return fields;
        if (kind === "tcp")
            return {sourceType: kind, host: String(receiver.host || ""), port: Number(receiver.port) || 0};
        if (kind === "udp")
            return {sourceType: kind, port: Number(receiver.port) || 0};
        if (kind === "file" && String(receiver.filePath || "").length > 0)
            return {sourceType: kind, filePath: String(receiver.filePath)};
        return {};
    }
    /**
     * @p row, a map of the session's taken from a stored row (its start, a
     * squelch or profile save, a wizard edit, a recreation), on the receiver
     * the session runs on (onReceiver(), then its fields): the monitor, the
     * operator's hold and Save as system name that one (A-B2). A row edited
     * to another kind of source meanwhile too, either way (gate r1 F6): a
     * session started on a radio still runs on it, one started on TCP or
     * UDP audio or a file still plays that (sourceFields()), until a new
     * start; the stored row stays as it was saved. A session whose source is
     * not known that far leaves the row as it is.
     */
    function withSessionReceiver(row) {
        var fields = mainRoot.sourceFields(mainRoot.sessionReceiver);
        if (!row || !fields.sourceType)
            return row;
        return Object.assign(mainRoot.onReceiver(row, fields.sourceType), fields);
    }
    /**
     * What tells start map @p sys's receiver apart: whether the app receiver
     * applies, the kind, device and settings. An Airspy's serial without case
     * (gate r4 K9), as the device is matched: a case-only edit names the same.
     */
    function receiverIdentity(sys) {
        var airspy = sys.sourceType === "airspy";
        // Gate r5z: the settings the session runs with, defaults filled as
        // the start fills them, so a default left out and the same default
        // saved are one receiver.
        var settings = airspy ? sessionArgs.effectiveAirspy(sys.airspy || {}) : {};
        var serial = mainRoot.wantedDeviceSerial(sys);
        return JSON.stringify([sessionArgs.appReceiverApplies(sys), sys.sourceType || "", airspy ? serial.toUpperCase() : serial,
                               sys.host || "", Number(sys.port) || 0, settings]);
    }
    /**
     * Design 5: a new app receiver drops a start waiting on USB access that
     * it would move to another receiver (As saved to one set included), with
     * what that start carries (a roam's transaction, a search's arm, its
     * companions, its one-time hold), so a grant that lands later starts
     * nothing. A wait it leaves on the same receiver keeps waiting.
     */
    function dropStartOnOtherReceiver() {
        if (!mainRoot.awaitingUsbAccess || !mainRoot.pendingStart)
            return;
        if (mainRoot.receiverIdentity(sessionArgs.withAppReceiver(mainRoot.pendingStart)) !== mainRoot.pendingStartReceiver)
            mainRoot.dropPendingStarts("receiver");
    }
    /**
     * The source start map @p sys names (R22): its kind and what tells it
     * apart, the dongle's serial, the Airspy's settings, a server, a port,
     * a file's path.
     */
    function receiverOfMap(sys) {
        var kind = String(sys.sourceType || "");
        var network = kind === "rtltcp" || kind === "tcp";
        return {
            kind: kind,
            rtlSerial: kind === "usb" ? String(sys.rtlSerial || "") : "",
            host: network ? String(sys.host || "") : "",
            port: network || kind === "udp" ? Number(sys.port) || 0 : 0,
            airspy: kind === "airspy" ? Object.assign({}, sys.airspy || {}) : {},
            filePath: kind === "file" ? String(sys.filePath || "") : ""
        };
    }
    /**
     * Note the source a start was accepted on: the one the app built, start
     * map @p sys (on the app receiver while one is set). The session's from
     * now, and kept with the accepted start.
     */
    function noteSessionReceiver(sys) {
        mainRoot.sessionReceiver = mainRoot.receiverOfMap(sys);
        prefs.acceptedStartReceiver = mainRoot.sessionReceiver;
    }
    /**
     * The USB serial the session's start was accepted with, for a Reconnect
     * after a recreation; empty for any device. A session its receiver ended
     * before the recreation was never taken up (gate r1 F4): its receiver is
     * the one the accepted start kept.
     */
    function adoptedDeviceSerial() {
        var receiver = mainRoot.sessionReceiver && mainRoot.sessionReceiver.kind ? mainRoot.sessionReceiver
            : (prefs.acceptedStartKind || "").length > 0 ? prefs.acceptedStartReceiver || {} : {};
        if (receiver.kind !== receiverHealth.source)
            return "";
        return receiver.kind === "airspy" ? String((receiver.airspy || {}).serial || "") : receiver.kind === "usb" ? String(receiver.rtlSerial || "") : "";
    }
    /**
     * What Save as system opens the wizard on from the Spectrum: the
     * session's map, or for one that has none (an Explore session a recreated
     * Activity took up, A-B2b) an Explore map on the session's receiver.
     */
    function foundSessionSystem() {
        if (mainRoot.sessionSystem)
            return mainRoot.sessionSystem;
        return Object.assign(mainRoot.exploreSystem("", "", 0, ""), mainRoot.receiverFields(mainRoot.sessionReceiver));
    }
    /** Open Signal search on the receiver @p system ran on, resolved against the one attached now. */
    function openSignalSearchOn(system) {
        signalSearchScreen.seed(mainRoot.effectiveSource(system.sourceType || "usb") || "usb", system.host || prefs.searchHost || "192.168.1.10", system.port || prefs.searchPort || 1234);
        mainRoot.signalSearchOpen = true;
    }
    // The system map waiting for USB access and its row (-1 for exploration).
    // Issue #924: the map as it was given, never the one the app receiver
    // made of it, so the grant resolves it again, with the attempt it came
    // from (pendingStartInput, the detection of an Explore here), the
    // receiver kind it asked access for and what tells that receiver apart
    // (receiverIdentity()). Each is set with every wait, and read only while
    // pendingStart is.
    property var pendingStart: null
    property var pendingStartInput: null
    property string pendingStartSource: ""
    property string pendingStartReceiver: ""
    property int pendingStartRow: -1
    // Issue #697: the other scan lists the waiting start scans with its own,
    // by uid: the grant starts the lists as they are saved then.
    property var pendingStartCompanions: []
    // Whether the waiting start, once granted, may become where Explore
    // resumes: an Explore-here start keeps false through the permission dialog.
    property bool pendingStartRemember: true
    // Issue #644: the target the waiting scan-list start holds from the start
    // (Listen with its settings), for that start only. Set by every wait and
    // read once by the grant, so a wait dismissed, dropped or replaced by
    // another start never hands it on.
    property string pendingStartHold: ""
    // Leaving Signal search abandons the start it asked for: closing the screen
    // (its Back, the system Back, the window), a later Start it refuses, or Stop.
    // The arm is cancelled, so a USB grant still finishing that start would run a
    // plain decoder session behind Home instead of the search. A start pending
    // from Home is not the search's and keeps waiting.
    function abandonSignalSearchStart() {
        if (signalSearchScreen.searchModel)
            signalSearchScreen.searchModel.cancelArm();
        if (!mainRoot.pendingStart || !mainRoot.pendingStart.signalSearch)
            return;
        mainRoot.awaitingUsbAccess = false;
        mainRoot.pendingStart = null;
        mainRoot.pendingStartRow = -1;
        mainRoot.pendingStartRemember = true;
    }
    // Issue #580: a restore replaces the systems a waiting start or restart
    // names, so entering one drops both rather than letting them run after it.
    // @p reason is cancelPendingRestart()'s: "restore", "close" or "start" (a
    // refused start), each a user decision.
    function dropPendingStarts(reason) {
        cancelPendingRestart(reason || "restore");
        siteRoaming.forgetSiteChoice();
        mainRoot.pendingStartRoam = null;
        if (mainRoot.pendingStart && mainRoot.pendingStart.signalSearch)
            abandonSignalSearchStart();
        mainRoot.awaitingUsbAccess = false;
        mainRoot.pendingStart = null;
        mainRoot.pendingStartRow = -1;
        mainRoot.pendingStartCompanions = [];
        mainRoot.pendingStartRemember = true;
        mainRoot.pendingStartHold = "";
    }
    // WP-S1 shares the saved-session USB gate and initialization bookkeeping.
    property bool pendingScanList: false
    property bool sessionScanList: false
    property bool scanListOpen: false
    property string scanWarnings: ""
    // Why the settings of the session's start were not saved, said over it; an
    // Explore session does not write where it got to then either.
    property string saveNotice: ""
    property bool exploreSaveRefused: false
    // What the settings have of where Explore resumes, as this session knows
    // it: another frequency by the stop is a later choice, which stays.
    property string exploreSavedFreqMhz: ""
    // Lists that the programs share: a start of Explore or Signal search is
    // an attempt, made once as it is asked for: its own receiver, where it
    // goes, a search's ranges, and the sentence when that was not saved
    // (unsaved; "" when it was). The receiver that is set for all is not in
    // it: each start lays that over it. Retry, Reconnect and a wait start the
    // attempt as it was. On the window's own lists the settings have it all,
    // so only what was not saved into them is such an attempt.
    function sharesLists() {
        return !!prefs.sharesLists && prefs.sharesLists();
    }
    function attemptMap(map, said) {
        return mainRoot.sharesLists() || said ? Object.assign(map, {unsaved: said || ""}) : map;
    }
    /**
     * @p map with the receiver of @p own, while the one that is set for all
     * hides that: a USB dongle when none was ever chosen, as the forms begin.
     */
    function onOwnReceiver(map, own) {
        if (!mainRoot.sharesLists() || !mainRoot.appReceiverSet)
            return map;
        return Object.assign(map, {sourceType: own.sourceType || "usb", host: own.host, port: own.port});
    }
    /** Starts @p attempt of Signal search once more, with the ranges that it had. */
    function retrySearch(attempt) {
        mainRoot.openSignalSearchOn(attempt);
        signalSearchScreen.localFailure = signalSearchScreen.searchModel.arm(attempt.searchRanges);
        if (signalSearchScreen.localFailure.length) {
            mainRoot.abandonSignalSearchStart();
            return;
        }
        mainRoot.startWithMap(mainRoot.onAttachedReceiver(attempt), -1, false, {
            input: attempt
        });
        mainRoot.spectrumOpen = false;
    }
    function isAttempt(map) {
        return !!map && map.unsaved !== undefined;
    }
    /**
     * The map of a start after its settings were saved, which @p saved says.
     * A clash starts nothing (null): @p refused is called with the sentence,
     * for the form to show what is stored now.
     */
    function startMap(saved, map, refused) {
        if (saved !== false)
            return mainRoot.attemptMap(map);
        var said = prefs.lastSave();
        if (said.reason === "clash") {
            refused(said.text);
            return null;
        }
        return mainRoot.attemptMap(map, said.text);
    }
    readonly property string usbAccessText: awaitingUsbAccess && decoderHost && !decoderHost.localDeviceReady ? decoderHost.localDeviceStatus : ""
    readonly property string failureText: startError.length > 0 ? startError : usbAccessText.length > 0 ? usbAccessText : receiverNoticeText.length > 0 ? receiverNoticeText : hostFailure

    // WP-S2: consume each attachment once; blocked events are never deferred.
    Binding {
        target: uiController
        property: "autoStartBlocked"
        // A backup flow counts for its whole length: its system pickers show no sheet.
        // So does a permission prompt of the host's own, until it is answered or expires (#647),
        // and a close for a restart once it has begun, until the app is gone (#830).
        // #786: so does a GPS roam under way, and a restart the user asked for.
        value: siteRoaming.transactionActive || mainRoot.pendingRestart !== null || mainRoot.sessionDestination.length > 0 || mainRoot.wizardOpen || mainRoot.scanListOpen || mainRoot.exploreSetupOpen || mainRoot.signalSearchOpen || mainRoot.diagnosticsOpen || mainRoot.licensesOpen || mainRoot.callRecordingsOpen || mainRoot.capturesOpen || mainRoot.mapOpen || mainRoot.radioReferenceAccountOpen || mainRoot.importsOpen || mainRoot.radioReferenceOpen || mainRoot.spectrumOpen || mainRoot.talkgroupsOpen || mainRoot.awaitingUsbAccess || (!!decoderHost && decoderHost.localDeviceRequestPending === true) || homeScreen.managementSheetOpen || siteChooser.visible || Navigation.modals.length > 0 || backup.flowActive || restartCloser.active || incomingDocument.busy
    }
    Connections {
        target: uiController
        function onAutoStartRequested(kind, uid, companions) {
            var row = kind === "saved" ? savedSystems.rowForUid(uid) : kind === "scan" ? scanLists.rowForUid(uid) : -1;
            // Deliberately silent for a target removed since it last started:
            // nobody asked for this start (a dongle was plugged in), so a
            // "removed" banner would only be noise. Unlike a tap, nothing is
            // refused here.
            if (row < 0)
                return;
            // B2: through each kind's gate, so an avoided site or a list that
            // became a draft is refused as its card would refuse it, before
            // any USB request, not started.
            if (kind === "saved")
                mainRoot.startSavedByUid(uid);
            else
                mainRoot.startScanByUid(uid, companions || [], "");
        }
    }

    // ---- A file another app opened with DSD-neo, or shared to it (#831) ----
    // Unlike an attachment it waits, in the host's slot, until nothing on
    // screen has state it could lose: no sheet, no flow with a form or a
    // choice under way, no copy, transfer, apply, picker, USB prompt, listen
    // restart or close for a restart (#830) in flight, and the session state known (before the host's first
    // poll a running session reads as Idle, and the Imports screen would hide
    // under it). Layers that only show things (Imports at rest, Diagnostics,
    // Licenses, Call recordings, Spectrum, Talkgroups, the session's History
    // and Settings) may stay beneath; routing closes them.
    readonly property bool intakeFree: !!decoderHost && decoderHost.sessionStateKnown === true && Navigation.modals.length === 0 && !incomingDocument.busy
        && !wizardOpen && (prefs.welcomeDone || monitorMode) && !scanListOpen && !exploreSetupOpen && !signalSearchOpen && !radioReferenceOpen && !radioReferenceAccountOpen
        && !backup.flowActive && !backup.busy && !importedFiles.importing && !importsScreen.importActive && !radioReference.busy && !replayFiles.copying
        && decoderHost.recordingTransferActive !== true && !importsScreen.mapApplyActive && !monitor.keyApplyActive && decoderHost.documentRequestPending !== true
        && !awaitingUsbAccess && decoderHost.localDeviceRequestPending !== true && !restartInFlight
        && !restartCloser.active
    // Never at once: an owner that lets go and takes hold again in one turn
    // (a stop and its restart) is not raced.
    onIntakeFreeChanged: {
        if (intakeFree)
            Qt.callLater(mainRoot.maybeTakeIncoming);
    }
    Connections {
        target: decoderHost
        ignoreUnknownSignals: true
        function onIncomingDocumentChanged() {
            Qt.callLater(mainRoot.maybeTakeIncoming);
        }
    }
    function maybeTakeIncoming() {
        if (mainRoot.intakeFree && decoderHost.incomingDocumentPending)
            incomingDocument.begin();
    }
    // The layers allowed under the intake: none may cover where it goes. Done
    // before the destination is called, since closing Imports after would
    // cancel the import just begun. @p keepImports keeps Imports and, during
    // a session, the session's Settings it opens over.
    function closeIntakeLayers(keepImports) {
        diagnosticsOpen = false;
        licensesOpen = false;
        callRecordingsOpen = false;
        capturesOpen = false;
        closeMap(false);
        spectrumOpen = false;
        talkgroupsOpen = false;
        // Imports kept over the session's Settings is closed first when they
        // are not open yet, so its layer comes back above theirs.
        if (!keepImports || (monitorMode && sessionDestination !== "settings"))
            importsOpen = false;
        sessionDestination = keepImports && monitorMode ? "settings" : "";
    }
    function routeIncoming(target, ref, name, type) {
        closeIntakeLayers(target === "import");
        if (target === "restore") {
            // Its end notice shows on the Settings Backup card.
            if (!monitorMode)
                currentTab = 2;
            incomingDocument.handOffDone(backupFlow.restoreFromReference(ref));
        } else if (target === "targets") {
            scanListEditor.openFor(-1);
            scanListOpen = true;
            incomingDocument.handOffDone(scanListEditor.importTargetsFrom(ref, name));
        } else {
            importsOpen = true;
            // Once the screen shows: it refuses an import while hidden.
            Qt.callLater(function () {
                incomingDocument.handOffDone(importsScreen.importIncoming(ref, name, type));
            });
        }
    }

    readonly property bool expanded: safeArea.width >= 840
    property int currentTab: 0
    property string sessionDestination: ""
    function requestBack() {
        if (leavingSearch) {
            cancelPendingRestart("back");
            return;
        }
        cancelPendingRestart("back");
        if (Navigation.back(mainRoot))
            return;
        if (currentTab !== 0 && !monitorMode) {
            currentTab = 0;
            return;
        }
        // A desktop has nothing further back: Esc never closes the window or ends a session.
        if (Desktop.on)
            return;
        if (!prefs.backgroundListening && sessionActive())
            decoderHost.stop();
        if (!decoderHost.moveToBackground())
            mainRoot.close();
    }
    function sessionActive() {
        return decoderHost && decoderHost.sessionActive;
    }
    function updateSystemBars() {
        var host = decoderHost;
        if (host && typeof host.setDarkAppearance === "function")
            host.setDarkAppearance(Theme.dark);
    }
    // A page that goes with the keyboard on it leaves it nowhere, and a key press is then lost. Only while this window is
    // the one in use: another in front has the keyboard for a while, and Qt gives it back to the field that had it.
    onActiveFocusItemChanged: {
        if (Desktop.on)
            keysTaken.restart();
    }
    Timer {
        id: keysTaken
        interval: 0
        onTriggered: {
            if (mainRoot.active && mainRoot.activeFocusItem === null)
                safeArea.forceActiveFocus();
        }
    }
    Component.onCompleted: {
        // A desktop's Escape is a key press, and the screens are beside the safe area that takes it, not in it: a key
        // that no control wants ends at what holds them all. Android's Back comes to the window itself.
        if (Desktop.on)
            contentItem.Keys.forwardTo = [safeArea];
        Desktop.shortcutsFor(mainRoot, nav);
        mainRoot.pruneScanCompanions();
        updateSystemBars();
        adoptReattachedSession();
        publishChannelNames();
        // A document offered before Main was there (no signal comes for it).
        Qt.callLater(mainRoot.maybeTakeIncoming);
    }
    onActiveChanged: {
        if (active) {
            updateSystemBars();
            listsLook.content = true;
        }
    }
    // Lists that the programs share: what another one changed is shown while nothing is being edited here, pressed or
    // typed, and at once when that ends. A form goes on with what it was opened with, and its save tells what both
    // changed. Nobody looks while the window is hidden or minimized, and never on the window's own lists.
    readonly property bool listsQuiet: intakeFree && !typesIn(activeFocusItem) && visible && visibility !== Window.Minimized
    // Whether @p item takes text that is not saved yet. A selector that takes none is no field.
    function typesIn(item) {
        return Navigation.editsText(item) && item.editable !== false;
    }
    Timer {
        id: listsLook
        objectName: "listsLook"
        // By what is in the files: the first time after the window came forward.
        property bool content: false
        interval: 1000
        repeat: true
        triggeredOnStart: true
        running: mainRoot.listsQuiet && mainRoot.sharesLists()
        onTriggered: {
            // While another window has the keyboard, the field that gets it back holds what was typed all the same.
            if (PressGate.mouseDown() || mainRoot.typesIn(PressGate.focusItemOf(mainRoot.contentItem)))
                return;
            var all = content;
            content = false;
            sessionArgs.lookAtLists(all);
        }
    }
    Connections {
        target: Theme
        function onDarkChanged() {
            mainRoot.updateSystemBars();
        }
    }
    // A list added or edited names its targets in History at once.
    Connections {
        target: scanLists
        function onCountChanged() {
            mainRoot.publishChannelNames();
        }
        function onDataChanged() {
            mainRoot.publishChannelNames();
        }
    }
    // An entry goes by the name of its system, which another program can change.
    Connections {
        target: savedSystems
        enabled: mainRoot.sharesLists()
        function onModelReset() {
            mainRoot.publishChannelNames();
        }
    }
    Connections {
        target: decoderHost
        ignoreUnknownSignals: true
        function onBackRequested() {
            mainRoot.requestBack();
        }
    }
    // Issue #902: the safe area takes Escape and Back for the whole app (its
    // Keys handlers run requestBack()), so it is where a control that turns
    // unreachable hands the keyboard when nothing on top declares its own
    // (Navigation.keyOwner()).
    Binding {
        target: Navigation
        property: "backTarget"
        value: safeArea
    }
    Binding {
        target: Navigation
        property: "rootSurfaces"
        value: mainRoot.signalSearchOpen && mainRoot.sessionActive() ? [signalSearchScreen] : mainRoot.monitorMode ? [monitor] : !prefs.welcomeDone ? [onboarding] : [nav, mainRoot.currentTab === 0 ? homeScreen : mainRoot.currentTab === 1 ? historyRoot : settingsRoot]
    }
    NavigationLayer {
        surface: wizard
        active: mainRoot.wizardOpen
        onLeave: wizard.requestBack()
    }
    NavigationLayer {
        surface: signalSearchScreen
        active: mainRoot.signalSearchOpen && !mainRoot.sessionActive()
        onLeave: signalSearchScreen.requestClose()
    }
    NavigationLayer {
        surface: exploreSetup
        active: mainRoot.exploreSetupOpen
        onLeave: exploreSetup.requestClose()
    }
    NavigationLayer {
        surface: scanListEditor
        active: mainRoot.scanListOpen
        onLeave: scanListEditor.requestClose()
    }
    NavigationLayer {
        surface: spectrumLoader
        active: mainRoot.spectrumOpen
        onLeave: mainRoot.spectrumOpen = false
    }
    NavigationLayer {
        surface: talkgroupsScreen
        active: mainRoot.talkgroupsOpen
        onLeave: mainRoot.talkgroupsOpen = false
    }
    NavigationLayer {
        id: sessionToolsLayer
        surface: sessionTools
        active: mainRoot.sessionDestination.length > 0
        onLeave: mainRoot.sessionDestination = ""
    }
    NavigationLayer {
        id: importsLayer
        surface: importsScreen
        active: mainRoot.importsOpen && (!mainRoot.monitorMode || mainRoot.sessionDestination === "settings")
        onLeave: mainRoot.importsOpen = false
    }
    NavigationLayer {
        id: diagnosticsLayer
        surface: diagnosticsScreen
        active: mainRoot.diagnosticsOpen
        onLeave: mainRoot.diagnosticsOpen = false
    }
    NavigationLayer {
        id: licensesLayer
        surface: licensesScreen
        active: mainRoot.licensesOpen
        onLeave: licensesScreen.requestClose()
    }
    NavigationLayer {
        id: callRecordingsLayer
        surface: callRecordingsScreen
        active: mainRoot.callRecordingsOpen
        onLeave: mainRoot.callRecordingsOpen = false
    }
    NavigationLayer {
        id: capturesLayer
        surface: capturesScreen
        active: mainRoot.capturesOpen
        onLeave: mainRoot.capturesOpen = false
    }
    NavigationLayer {
        id: mapLayer
        surface: mapLoader
        active: mainRoot.mapOpen
        onLeave: mainRoot.closeMap(true)
    }
    NavigationLayer {
        id: radioReferenceAccountLayer
        surface: radioReferenceAccountScreen
        active: mainRoot.radioReferenceAccountOpen
        onLeave: mainRoot.radioReferenceAccountOpen = false
    }
    NavigationLayer {
        surface: radioReferenceScreen
        active: mainRoot.radioReferenceOpen
        // Through the screen, which asks before a site selection goes (issue #718).
        onLeave: radioReferenceScreen.requestClose()
    }
    property bool wizardOpen: false
    property bool exploreSetupOpen: false
    property bool signalSearchOpen: typeof signalSearch !== "undefined" && decoderHost.sessionActive && !!signalSearch.status.owned
    property bool licensesOpen: false
    property bool callRecordingsOpen: false // issue #708
    property bool capturesOpen: false // issue #940
    // Issue #940: the Captures screen, from Settings or the Radio sheet's Record I/Q row.
    function openCaptures() {
        sessionRadio.visible = false;
        capturesOpen = true;
    }
    // Issue #909: History's playlist, which both History screens' bars show,
    // and its events, each read out once by the bar that can be read.
    property PlaylistStatus playlistStatus: PlaylistStatus {
        objectName: "playlistStatus"
    }
    // Issue #800: the map, pushed from the session menu or History, over the
    // tab shell and the session tools alike. It stays open across a Stop
    // (its tracks are the app's, not the session's). mapReturn is the History
    // row a "Show on map" came from ({uid, sheet}), for Back to reopen.
    property bool mapOpen: false
    property var mapReturn: null
    function openMap() {
        mapLoader.active = true;
        // The control that opened it (History's Map) takes the focus back on
        // Back; opened from the session menu, the session-menu return below
        // gives it to Session options.
        mapReturn = {focus: mainRoot.activeFocusItem};
        if (mapLoader.item)
            (mapLoader.item as MapScreen).clearPin();
        mapOpen = true;
    }
    function openMapFor(record, sheet) {
        mapLoader.active = true;
        mapReturn = {uid: record.uid, sheet: sheet, focus: sheet.mapOpener};
        mapOpen = true;
        if (mapLoader.item)
            (mapLoader.item as MapScreen).showPin(record);
    }
    // @p returning: Back from a "Show on map" opens its row's sheet again
    // when the row is still logged and its screen shows, else the focus goes
    // back to that screen; a close the app makes (an intake) does neither.
    function closeMap(returning) {
        var back = mapReturn;
        mapReturn = null;
        if (!mapOpen)
            return;
        mapOpen = false;
        if (mapLoader.item)
            (mapLoader.item as MapScreen).clearPin();
        if (returning && back)
            Qt.callLater(mainRoot.returnFromMap, back);
    }
    function focusBack(item) {
        if (!item || !Navigation.presented(item) || !item.enabled || !Navigation.allows(item))
            return false;
        item.forceActiveFocus();
        return true;
    }
    // The session-menu return: every screen or sheet a session-menu row
    // opens (History, Activity, Settings, Talkgroups, Diagnostics, Map,
    // Spectrum, Sites, Radio, Scan lists, Edit) gives the keyboard focus back
    // to Session options once the app is back on the session's screen, or to
    // the screen underneath when a Stop took the session away meanwhile. By the
    // time a row fires, the menu has closed onto the covered monitor and the
    // window root holds the focus, so nothing else knows where to return.
    // It runs after the closing screen's own restores (a sheet's opener, the
    // map's), and only when those left no control focused.
    property Item sessionMenuReturn: null
    function noteSessionMenuReturn() {
        sessionMenuReturn = monitor.sessionOptions;
    }
    function settleSessionMenuReturn() {
        if (sessionMenuReturn === null || Navigation.layers.length > 0 || Navigation.modals.length > 0)
            return;
        Qt.callLater(function () {
            sessionMenuReturnTimer.restart();
        });
    }
    Timer {
        id: sessionMenuReturnTimer
        interval: 0
        onTriggered: mainRoot.finishSessionMenuReturn()
    }
    function finishSessionMenuReturn() {
        var target = sessionMenuReturn;
        if (target === null || Navigation.layers.length > 0 || Navigation.modals.length > 0)
            return;
        sessionMenuReturn = null;
        var item = mainRoot.activeFocusItem;
        var surfaces = Navigation.rootSurfaces;
        var onControl = item !== null && item !== mainRoot.contentItem && surfaces.indexOf(item) < 0
            && Navigation.presented(item) && Navigation.allows(item);
        if (onControl)
            return;
        if (!focusBack(target))
            focusScreen();
    }
    Connections {
        target: Navigation
        function onLayersChanged() {
            mainRoot.settleSessionMenuReturn();
        }
        function onModalsChanged() {
            mainRoot.settleSessionMenuReturn();
        }
    }
    function focusScreen() {
        var surfaces = Navigation.rootSurfaces;
        for (var i = surfaces.length - 1; i >= 0; --i) {
            if (focusBack(surfaces[i]))
                return true;
        }
        return false;
    }
    function returnFromMap(back) {
        if (mapOpen)
            return;
        if (!back.sheet) {
            // The opener gone (a Stop under the map took the monitor away):
            // the screen the map leaves to, so Tab has somewhere to start.
            if (!focusBack(back.focus))
                focusScreen();
            return;
        }
        var host = back.sheet.parent;
        if (callHistory.rowForUid(back.uid) >= 0 && host && Navigation.presented(host) && Navigation.allows(host)) {
            back.sheet.open(callHistory.recordFor(back.uid));
            // Its close returns to the row, found again by uid: the item the
            // sheet first opened from may be gone (review r1).
            var row = typeof host.rowFocusFor === "function" ? host.rowFocusFor(back.uid) : null;
            if (row)
                back.sheet.previousFocus = row;
        }
        // The row gone (or its screen covered): the list it was in, else what
        // opened the sheet, else the sheet's screen.
        else if (!(host && typeof host.focusList === "function" && host.focusList()) && !focusBack(back.focus))
            back.sheet.restoreFocus(null);
    }
    property bool radioReferenceAccountOpen: false
    property bool diagnosticsOpen: false // WP-F5
    property bool importsOpen: false
    onRadioReferenceOpenChanged: {
        if (!radioReferenceOpen)
            radioReference.cancel();
    }
    property bool radioReferenceOpen: false
    // Whether the RadioReference screen was pushed from the wizard. Coming back
    // to an open wizard fills in the answers it is already asking for; coming
    // back to Settings or the imports library opens one instead, so the import
    // still ends as a saved system.
    property bool radioReferenceFromWizard: false
    // The saved-systems row the running session was started from, or -1. Lets a
    // wizard save on that same row push its CSV files into the live session.
    property int sessionRow: -1
    // The system of that row while the session has one. Its row can be another
    // one by now, so what is done with it goes by this.
    readonly property string sessionRowUid: mainRoot.sessionRow >= 0 && mainRoot.sessionSystem ? mainRoot.sessionSystem.uid || "" : ""
    // The spectrum view is pushed over the monitor, so it can only be open
    // while a session is; ending one has to take it down with it.
    property bool spectrumOpen: false
    property bool talkgroupsOpen: false
    // The saved-system map the running session was started from.
    property var sessionSystem: null
    // Issue #903: the tuning the running session was started with
    // (TalkgroupSaveFlow.tuningOf()), what a talkgroup list it saves is
    // attached under. sessionSystem follows an edit of its system, whose new
    // frequency or decode mode the running decoder does not take; this does
    // not. Empty, which attaches nothing, for a session this window did not
    // start (a recreated Activity cannot know what it was started with). A
    // change the decoder applied live is the export result's to tell
    // (tuningMoved): the decoder records it as it runs the export.
    property var sessionTuning: ({})
    // The standalone saved system the session runs, by UID: empty for a scan
    // list, Explore, a signal search or a wizard test. What the session may
    // write back to (radio controls, the decryption profile for future starts).
    readonly property string sessionSavedSystemUid: !mainRoot.exploring && !mainRoot.sessionScanList && mainRoot.sessionSystem
        && !mainRoot.sessionSystem.signalSearch ? (mainRoot.sessionSystem.uid || "") : ""
    // Issue #899 (B11): the squelch that saved system keeps ("" for none), which the Radio and Squelch sheets clear.
    readonly property string sessionSavedSquelch: mainRoot.sessionSavedSystemUid.length > 0
        && mainRoot.sessionSystem.radioSettings && mainRoot.sessionSystem.radioSettings.squelch !== undefined
        ? String(mainRoot.sessionSystem.radioSettings.squelch) : ""
    property bool awaitingSessionInitialized: false
    // What the session was started as ("scan", "explore" or "saved") and the UID
    // that names it, decided when the host accepts the start. The
    // post-initialization edge records these rather than the session as it
    // stands then: an Explore taken while the session was still starting (issue
    // #671) changes what it is now, not what was started, and a scan list
    // recorded with no UID could never be resumed.
    property string sessionStartKind: ""
    property string sessionStartUid: ""
    // Issue #697: a scan session can scan other lists beside its own: their
    // uids as the start named them (recorded with the two above, so a restart,
    // a recreated Activity and auto-start bring back the same session), and
    // the lists themselves, as they were when it started. Empty for any other
    // start, and for a scan of one list.
    property var sessionStartCompanions: []
    property var sessionCompanions: []
    // The session's lists in list order -- list 1 is the session's own, then
    // its companions -- for naming a list by the number the decoder gives it.
    readonly property var sessionLists: {
        if (!mainRoot.sessionScanList)
            return [];
        var own = mainRoot.operatorHolds ? mainRoot.pausedScanSystem : mainRoot.sessionSystem;
        return [own || {}].concat(mainRoot.sessionCompanions);
    }
    /** The name list @p number (1-based) goes by in this session, or empty. */
    function sessionListName(number) {
        var list = mainRoot.sessionLists[number - 1];
        return list && list.name ? list.name : "";
    }
    /** The lists @p uids name that still exist, in order: a list removed since is left out, each on its own. */
    function scanListsByUid(uids) {
        var lists = [];
        for (var uid of uids || []) {
            var list = scanLists.getByUid(uid);
            if (list && list.uid)
                lists.push(list);
        }
        return lists;
    }
    /** The lists @p uids name, by position: a list removed since keeps its
     *  place as an empty map, so list N of a running session stays list N
     *  (the decoder still runs it; its own name stands in). */
    function scanListsAt(uids) {
        return (uids || []).map(function (uid) {
            var list = scanLists.getByUid(uid);
            return list && list.uid ? list : {};
        });
    }
    /** @p uids without the ones no list has any more. */
    function existingScanListUids(uids) {
        return mainRoot.scanListsByUid(uids).map(function (list) {
            return list.uid;
        });
    }
    // A removed list leaves the remembered scan session with it, so the next
    // start (an auto-start included) does not look for it; so does one gone
    // before this start (a restore stopped short of forgetting them). The
    // accepted start's record is never cut: a recreated Activity names the
    // running session's lists from it by position (the host can still read
    // idle when this runs), and every start writes it anew.
    // Lists that cannot be read, or not all of them, are not gone.
    function pruneScanCompanions() {
        if (!scanLists.whole)
            return;
        var started = mainRoot.existingScanListUids(prefs.lastStartedCompanions);
        if (started.length !== (prefs.lastStartedCompanions || []).length)
            prefs.lastStartedCompanions = started;
    }
    Connections {
        target: scanLists
        function onCountChanged() {
            mainRoot.pruneScanCompanions();
        }
    }

    property bool sessionReachedRunning: false

    function recordSessionInitialized() {
        if (!mainRoot.awaitingSessionInitialized || !mainRoot.sessionSystem)
            return;
        mainRoot.awaitingSessionInitialized = false;
        // #786: the edge GPS roaming arms on, and a roam's start is done at.
        siteRoaming.noteSessionInitialized();
        // Accepted argv is only a request. These writes belong to the engine's
        // post-initialization edge, after file validation and tuner open.
        if (mainRoot.onAndroid && prefs.backgroundListening && !prefs.notificationExplained && decoderHost.notificationPermissionNeeded)
            notificationExplanation.visible = true;
        prefs.rememberStarted(mainRoot.sessionStartKind, mainRoot.sessionStartUid, mainRoot.sessionStartKind === "scan" ? mainRoot.sessionStartCompanions : []);
        if (mainRoot.sessionStartKind === "scan")
            scanLists.touch(scanLists.rowForUid(mainRoot.sessionStartUid));
        else if (mainRoot.sessionStartKind === "saved")
            savedSystems.touch(savedSystems.rowForUid(mainRoot.sessionStartUid));
    }
    Connections {
        target: decoderHost
        function onSessionInitialized() {
            mainRoot.recordSessionInitialized();
        }
        function onSessionStateChanged() {
            if (decoderHost.sessionState === 4) {
                // A search that failed to stop hands off nothing: its screen
                // closes onto Home's failure card.
                if (mainRoot.leavingSearch)
                    mainRoot.signalSearchOpen = false;
                mainRoot.cancelPendingRestart("failed");
            }
            if (decoderHost.sessionState === 0 && mainRoot.attemptedSource && mainRoot.attemptedSource.system.sourceType === "file") {
                var host = decoderHost;
                mainRoot.completionMessage = host.terminalReason === 1 ? qsTr("Replay completed: %1").arg(mainRoot.attemptedSource.system.filePath.substring(mainRoot.attemptedSource.system.filePath.lastIndexOf('/') + 1)) : host.terminalReason === 2 ? qsTr("Replay stopped") : "";
            }
            if (decoderHost.sessionState === 0 && mainRoot.attemptedSource && mainRoot.attemptedSource.kind === "config" && decoderHost.terminalReason === 1)
                mainRoot.completionMessage = qsTr("Replay completed: %1").arg(mainRoot.attemptedSource.system.name);
            if (decoderHost.sessionState === 0 && mainRoot.pendingRestart)
                Qt.callLater(mainRoot.finishPendingRestart);
            mainRoot.settleRestartStart();

            if (decoderHost.sessionState === 2) {
                mainRoot.sessionReachedRunning = true;

                if (!decoderHost.signalsSessionInitialized)
                    mainRoot.recordSessionInitialized();
                mainRoot.adoptReattachedSession();
                mainRoot.syncOperatorHold();
            } else if (decoderHost.sessionState === 0 && mainRoot.sessionReachedRunning) {
                mainRoot.awaitingSessionInitialized = false;
            }
        }
    }
    // Whether this session is free to be retuned by hand. False for anything
    // started from a saved system — its card names a frequency, and wandering off
    // it makes the card a lie and mis-files the calls heard afterwards. Set at
    // start, and again if the user asks to explore from where they are.
    property bool exploring: false
    // Whether this explore session writes where it got to back to Explore's
    // prefs; false for Explore here.
    property bool exploreRemembered: true
    // Sampled while an explore session runs, not read at the end of one: the
    // metrics are cleared the moment the session stops, so asking then would
    // persist a zero and lose the frequency the user had found.
    property string lastExploreFreqMhz: ""

    Connections {
        target: metrics
        function onTunerChanged() {
            if (mainRoot.exploring && metrics.centerFreqHz > 0)
                mainRoot.lastExploreFreqMhz = Util.mhzValueText(metrics.centerFreqHz);
        }
        function onControlChanged() {
            mainRoot.syncOperatorHold();
        }
    }

    // Issue #671: the operator holding the tuner -- a scan paused by Go to (or by
    // a frequency entered anywhere else), an owner released by Explore from
    // here, or any manual tune that moved the receiver off its session -- as the
    // decoder reports it, never as a command was queued. The session map the
    // monitor names gives way to "Exploring" while the hold lasts and comes back
    // when a resume ends it, so a pause or a resume made from the API or the
    // terminal names the session the same way. A scan list's session becomes an
    // Explore one for the hold: the receiver is the operator's to tune by hand,
    // tap and drag included, until Resume scan (and for good if the paused scan
    // is then stopped). History needs none of this: each call carries who held
    // the tuner when it began.
    property bool operatorHolds: false
    // The session's own map and saved row while the operator holds the tuner:
    // what Resume scan returns to, and what names the targets once it has.
    property var pausedScanSystem: null
    property int pausedSessionRow: -1
    // Issue #671: a trunk-scan target's id is the app's uid for its entry, and a
    // call with no name of its own is named by the channel it was heard on. The
    // names here are what the monitor and History show in place of those ids.
    // Issue #697: every list of the session's, merged.
    readonly property var scanChannelNames: mainRoot.channelNamesOfLists(mainRoot.sessionScanList ? mainRoot.sessionLists : [mainRoot.operatorHolds ? mainRoot.pausedScanSystem : mainRoot.sessionSystem])
    onScanChannelNamesChanged: mainRoot.publishChannelNames()
    // An Explore asked for and not yet answered: the release is in the queue, or
    // the options that say whether anything owned the tuner have not arrived.
    property bool exploreRequested: false

    // A recreated Activity finds a session it did not start (the service
    // outlived the old one): it takes the identity of the start the host last
    // accepted (the acceptedStart pref pair, written with the start, so a session
    // recreated before its initialization edge is still itself), as a start in
    // this UI would have set it. A scan list is still one -- its targets are
    // named from the list, a pause hands the receiver to the operator with
    // Resume scan; an Explore session is still free to tune; a saved system has
    // its map and row back (its title, sites, Edit, the key sheet's system). A
    // start in this UI sets the identity itself, and keeps it after the session
    // ends: a late initialization edge still records it.
    function adoptReattachedSession() {
        if (decoderHost.sessionState !== 2 || mainRoot.sessionStartKind.length > 0 || mainRoot.pendingStart)
            return;
        mainRoot.sessionStartKind = prefs.acceptedStartKind || "";
        mainRoot.sessionStartUid = prefs.acceptedStartUid || "";
        mainRoot.sessionAdopted = true;
        mainRoot.sessionSerial += 1;
        mainRoot.sessionStartCompanions = mainRoot.sessionStartKind === "scan" ? prefs.acceptedStartCompanions : [];
        mainRoot.sessionCompanions = mainRoot.scanListsAt(mainRoot.sessionStartCompanions);
        // Issue #924: the receiver it was accepted on, never the app
        // receiver as it is now; its maps run on it. A record that names no
        // start names no receiver either.
        mainRoot.sessionReceiver = mainRoot.sessionStartKind.length > 0 ? prefs.acceptedStartReceiver || ({}) : ({});
        if (mainRoot.sessionStartKind === "scan") {
            mainRoot.sessionScanList = true;
            var list = scanLists.getByUid(mainRoot.sessionStartUid);
            if (list && list.uid)
                mainRoot.sessionSystem = mainRoot.withSessionReceiver(list);
            // As its start was accepted: its lists may have been deleted since, their target files with them.
            mainRoot.sessionTargets = prefs.acceptedStartTargets;
        } else if (mainRoot.sessionStartKind === "explore") {
            mainRoot.exploring = true;
            // Where it got to before the recreation is not known here.
            mainRoot.exploreRemembered = false;
        } else if (mainRoot.sessionStartKind === "saved" && mainRoot.sessionStartUid.length > 0) {
            var sys = savedSystems.getByUid(mainRoot.sessionStartUid);
            if (sys && sys.uid) {
                mainRoot.sessionSystem = mainRoot.withSessionReceiver(sys);
                mainRoot.sessionRow = savedSystems.rowForUid(sys.uid);
            }
        }
        mainRoot.syncOperatorHold();
        // #786: a session this window did not start never arms GPS roaming,
        // and says so.
        siteRoaming.noteSessionAdopted(mainRoot.sessionStartKind);
    }

    // The receiver an Explore map stands on when the operator takes the tuner:
    // the session's (issue #924), else the session map's, or with none (a
    // session the UI could not name) the running input's own, so the pill and
    // Save as system match the receiver rather than assume a USB one. Off a
    // radio there is none to name.
    function heldReceiver(map) {
        var running = mainRoot.receiverFields(mainRoot.sessionReceiver);
        if (running.sourceType)
            return running;
        if (map && map.sourceType)
            return map;
        return metrics.radioSource || {};
    }
    // A-B2: the Explore map the operator's hold names, at @p freqMhz on
    // receiver @p held, with the device it opens (its RTL-SDR or Airspy
    // serial), so Save as system keeps the dongle the session ran on.
    function heldExploreSystem(held, freqMhz) {
        var map = mainRoot.exploreSystem(held.sourceType || "", held.host || "", held.port || 0, freqMhz);
        if (held.sourceType === "usb" && held.rtlSerial)
            map.rtlSerial = String(held.rtlSerial);
        if (held.sourceType === "airspy" && held.airspy)
            map.airspy = Object.assign({}, held.airspy);
        return map;
    }

    function forgetOperatorHold() {
        mainRoot.operatorHolds = false;
        mainRoot.pausedScanSystem = null;
        mainRoot.pausedSessionRow = -1;
        mainRoot.exploreRequested = false;
    }

    function syncOperatorHold() {
        // The lifecycle's Running, which a reattached Activity finds as well as a start.
        if (decoderHost.sessionState !== 2 || !metrics.optionsKnown)
            return;
        if (metrics.operatorTuned && !mainRoot.operatorHolds) {
            mainRoot.operatorHolds = true;
            mainRoot.pausedScanSystem = mainRoot.sessionSystem;
            mainRoot.pausedSessionRow = mainRoot.sessionRow;
            mainRoot.sessionRow = -1;
            var held = mainRoot.heldReceiver(mainRoot.sessionSystem);
            mainRoot.sessionSystem = mainRoot.heldExploreSystem(held, metrics.centerFreqHz > 0 ? Util.mhzValueText(metrics.centerFreqHz) : "");
            if (mainRoot.sessionScanList) {
                // Not Explore's to remember: the list is coming back.
                mainRoot.exploring = true;
                mainRoot.exploreRemembered = false;
            }
        } else if (!metrics.operatorTuned && mainRoot.operatorHolds) {
            // Resumed: the scan has the tuner again, and the session is what it
            // was started as.
            mainRoot.sessionSystem = mainRoot.pausedScanSystem;
            mainRoot.sessionRow = mainRoot.pausedSessionRow;
            mainRoot.exploring = mainRoot.sessionStartKind === "explore";
            mainRoot.exploreRemembered = !mainRoot.exploreSaveRefused;
            mainRoot.operatorHolds = false;
            mainRoot.pausedScanSystem = null;
            mainRoot.pausedSessionRow = -1;
        }
        if (!mainRoot.exploreRequested)
            return;
        if (mainRoot.operatorHolds) {
            mainRoot.exploreRequested = false;
        } else if (!metrics.tunerControlled && metrics.scanKind === 0) {
            // Nothing owned the tuner, so the decoder has no hold to report.
            mainRoot.exploreRequested = false;
            mainRoot.exploreWithNoOwner();
        }
    }

    // Explore from a session nothing was steering (a conventional saved system):
    // the receiver has not moved yet, so the decoder has no hold to report, and
    // the session detaches here. History is left alone: the calls heard until the
    // first tune are still the system's, and that tune stamps the ones after it
    // as the operator's.
    function exploreWithNoOwner() {
        var was = mainRoot.heldReceiver(mainRoot.sessionSystem);
        mainRoot.sessionSystem = mainRoot.heldExploreSystem(was, mainRoot.lastExploreFreqMhz);
        // Which also means the saved row is no longer this session's, so the
        // session's edit action must not open -- and push CSVs into -- a system
        // the session detached from.
        mainRoot.sessionRow = -1;
    }

    // Suppresses a failure banner the user has read. Reset on the next start so a
    // repeat of the same failure is reported again rather than swallowed.
    property string dismissedFailure: ""
    readonly property bool showFailure: !monitorMode && failureText.length > 0 && failureText !== dismissedFailure
    function revealFailure() {
        // Settings subpages can outlive a clean stop. If the failure arrives
        // afterward, leave them through navigation so Home is actually exposed
        // and their input/navigation cleanup still runs.
        for (var layer of [importsLayer, diagnosticsLayer, licensesLayer, callRecordingsLayer, capturesLayer, radioReferenceAccountLayer]) {
            if (layer.active)
                layer.leave();
        }
        currentTab = 0;
        // B5: on a brokered host Home keeps its scroll position across a
        // session, which can leave the notice and the receiver's panel out of
        // view. The desktop keeps where it was.
        if (decoderHost && decoderHost.localDeviceBrokered)
            homeScreen.revealTop();
    }
    onShowFailureChanged: {
        // A host failure can arrive after the session-active notification.
        if (showFailure)
            revealFailure();
    }

    // Dismissing the banner abandons a start still waiting on USB access; the
    // flag must not linger, or a dongle detached minutes later while idle would
    // resurrect a permission banner the user never asked about. It abandons a
    // restart Retry queued for the decoder's next idle turn as well (B13).
    onDismissedFailureChanged: {
        if (dismissedFailure.length > 0) {
            cancelPendingRestart("dismiss");
            siteRoaming.forgetSiteChoice();
            mainRoot.pendingStartRoam = null;
            awaitingUsbAccess = false;
            mainRoot.pendingStart = null;
            mainRoot.pendingStartRow = -1;
            mainRoot.pendingStartRemember = true;
        }
    }

    // The USB permission dialog answers long after the tap that asked: when the
    // grant lands, finish that start instead of leaving a screen that looks like
    // nothing happened until a second tap.
    Connections {
        target: decoderHost
        function onLocalDeviceChanged() {
            // #786: access refused for a GPS roam's start ends it refused; its
            // banner stays, and a later grant starts nothing.
            if (mainRoot.awaitingUsbAccess && mainRoot.pendingStartRoam && !decoderHost.localDeviceReady
                && decoderHost.localDeviceFailureKind === mainRoot.usbDevicePermission && !decoderHost.localDeviceRequestPending) {
                var denied = mainRoot.pendingStartRoam;
                mainRoot.pendingStartRoam = null;
                mainRoot.pendingStart = null;
                mainRoot.pendingStartRow = -1;
                siteRoaming.noteUsbDenied(denied.roamId);
                return;
            }
            if (!mainRoot.awaitingUsbAccess || !decoderHost.localDeviceReady)
                return;
            mainRoot.awaitingUsbAccess = false;
            var roam = mainRoot.pendingStartRoam;
            mainRoot.pendingStartRoam = null;
            var sys = mainRoot.pendingStart;
            var row = mainRoot.pendingStartRow;
            var scan = mainRoot.pendingScanList;
            var options = {
                remember: mainRoot.pendingStartRemember,
                input: mainRoot.pendingStartInput
            };
            var companionUids = mainRoot.pendingStartCompanions;
            mainRoot.pendingStartCompanions = [];
            var hold = mainRoot.pendingStartHold;
            mainRoot.pendingStartHold = "";
            mainRoot.pendingStart = null;
            mainRoot.pendingStartRow = -1;
            mainRoot.pendingStartRemember = true;
            // Issue #580: a backup flow holds the screen, and a restore replaces
            // the setup this start would run on. The grant ends the wait and
            // starts nothing.
            if (backup.flowActive) {
                if (sys && sys.signalSearch)
                    mainRoot.abandonSignalSearchStart();
                if (roam)
                    siteRoaming.cancel("restore");
                return;
            }
            // A start Home left waiting is no search: Signal search opened
            // meanwhile closes, so its screen does not take that session for one.
            if (sys && !sys.signalSearch && mainRoot.signalSearchOpen) {
                mainRoot.abandonSignalSearchStart();
                mainRoot.signalSearchOpen = false;
            }
            if (sys && scan) {
                // Issue #697: the lists as they are saved now, by uid; one
                // removed during the permission dialog is not started from its
                // old map.
                mainRoot.startScanByUid(sys.uid || "", companionUids, hold);
            } else if (sys && row >= 0 && roam) {
                // #786: a roam's start resumes through the roam's own checks.
                mainRoot.startRoam(roam.roamId);
            } else if (sys && row >= 0) {
                // B6: a saved system the same way, through its start gate: one
                // removed, avoided, moved to another row or given another
                // receiver during the dialog starts as it is saved now, or is
                // refused.
                mainRoot.startSavedByUid(sys.uid || "");
            } else if (sys) {
                mainRoot.startWithMap(sys, row, scan, options);
            }
        }
    }

    onMonitorModeChanged: {
        // Pushed session screens must close with the session rather than showing
        // stale content when the next one starts.
        if (!monitorMode) {
            // It was about the session that has ended.
            mainRoot.saveNotice = "";
            // Where the exploring got to, so the next one resumes there rather
            // than back at the start frequency.
            // An Explore-here session went where a detection was, which is not
            // where the user's own exploring got to.
            if (mainRoot.exploring && mainRoot.exploreRemembered && mainRoot.lastExploreFreqMhz.length > 0
                    && prefs.moveExplore(mainRoot.exploreSavedFreqMhz, mainRoot.lastExploreFreqMhz))
                mainRoot.exploreSavedFreqMhz = mainRoot.lastExploreFreqMhz;
            mainRoot.exploring = false;
            mainRoot.exploreRemembered = true;
            mainRoot.forgetOperatorHold();
            mainRoot.spectrumOpen = false;
            mainRoot.talkgroupsOpen = false;
            sessionRadio.visible = false;
            sessionMenu.visible = false;
            listenMenu.visible = false;
            if (mainRoot.sessionDestination.length > 0) {
                if (mainRoot.failureText.length > 0 && mainRoot.failureText !== mainRoot.dismissedFailure)
                    mainRoot.revealFailure();
                // Activity is the session's own: it has no tab to stay on.
                else if (mainRoot.sessionDestination !== "activity")
                    mainRoot.currentTab = mainRoot.sessionDestination === "history" ? 1 : 2;
                sessionToolsLayer.leave();
            }
            // Row indices shift when a system is removed, and Home is reachable
            // again from here; a row remembered past its session would name a
            // different system by the time anything read it.
            mainRoot.sessionRow = -1;
        }
        if (monitorMode) {
            // The frequency field usually still holds focus; the keyboard would
            // cover the session that just appeared.
            InputMethod.hide();
            // The recent-calls pane and the heard talkgroups show the running
            // session's calls. A start has set this already. A UI reattaching to
            // a session it did not start (the service survived an Activity
            // restart) takes the session the history kept, so it sees the calls
            // its predecessor logged in that session, not the whole persisted log.
            monitorView.historySession = callHistory.session;
            talkgroups.historySession = callHistory.session;
        }
    }

    // Closing the window finishes the Android Activity, and Qt then terminates the
    // process — taking the service that owns the engine with it. Background instead
    // when the host can; and when background listening is off, stop first so the
    // radio does not keep playing from a window the user just dismissed.
    onClosing: function (close) {
        // A desktop: the window is the app. Whatever is open closes with it, and the host ends the session first.
        if (decoderHost.closeQuits === true) {
            dropPendingStarts("close");
            close.accepted = !decoderHost.quitApp();
            return;
        }
        // A handoff under way finishes even if the window goes to the background.
        if (!leavingSearch)
            cancelPendingRestart("window");
        if (Navigation.back(mainRoot)) {
            close.accepted = false;
            return;
        }
        if (!prefs.backgroundListening && mainRoot.sessionActive())
            decoderHost.stop();
        close.accepted = !decoderHost.moveToBackground();
    }

    function startSystem(row) {
        mainRoot.startSavedByUid(savedSystems.get(row).uid || "");
    }
    /**
     * Start saved system @p uid as it is saved now. The one gate every saved
     * start passes through (card, site chooser, auto-start, Retry, a pin, a
     * USB grant, a GPS roam), so a removed or avoided site is refused alike
     * from each. @p roam ({roamId, expectedStopGeneration,
     * expectedForegroundEpoch}) is the GPS roam the start belongs to (#786),
     * absent for any other.
     */
    // Issue #940: @p capture is the capture "Start and record I/Q" reserved
    // for this start only ({id, path, maxMb}), or null.
    function startSavedByUid(uid, roam, capture) {
        // Refused before cancelling, as restartSite() is: a USB attachment
        // while a handoff stops must not drop it.
        if (decoderHost.sessionState !== 0 && decoderHost.sessionState !== 4) {
            iqRecorder.noteStart(capture || null, {ok: false, errorText: qsTr("The session was still running, so the capture did not start.")});
            return;
        }
        var row = savedSystems.rowForUid(uid);
        var refusal = savedStartRefusal(uid);
        if (refusal.length) {
            if (roam)
                siteRoaming.noteStartResult(roam.roamId, {
                    ok: false,
                    started: false
                });
            iqRecorder.noteStart(capture || null, {ok: false, errorText: refusal});
            // The refused system is the attempt Home's failure card names:
            // Retry asks again, and Edit opens that system, or (A-B5) for a
            // site the site list, where its avoid is cleared.
            var refused = row < 0 ? null : savedSystems.get(row);
            mainRoot.refuseStart(refusal, refused ? {
                kind: "saved",
                uid: uid,
                input: refused,
                category: refused.avoidSite && savedSystems.siblingRows(row).length > 0 ? "sites" : "item"
            } : null);
            return;
        }
        cancelPendingRestart(roam ? "roamStart" : "start");
        mainRoot.startWithMap(savedSystems.get(row), row, false, roam ? {
            roam: roam
        } : capture ? {
            capture: capture
        } : undefined);
    }
    /**
     * Start the entry @p id of the user's config file (ConfigEntriesModel), as
     * the file says: no setting, receiver or folder of the window's has a part
     * in it, and it is not remembered as the last one that was started.
     */
    function startConfigEntry(id) {
        if (decoderHost.sessionState !== 0 && decoderHost.sessionState !== 4)
            return;
        mainRoot.dropPendingStarts("start");
        var entry = configEntries.entry(id);
        var source = {config: true, name: entry.name || "", detail: entry.detail || ""};
        attemptedSource = {kind: "config", uid: id, companions: [], remember: true, category: "", overridden: false, input: source, system: source};
        completionMessage = "";
        dismissedFailure = "";
        mainRoot.startError = "";
        if (decoderHost.sessionState === 4)
            decoderHost.stop();
        callHistory.holdCaptureForStart();
        uiController.flushHistory();
        // As startWithMap(): the Monitor takes its calls once they are this session's.
        mainRoot.sessionStarting = true;
        try {
            startConfigSession(id, entry, source);
        } finally {
            mainRoot.sessionStarting = false;
        }
    }
    function startConfigSession(id, entry, source) {
        if (!configEntries.start(id, decoderHost)) {
            callHistory.releaseCaptureHold();
            configEntries.refresh();
            if (decoderHost.failureText.length === 0)
                mainRoot.startError = entry.name ? qsTr("“%1” could not be started.").arg(entry.name) : qsTr("This source was removed. Choose another source.");
            return;
        }
        mainRoot.sessionReceiver = ({});
        mainRoot.sessionSystem = source;
        mainRoot.sessionTuning = ({});
        mainRoot.sessionScanList = false;
        mainRoot.sessionStartKind = "config";
        mainRoot.sessionAdopted = false;
        mainRoot.sessionSerial += 1;
        mainRoot.sessionStartUid = "";
        mainRoot.sessionStartCompanions = [];
        mainRoot.sessionCompanions = [];
        mainRoot.forgetOperatorHold();
        mainRoot.captureSessionTargets();
        mainRoot.scanWarnings = "";
        siteRoaming.noteSessionStart("config", "", 0);
        mainRoot.awaitingSessionInitialized = false;
        mainRoot.sessionReachedRunning = decoderHost.sessionState === 2;
        mainRoot.sessionRow = -1;
        mainRoot.exploring = false;
        mainRoot.exploreRemembered = true;
        mainRoot.lastExploreFreqMhz = "";
        uiController.flushHistoryBeforeStart();
        callHistory.beginSessionWithOwners(source.name, "", "", ({}));
        monitorView.historySession = callHistory.session;
        talkgroups.historySession = callHistory.session;
    }
    // Home's site chooser for the system at @a row, as its card's sites button
    // opens it.
    function openSiteChooser(row) {
        mainRoot.cancelPendingRestart("sites");
        siteChooser.openFor(row);
    }
    /**
     * Issue #801: what a pinned shortcut does, resolved at the tap, never from
     * a row kept since. A system plays its one playable site, else opens its
     * site chooser, as its card does; a site starts; a scan list starts alone
     * (D6), and a draft is refused before any start is tried; Signal search
     * opens; Explore starts, or asks where to start when nothing is set up.
     */
    function startPin(kind, uid) {
        if (decoderHost.transitioning)
            return;
        if (kind === "system")
            mainRoot.startSystemPin(uid);
        else if (kind === "site")
            mainRoot.startSavedByUid(uid);
        else if (kind === "scan")
            mainRoot.startScanByUid(uid, [], "");
        else if (kind === "search")
            mainRoot.openSignalSearch();
        else if (kind === "explore" && mainRoot.exploreReady)
            mainRoot.startExploring();
        else if (kind === "explore")
            mainRoot.openExploreSetup();
    }
    function startSystemPin(uid) {
        var row = savedSystems.rowForUid(uid);
        var siblings = row >= 0 ? savedSystems.siblingRows(row) : [];
        if (siblings.length === 0) {
            mainRoot.startSavedByUid(uid);
            return;
        }
        var playable = siblings.filter(function (sibling) {
            return !savedSystems.get(sibling).avoidSite;
        });
        if (playable.length === 1)
            mainRoot.startSavedByUid(savedSystems.get(playable[0]).uid);
        else
            mainRoot.openSiteChooser(row);
    }

    // The name each entry of @a list goes by, by uid: as scanTargetLabel() names
    // the target on air. A list from a targets file uses that file's own ids.
    function channelNamesOf(list) {
        var names = {};
        if (!list || !list.entries || list.targetSource === "csv")
            return names;
        for (var i = 0; i < list.entries.length; ++i) {
            var entry = list.entries[i];
            if (!entry || !entry.uid)
                continue;
            if (entry.kind === "system")
                names[entry.uid] = savedSystems.getByUid(entry.systemUid).name || qsTr("Saved system");
            else
                names[entry.uid] = entry.name || (entry.freqMhz ? entry.freqMhz + " MHz" : qsTr("Frequency"));
        }
        return names;
    }
    // The names of every entry of @a lists, merged (issue #697: a session
    // scans several). A target id names one target, however many of the
    // session's lists hold it.
    function channelNamesOfLists(lists) {
        var names = {};
        for (var list of lists) {
            var listNames = mainRoot.channelNamesOf(list);
            for (var uid in listNames)
                names[uid] = listNames[uid];
        }
        return names;
    }
    // History names a call heard under any scan list, not only the running
    // session's: every saved list's targets, then the session's own (a list
    // edited since it started keeps its names until it is started again).
    function historyChannelNames() {
        var names = {};
        for (var i = 0; i < scanLists.count; ++i) {
            var listNames = mainRoot.channelNamesOf(scanLists.get(i));
            for (var uid in listNames)
                names[uid] = listNames[uid];
        }
        var sessionNames = mainRoot.scanChannelNames;
        for (var id in sessionNames)
            names[id] = sessionNames[id];
        return names;
    }
    function publishChannelNames() {
        callHistory.setChannelNames(mainRoot.historyChannelNames());
        metrics.setChannelNames(mainRoot.scanChannelNames);
    }

    // The scan header's name for the target on air (issue #782): the target CSV's `label`, which the generated lists fill
    // with the entry's name, else what is known of the entry here, never its internal UID.
    function scanTargetLabel() {
        if (metrics.scanTargetLabel)
            return metrics.scanTargetLabel;
        // The session's own map while the operator holds the tuner, not the
        // Explore one standing in for it.
        var list = mainRoot.operatorHolds ? mainRoot.pausedScanSystem : mainRoot.sessionSystem;
        if (!list || !list.entries)
            list = prefs.lastStartedKind === "scan" ? scanLists.getByUid(prefs.lastStartedUid) : null;
        // Issue #697: the target is one of the list on air's, which can be
        // any of the session's.
        var lists = mainRoot.sessionLists.length > 1 ? mainRoot.sessionLists : [list];
        var onAir = lists.length === 1 ? lists[0] : lists[metrics.scanActiveList - 1];
        if (onAir && onAir.targetSource === "csv")
            return metrics.scanTargetId || qsTr("Target %1").arg(metrics.scanTargetOrdinal);
        return mainRoot.channelNamesOfLists(lists)[metrics.scanTargetId] || qsTr("Target %1").arg(metrics.scanTargetOrdinal);
    }

    function startScanList(row) {
        mainRoot.startScanBundle(row, []);
    }
    // The list @a uid names, as it is saved now, with @a companionUids and
    // @a holdTarget as startScanBundle() takes them. One removed is refused,
    // and so is a draft, before any start is tried: Retry asks again and Edit
    // source opens it, so it can be saved and started.
    function startScanByUid(uid, companionUids, holdTarget) {
        // The saved gate's transition guard, before refuseStart() can drop
        // anything waiting.
        if (decoderHost.sessionState !== 0 && decoderHost.sessionState !== 4)
            return;
        var row = scanLists.rowForUid(uid);
        if (row < 0) {
            mainRoot.refuseStart(sessionArgs.changedLists() || qsTr("This source was removed. Choose another source."), null);
            return;
        }
        var list = scanLists.get(row);
        if (list.isDraft) {
            mainRoot.refuseStart(sessionArgs.changedLists() || scanListStarter.draftRefusal, {
                kind: "scan",
                uid: uid,
                companions: companionUids,
                input: list
            });
            return;
        }
        mainRoot.startScanBundle(row, companionUids, holdTarget);
    }
    // Issue #697: the list at @a row and the lists @a companionUids name, in
    // that order, as one session on the first list's receiver, each as it is
    // saved now. A companion removed since is left out; the rest still start.
    // Issue #644: @a holdTarget, when given, is the list's target the scan
    // starts held on, for this start only.
    function startScanBundle(row, companionUids, holdTarget) {
        cancelPendingRestart("start");
        var list = scanLists.get(row);
        if (!list || !list.uid)
            return;
        mainRoot.startWithMap(list, row, true, {
            companions: mainRoot.scanListsByUid(companionUids),
            holdTarget: holdTarget || ""
        });
    }

    // Issue #901 r3 M1: true while startWithMap() runs. The host's start
    // shows the Monitor before the start has told monitorView which session
    // to show (beginSessionOn(), at its end), so the Monitor's list waits for
    // it (MonitorScreen.callsPending) instead of building the previous
    // session's rows and destroying them.
    property bool sessionStarting: false

    /**
     * Start a session from a system map.
     *
     * @a row is the saved-systems row it came from, or -1 when it came from
     * nowhere — an explore session is an ordinary session over a map that was
     * never saved, so everything here except the row bookkeeping is shared. The
     * alternative, a second start path, would have to re-implement the USB
     * permission dance below, and would get it wrong on exactly the install
     * where it matters: a fresh one.
     *
     * @a options.remember (default true) is whether an explore session may
     * become where Explore resumes; it is kept through a USB-access wait.
     *
     * @a options.holdTarget (issue #644) is the target a scan starts held on.
     * It goes to this start only: through a USB-access wait to the grant, and
     * never into the attempt Retry repeats or anything saved, so a failed or
     * later start of the list scans it as ever.
     *
     * @a options.roam ({roamId, expectedStopGeneration,
     * expectedForegroundEpoch}, #786) makes it a GPS roam's start: it carries
     * the expectations to the host, through a USB-access wait too, and tells
     * siteRoaming what came of it. A start a user stop or leaving the
     * foreground superseded shows nothing: siteRoaming says what follows.
     *
     * Issue #924: the start runs on the app receiver while one is set
     * (sessionArgs.withAppReceiver()), and is refused before any USB request
     * when that receiver cannot run it (startRefusal()). @a options.input is
     * the attempt @a sys was made from (an Explore here's detection, before
     * the attached receiver was chosen for it), what Retry and Edit source
     * take up; @a sys itself when not given.
     */
    function startWithMap(sys, row, scan, options) {
        var was = mainRoot.sessionStarting;
        mainRoot.sessionStarting = true;
        // First of all: what it is made from is in the library like that, and stays. No check below reads a file or
        // decides anything by a record that another program has changed.
        var begun = sessionArgs.beginStart(sys || ({}), scan ? "scan" : row >= 0 ? "saved" : "", options && options.companions ? options.companions : [], decoderHost);
        try {
            // Nothing starts on settings that nobody could read yet.
            if (prefs.settingsProblem)
                prefs.readSettings();
            startSession(sys, row, scan, options, begun);
        } finally {
            if (begun.began)
                sessionArgs.endStart();
            mainRoot.sessionStarting = was;
        }
    }
    /**
     * Issue #924 (design 6): why the start of @p map is refused before any
     * USB request, as {error, errorText, bandwidthChoices, category, uid}
     * (for a scan, error is the sentence itself), or null. A saved system,
     * Explore or a search: the app receiver's refusals (a damaged choice, an
     * option its replaced start cannot carry) and what the receiver it runs
     * on cannot do (a serial or server it cannot name, the frequency, AM,
     * TETRA). A scan: each of its lists' own checks, on the receiver it runs
     * on (an Airspy's tuning range over every target among them); uid names
     * the list refused, which Edit source opens.
     *
     * Issue #1044: then the whole build of its arguments, in memory, as the
     * start of @p kind ("saved" adds the system's DMR channels file) will
     * build them, with the decoder's own check of their structure: nothing
     * the build refuses asks for a receiver or stops a session. A scan's
     * @p holdTarget is checked as the hold its start carries. A structural
     * refusal also gives field and shortText (its sentence without the
     * card's instruction).
     */
    function startRefusal(map, scan, companions, holdTarget, kind) {
        if (!scan) {
            var refused = sessionArgs.preflightError(map);
            if (refused.code)
                return {error: refused.code, errorText: refused.message, bandwidthChoices: refused.bandwidthChoices,
                        category: refused.category || "item", uid: map.uid || ""};
            var built = sessionArgs.build(map, kind || "");
            return built.ok ? null : {error: built.error, errorText: built.errorText, bandwidthChoices: built.bandwidthChoices,
                                      profileError: built.profileError, shortText: built.shortText || "",
                                      field: built.field || "", code: built.code || "", detail: built.detail || "",
                                      category: built.category || "item", uid: map.uid || ""};
        }
        // Gate r1 F8: the lists as the one session they start, on its
        // receiver: what only the bundle shows (a companion that cannot join,
        // a bandwidth they cannot share) is refused here too, naming the list.
        if (typeof scanListStarter.preflightBundle === "function") {
            var bundle = scanListStarter.preflightBundle(map.uid || "", companions.map(function (list) {
                return list.uid || "";
            }), holdTarget || "");
            return bundle && bundle.message ? {error: bundle.message, category: bundle.category || "item",
                                               shortText: bundle.shortText || "", code: bundle.code || "",
                                               field: bundle.field || "", detail: bundle.detail || "",
                                               uid: bundle.uid || map.uid || ""} : null;
        }
        for (var list of [map].concat(companions)) {
            var verdict = scanListStarter.validate(list);
            if (!verdict.ok)
                return {error: verdict.error, category: verdict.category || "item", shortText: verdict.shortText || "",
                        code: verdict.code || "", field: verdict.field || "", detail: verdict.detail || "",
                        uid: list.uid || ""};
        }
        return null;
    }
    // Issue #924: the start errors whose own sentence says what to change.
    readonly property var receiverErrors: ["source", "endpoint", "airspy-serial", "airspy-settings", "receiver-damaged",
                                           "receiver-option", "receiver-args", "airspy-frequency"]
    /**
     * The sentence for a refused start of system @p name, from the verdict
     * @p built ({error, errorText, bandwidthChoices}) the build or the
     * preflight gave: the rejected field, never a prohibited argument or a
     * key.
     */
    function startErrorText(built, name) {
        if (built.error === "frequency")
            return qsTr("“%1” has no valid frequency. Edit the source to correct it.").arg(name);
        if (built.error === "ppm")
            return qsTr("“%1” has an invalid PPM correction. Edit the source to correct it.").arg(name);
        if (built.error === "hangtime")
            return qsTr("Enter hang time in seconds from 0 to 30.");
        // A decryption profile that cannot be used says why itself: the fix
        // is in the profile, not in the source.
        if (built.error === "encryption" && built.profileError)
            return Util.fill(qsTr("“%1” cannot start: %2"), [name, built.profileError]);
        if (built.error === "encryption")
            return qsTr("“%1” has an invalid decryption configuration. Edit the source to correct it.").arg(name);
        if (built.error === "unsafe-option")
            return qsTr("The session contains a prohibited extra option or grouped short options. Remove prohibited options and write each short option separately.");
        if (built.error === "am-needs-radio")
            return qsTr("“%1” decodes AM, which needs a radio source: network and file audio arrives already demodulated. Edit the source to correct it.").arg(name);
        if (["call-recording-option", "call-recording-static-wav", "fixed-stream-input", "extra-incomplete", "rtl-serial",
             "stop-generation", "extra-structure", "iq-capture-option", "iq-capture-file",
             "iq-capture-request", "iq-capture-space", "iq-capture-route", "window-option", "library"].indexOf(built.error) >= 0 || mainRoot.receiverErrors.indexOf(built.error) >= 0)
            return built.errorText;
        if (built.error === "recording-missing")
            return qsTr("The recording for “%1” is missing. Edit the system and choose its recording again.").arg(name);
        if (built.error === "tetra-needs-iq")
            return qsTr("“%1” decodes TETRA, which needs a radio source or a symbol capture (.bin): network audio and audio files arrive already demodulated. Edit the source to correct it.").arg(name);
        // Every radio decodes TETRA only at 72 kHz, which App default runs at.
        if (built.error === "tetra-rate")
            return qsTr("“%1” decodes TETRA, which needs a bandwidth of 72 kHz. Set the source's bandwidth to 72 kHz, or choose App default.").arg(name);
        if (built.error === "am-bandwidth")
            return Util.fill(qsTr("“%1” decodes AM, whose 6 kHz channel needs a DSP bandwidth of 8 kHz or more. Set the source's bandwidth, or the default bandwidth in Settings, to %2 kHz."), [name, built.bandwidthChoices]);
        return qsTr("The session options are invalid. Review them before starting.");
    }
    // A start that the host did not take, or not now. One with nothing to publish over a run on screen (starting or
    // running) leaves that run as it was: its source, @p previous, stays the one a failure names and Retry starts, and no
    // card is put over it.
    function startNotTaken(previous, name) {
        if (decoderHost.failureText.length > 0)
            return;
        if (decoderHost.sessionState === 1 || decoderHost.sessionState === 2)
            attemptedSource = previous;
        else
            mainRoot.startError = qsTr("“%1” could not be started.").arg(name);
    }
    // startWithMap()'s body. @p begun: what sessionArgs.beginStart() said.
    function startSession(map, row, scan, options, begun) {
        var roam = !scan && options && options.roam ? options.roam : null;
        // Issue #940: "Start and record I/Q"'s capture, on this saved start's request only.
        var capture = !scan && !roam && row >= 0 && options && options.capture ? options.capture : null;
        cancelPendingRestart(roam ? "roamStart" : "start");
        mainRoot.awaitingSessionInitialized = false;
        mainRoot.sessionReachedRunning = false;
        if (!map) {
            if (roam)
                siteRoaming.noteStartResult(roam.roamId, {
                    ok: false,
                    started: false
                });
            siteRoaming.forgetSiteChoice();
            return;
        }
        var remember = !options || options.remember !== false;
        // Issue #697: the other lists a scan starts with, in list order.
        var companions = scan && options && options.companions ? options.companions : [];
        var companionUids = companions.map(function (list) {
            return list.uid;
        });
        var holdTarget = scan && options && options.holdTarget ? String(options.holdTarget) : "";
        // Issue #924: the map on the receiver it runs on, which the failure
        // card, the USB gate and the host's start all read; the map as given
        // is what the attempt keeps for Retry, a wait for its grant, and the
        // session for what it saves.
        var sys = sessionArgs.withAppReceiver(map);
        var previousSource = attemptedSource;
        attemptedSource = mainRoot.attemptOf({
            kind: scan ? "scan" : row < 0 ? "explore" : "saved",
            uid: map.uid || "",
            companions: companionUids,
            input: Object.assign({}, options && options.input ? options.input : map),
            system: Object.assign({}, sys),
            remember: remember
        });
        completionMessage = "";
        if (begun.busy) {
            if (roam)
                siteRoaming.noteStartResult(roam.roamId, {ok: true, started: false});
            iqRecorder.noteStart(capture, {ok: true, started: false});
            siteRoaming.forgetSiteChoice();
            mainRoot.startNotTaken(previousSource, sys.name);
            return;
        }
        var refusal = begun.error ? begun : mainRoot.startRefusal(map, scan, companions, holdTarget, row >= 0 ? "saved" : "");
        if (refusal) {
            if (roam)
                siteRoaming.noteStartResult(roam.roamId, {
                    ok: false,
                    started: false
                });
            if (sys.signalSearch)
                mainRoot.abandonSignalSearchStart();
            var refusedText = scan ? refusal.error : mainRoot.startErrorText(refusal, map.name);
            iqRecorder.noteStart(capture, {ok: false, errorText: refusedText});
            mainRoot.refuseStart(refusedText, Object.assign({}, attemptedSource, {
                category: refusal.category,
                repairUid: refusal.uid,
                shortText: refusal.shortText || "",
                shortFor: refusedText
            }));
            return;
        }
        // Issue #924 (R22): the receiver the app built for the start, the
        // resolved map's, is what the gate waits and asks for and what the
        // failure card names (attemptedSource.system). Arguments that choose
        // another input are the decoder's to judge, as on main.
        var wantedKind = String(sys.sourceType || "");
        var wantedSerial = mainRoot.wantedDeviceSerial(sys);
        // A saved serial no spec can carry (an import or a restored backup
        // never passed the editor) asks for no device: the start below
        // refuses it with the reason, rather than wait on a dongle that the
        // session could never open (usbAccessNeeded()).
        var waits = mainRoot.usbAccessNeeded(sys);
        // Issue #940: a start that records never waits on USB access; one
        // that would (the access went since the action was offered) is
        // refused, its folder let go.
        if (waits && capture) {
            iqRecorder.noteStart(capture, {ok: false, errorText: mainRoot.captureAccessText});
            mainRoot.refuseStart(mainRoot.captureAccessText, attemptedSource);
            return;
        }
        if (waits) {
            // Not a silent return: the platform's status line is the only thing
            // that can say why ("USB permission denied", "No RTL-SDR attached"),
            // and it keeps updating as the permission dialog resolves. When the
            // grant lands, the Connections above resumes this start.
            mainRoot.dismissedFailure = "";
            mainRoot.startError = "";
            mainRoot.awaitingUsbAccess = true;
            mainRoot.pendingStart = map;
            mainRoot.pendingStartInput = options && options.input ? options.input : null;
            mainRoot.pendingStartSource = wantedKind;
            mainRoot.pendingStartReceiver = mainRoot.receiverIdentity(sys);
            mainRoot.pendingStartRow = row;
            mainRoot.pendingScanList = !!scan;
            mainRoot.pendingStartCompanions = companionUids;
            mainRoot.pendingStartRemember = remember;
            mainRoot.pendingStartHold = holdTarget;
            mainRoot.pendingStartRoam = roam;
            if (roam)
                siteRoaming.noteWaitingForUsb(roam.roamId);
            decoderHost.requestLocalDeviceAccessForSource(wantedKind, wantedSerial);
            return;
        }
        mainRoot.dismissedFailure = "";
        mainRoot.startError = "";
        mainRoot.awaitingUsbAccess = false;
        mainRoot.pendingStart = null;
        mainRoot.pendingStartRow = -1;
        mainRoot.pendingStartCompanions = [];
        mainRoot.pendingStartRemember = true;
        mainRoot.pendingStartHold = "";
        mainRoot.pendingStartRoam = null;
        // Issue #903: before the host is asked, History reads the old run's
        // last commits, binding its ring to the session ending, and holds its
        // background capture until the new session begins (or the start gives
        // up), so no read binds the starting run's ring to the old session.
        callHistory.holdCaptureForStart();
        uiController.flushHistory();
        // What the start is, said here and not read off the map: an edited Explore start can carry a saved
        // system's uid, and must not record into that system's call recordings.
        // Issue #940: the capture is this one start's argument, never state a later start could find.
        var built = scan ? scanListStarter.startLists([sys].concat(companions), decoderHost, holdTarget)
            : roam ? sessionArgs.start(sys, decoderHost, "saved", roam.expectedStopGeneration,
                                       roam.expectedForegroundEpoch)
            : capture ? sessionArgs.startRecording(sys, decoderHost, capture.path, capture.maxMb)
            : sessionArgs.start(sys, decoderHost, row >= 0 ? "saved" : sys.signalSearch ? "search" : "explore");
        if (roam)
            siteRoaming.noteStartResult(roam.roamId, built);
        if (!built.ok || !built.started)
            iqRecorder.noteStart(capture, built);
        // A start that does not happen carries no site choice to a later one.
        if (!built.ok || !built.started) {
            siteRoaming.forgetSiteChoice();
            // No session begins: History's capture goes on as before.
            callHistory.releaseCaptureHold();
        }
        if (!built.ok) {
            // Match the rejected field without exposing a prohibited argument or a key.
            mainRoot.startError = scan ? built.error : mainRoot.startErrorText(built, sys.name);
            // Issue #924: who mends it (failureRepair()), and for a scan the
            // list its result names (gate r3 H5: a companion refused at start).
            attemptedSource = Object.assign({}, attemptedSource, {
                category: built.category || "item",
                repairUid: scan && built.uid ? String(built.uid) : attemptedSource.repairUid,
                shortText: built.shortText || "",
                shortFor: mainRoot.startError
            });
            return;
        }
        // Side effects only after the host accepts: a refused start must not
        // stamp lastHeard, re-attribute history rows, or hide the previous
        // session's calls from the monitor pane.
        if (!(built.started)) {
            // #786: superseded by the user's own stop, or by leaving the
            // foreground, after the roam last read them: nothing failed.
            if (built.superseded === true) {
                attemptedSource = previousSource;
                return;
            }
            mainRoot.startNotTaken(previousSource, sys.name);
            return;
        }
        mainRoot.exploring = (row < 0) && !sys.signalSearch;
        // Issue #924: the session's map is the one given, on the receiver
        // its argv named; a talkgroup list it saves is attached by the
        // tuning stored with it, whatever receiver it ran on.
        mainRoot.noteSessionReceiver(sys);
        mainRoot.sessionSystem = mainRoot.withSessionReceiver(map);
        mainRoot.sessionTuning = talkgroupSave.tuningOf(map);
        mainRoot.sessionScanList = !!scan;
        var startExploring = !scan && (row < 0) && !sys.signalSearch;
        mainRoot.sessionStartKind = scan ? "scan" : startExploring ? "explore" : "saved";
        // Issue #940: a new accepted session, then what its capture (if any) does.
        mainRoot.sessionAdopted = false;
        mainRoot.sessionSerial += 1;
        iqRecorder.noteStart(capture, built);
        mainRoot.sessionStartUid = startExploring ? "" : sys.uid || "";
        mainRoot.sessionStartCompanions = companionUids;
        mainRoot.sessionCompanions = companions;
        prefs.acceptedStartCompanions = companionUids;
        prefs.acceptedStartKind = mainRoot.sessionStartKind;
        prefs.acceptedStartUid = mainRoot.sessionStartUid;
        mainRoot.forgetOperatorHold();
        mainRoot.captureSessionTargets();
        prefs.acceptedStartTargets = mainRoot.sessionTargets;
        mainRoot.scanWarnings = scan ? built.warnings.join("\n") : "";
        mainRoot.saveNotice = map.unsaved || "";
        mainRoot.exploreSaveRefused = startExploring && mainRoot.saveNotice.length > 0;
        mainRoot.exploreSavedFreqMhz = startExploring ? map.freqMhz : prefs.exploreFreqMhz;
        // #786: a new session, a roam's own or any other (which ends a roam under way).
        siteRoaming.noteSessionStart(mainRoot.sessionStartKind, mainRoot.sessionStartUid, roam ? roam.roamId : 0);
        mainRoot.awaitingSessionInitialized = true;
        mainRoot.sessionReachedRunning = decoderHost.sessionState === 2;
        if (mainRoot.sessionReachedRunning && !decoderHost.signalsSessionInitialized)
            mainRoot.recordSessionInitialized();
        mainRoot.sessionRow = scan ? -1 : row;
        // The session's intent, decided here and nowhere else: a system someone
        // saved is a thing to listen to, and the spectrum watches it. Only a
        // session with no saved system behind it is free to wander.
        mainRoot.exploring = !scan && (row < 0) && !sys.signalSearch;
        mainRoot.exploreRemembered = remember && !mainRoot.exploreSaveRefused;
        // Belongs to the session that just ended. Carried into this one it would be
        // written back to prefs on stop as if it were where this exploring got to —
        // a frequency from two sessions ago, on a session that may never have moved.
        mainRoot.lastExploreFreqMhz = "";
        // The previous session may have committed calls since the last 250 ms
        // tick; ingest them under its own label before the label changes hands,
        // or its tail calls read as the new system's.
        uiController.flushHistoryBeforeStart();
        // A new decode session on this system, begun after its predecessor's tail is
        // logged above, in one call: the history's background capture never runs on
        // a label, system or session only partly changed.
        // The monitor's recent-calls pane and the heard talkgroups show this session,
        // not the whole log. They select the rows the history logs in it, not rows
        // stamped after a clock reading: a replay's calls carry the capture's time,
        // and the decode clock may not have moved to it yet.
        // Issue #903: with who owns the verified talkgroups it hears: the saved
        // system a saved-system start runs, or each scan target's own;
        // Explore and Signal search own none.
        callHistory.beginSessionWithOwners(sys.name, (!scan && sys.uid) ? sys.uid : "",
                                           (!scan && row >= 0) ? (sys.uid || "") : "",
                                           scan ? mainRoot.sessionTargetOwners() : ({}));
        monitorView.historySession = callHistory.session;
        talkgroups.historySession = callHistory.session;
    }

    /**
     * Push the RadioReference import screen.
     *
     * @a fromWizard records where it was opened from, which is what decides
     * whether the finished import fills in an open wizard or opens a fresh one.
     */
    function openRadioReference(fromWizard) {
        cancelPendingRestart("navigate");
        mainRoot.radioReferenceFromWizard = fromWizard;
        radioReferenceScreen.reset();
        // The wizard's Edit imports one site onto the system it edits.
        radioReferenceScreen.editing = fromWizard && wizard.editRow >= 0;
        mainRoot.radioReferenceOpen = true;
    }

    /**
     * Add sites (#962): what the import needs about the saved card of @a row,
     * read from its lead row (the first of its group), or null for a row in
     * no RadioReference site group or one whose lead does not trunk. The
     * talkgroup list new sites reuse is the first of the group's rows that has
     * one in the library; with none, the import generates one. The new sites
     * copy the lead's receiver (leadReceiver, its receiver identity), which
     * the save checks again with the lead, the group, its sites and the list.
     */
    function addSitesTarget(row) {
        var siblings = row >= 0 ? savedSystems.siblingRows(row) : [];
        if (siblings.length === 0)
            return null;
        var lead = savedSystems.get(siblings[0]);
        if (lead.trunking !== true || !(lead.rrSid > 0))
            return null;
        var reuse = null;
        var savedIds = [];
        for (var sibling of siblings) {
            var site = savedSystems.get(sibling);
            savedIds.push(site.rrSiteId);
            if (reuse === null && (site.groupCsvPath || "").length > 0 && importedFiles.rowFileReadable(site.groupCsvPath)
                && (!importedFiles.shared || importedFiles.pickNow(site.groupCsvPath).type === "group"))
                reuse = site;
        }
        return {
            leadUid: lead.uid,
            rrSid: lead.rrSid,
            groupKey: savedSystems.siteGroupKey(siblings[0]),
            leadReceiver: savedSystems.receiverIdentity(siblings[0]),
            leadReceiverLabel: savedSystems.receiverLabel(lead.uid),
            leadName: savedSystems.siteLabel(lead.uid),
            title: savedSystems.siteGroupTitle(siblings[0]),
            savedSiteIds: savedIds,
            reuseGroupPath: reuse ? reuse.groupCsvPath : "",
            // Shared files: that list as it is now, which the save asks for again.
            reuseGroupFile: reuse ? importedFiles.pickNow(reuse.groupCsvPath) : {},
            reuseName: reuse ? savedSystems.siteLabel(reuse.uid) : ""
        };
    }

    // Whether the card of @a row can take sites now: RadioReference built in,
    // a trunked site group, and no other RadioReference work under way.
    function canAddSites(row) {
        return radioReference.available && !mainRoot.wizardOpen && !rrPlaces.updating && !radioReference.busy && addSitesTarget(row) !== null;
    }

    /**
     * Open the import on the card of @a row to add sites to it (#962). Signed
     * out, the account screen opens instead, as for Update from RadioReference:
     * sign in, then Add sites again. Nothing here starts or retunes a session,
     * and a GPS roam on its way keeps going ("navigate").
     */
    function openAddSites(row) {
        if (!mainRoot.canAddSites(row))
            return;
        siteChooser.visible = false;
        if (!radioReference.credentialsReady) {
            mainRoot.radioReferenceAccountOpen = true;
            return;
        }
        var target = mainRoot.addSitesTarget(row);
        mainRoot.openRadioReference(false);
        radioReferenceScreen.openForAddSites(target);
    }

    // The card that @a target is about as it is now, or null when it is gone: by its lead, else by its group: a lead
    // removed meanwhile, or no longer in the group (an edit that ended its RadioReference link), leaves the card to its
    // other sites.
    function addSitesTargetNow(target) {
        var leadRow = savedSystems.rowForUid(target.leadUid);
        var row = leadRow >= 0 && savedSystems.siteGroupKey(leadRow) === target.groupKey ? leadRow : -1;
        for (var i = 0; row < 0 && i < savedSystems.count; i++) {
            if (savedSystems.siteGroupKey(i) === target.groupKey)
                row = i;
        }
        // With nothing left in the group, the lead's own group if it is in one (the card moved to another receiver).
        if (row < 0 && leadRow >= 0 && savedSystems.siteGroupKey(leadRow).length > 0)
            row = leadRow;
        return row >= 0 ? mainRoot.addSitesTarget(row) : null;
    }

    // Save the sites an Add sites import made (#962), or take its files back. Shared ones stay.
    function saveAddedSites(result) {
        var target = radioReferenceScreen.addTarget;
        var current = mainRoot.addSitesTargetNow(target);
        var added = null;
        // The card as the sites were chosen against: its lead and the receiver the new sites copy from it, its group,
        // its saved sites (one removed meanwhile is offered again on review) and the talkgroup list the new sites use,
        // still readable, and for shared files the very one.
        var unchanged = current !== null && current.leadUid === target.leadUid && current.leadReceiver === target.leadReceiver
            && current.groupKey === target.groupKey && current.reuseGroupPath === target.reuseGroupPath
            && current.savedSiteIds.slice().sort().join(",") === target.savedSiteIds.slice().sort().join(",")
            && (target.reuseGroupPath.length === 0 || importedFiles.arePicked({reuse: target.reuseGroupFile || {}}));
        // Shared files: what the import put in, not what somebody has put in its place since.
        var installed = importedFiles.arePicked(Object.assign({}, result.files || []));
        if (unchanged && installed)
            added = savedSystems.addSitesLike(target.leadUid, target.groupKey, target.leadReceiver, result.rows || []);
        if (added === null || added.ok !== true) {
            var message = added !== null ? added.message : current === null ? qsTr("That system is no longer saved, so no sites were added.") : !unchanged ? qsTr("The system changed while you were choosing sites. Review them again.") : importedFiles.changedText;
            if (importedFiles.shared) {
                // The other program can have taken one of them by now: what went in stays.
                if ((result.files || []).length > 0)
                    message += " " + qsTr("You can find the imported files in Imported files.");
            } else if (!radioReference.discardImport(result.adoptedPaths || [])) {
                message += " " + qsTr("Some imported files could not be removed; they are in Imports.");
            }
            // First the card as it is now: what can be pressed after that follows from it.
            radioReferenceScreen.retarget(mainRoot.addSitesTargetNow(target));
            radioReferenceScreen.showAddFailure(message);
            return;
        }
        mainRoot.radioReferenceOpen = false;
        InputMethod.hide();
        mainRoot.openSiteChooser(savedSystems.rowForUid(target.leadUid));
        // After openFor(), which clears the chooser's notice.
        siteChooser.notice = added.count === 1 ? qsTr("Added 1 site.") : qsTr("Added %1 sites.").arg(added.count);
    }

    /**
     * The receiver to start on, given the one remembered: Util.effectiveSource()
     * over what the host sees plugged in. Every Explore and Signal search entry
     * goes through here, so a remembered RTL dongle with only an Airspy attached
     * (or the reverse) starts on the Airspy everywhere, and rtl_tcp stays put.
     * Issue #924 (D4): not while an app receiver is set, which every one of
     * those starts runs on instead: the remembered one stays as it is.
     */
    function effectiveSource(remembered) {
        if (mainRoot.appReceiverSet)
            return remembered;
        return Util.effectiveSource(remembered, String(decoderHost.attachedDeviceSource || ""));
    }
    // Issue #924 (R4#8): the one decision Home's Explore card, its pin, their
    // spoken names and the start share: the receiver kind Explore starts on
    // and whether a tap starts it rather than asking. As saved, the radio
    // Explore remembers (on the receiver attached now), and a tap starts once
    // one is remembered. While an app receiver is set, the receiver's kind
    // (any radio for a damaged one, whose start is refused for it), and a tap
    // starts once a frequency is remembered: the receiver is already chosen.
    readonly property string exploreKind: {
        var remembered = prefs.exploreSourceType || "";
        if (!mainRoot.appReceiverSet)
            return mainRoot.radioKind(remembered) ? mainRoot.effectiveSource(remembered) : "";
        var kind = String(mainRoot.appReceiver.kind || "");
        return mainRoot.radioKind(kind) ? kind : mainRoot.radioKind(remembered) ? remembered : "usb";
    }
    readonly property bool exploreReady: mainRoot.exploreKind.length > 0
        && (!mainRoot.appReceiverSet || String(prefs.exploreFreqMhz || "").length > 0)

    // The Explore-here map an open Explore setup edits (Edit on its failure),
    // or null when the setup edits the remembered answer.
    property var exploreSetupBase: null
    // What the setup was opened on: its receiver counts while the one that is
    // set for all hides it in the form.
    property var exploreSetupAnswer: null
    /** How Explore is remembered. */
    function exploreAnswer() {
        return {sourceType: prefs.exploreSourceType, host: prefs.exploreHost, port: prefs.explorePort, freqMhz: prefs.exploreFreqMhz};
    }
    /**
     * Open Explore setup on the remembered answer, or on @p answer, an
     * attempt (attemptMap()), with the attached receiver resolved before its
     * baseline.
     */
    function openExploreSetup(answer) {
        mainRoot.exploreSetupBase = null;
        var shown = answer || mainRoot.exploreAnswer();
        mainRoot.exploreSetupAnswer = shown;
        exploreSetup.reset(mainRoot.effectiveSource(shown.sourceType), shown.host, shown.port, shown.freqMhz);
        mainRoot.exploreSetupOpen = true;
    }

    /**
     * Open Explore setup on an Explore-here @p system: its receiver, resolved
     * against the one attached now, and its frequency. Its start keeps the
     * rest of that map (mode, gain) and, like Explore here itself, leaves
     * the remembered Explore answer alone.
     */
    function openExploreSetupOn(system) {
        var base = mainRoot.onAttachedReceiver(system);
        exploreSetup.reset(base.sourceType, base.host, base.port, base.freqMhz);
        mainRoot.exploreSetupBase = base;
        mainRoot.exploreSetupOpen = true;
    }

    /** Start an explore session from the remembered source and frequency (exploreKind). */
    function startExploring() {
        cancelPendingRestart("start");
        if (!mainRoot.exploreReady) {
            // Nothing remembered to start from; ask instead of guessing.
            mainRoot.openExploreSetup();
            return;
        }
        var map = mainRoot.exploreSystem(mainRoot.exploreKind, prefs.exploreHost, prefs.explorePort, prefs.exploreFreqMhz);
        mainRoot.startWithMap(mainRoot.attemptMap(mainRoot.onOwnReceiver(map, mainRoot.exploreAnswer())), -1, false);
    }

    /**
     * Fill Signal search's receiver when Home opens it: the radio the last search
     * started on, else Explore's, else a USB dongle, then resolved against what
     * is attached. The endpoint comes with the answer it belongs to.
     */
    function seedSignalSearch() {
        var answer = mainRoot.searchAnswer();
        signalSearchScreen.seed(answer.sourceType, answer.host, answer.port);
    }
    function searchAnswer() {
        var fromSearch = prefs.searchSourceType.length > 0;
        var remembered = fromSearch ? prefs.searchSourceType : prefs.exploreSourceType;
        return {
            sourceType: mainRoot.effectiveSource(remembered) || "usb",
            host: (fromSearch ? prefs.searchHost : prefs.exploreHost) || "192.168.1.10",
            port: (fromSearch ? prefs.searchPort : prefs.explorePort) || 1234
        };
    }
    /** Open Signal search from Home: its button or a pin. The search starts from its own Start. */
    function openSignalSearch() {
        mainRoot.seedSignalSearch();
        mainRoot.signalSearchOpen = true;
    }

    /**
     * The system map an explore session runs on.
     *
     * Deliberately shaped like a saved system so the ordinary start path, the
     * monitor header and the args builder all work on it unchanged — but with no
     * decode flag, because exploring should hear whatever it lands on, and with
     * trunking off, because a trunker would take the tuner straight back.
     */
    function exploreSystem(source, host, port, freqMhz) {
        return {
            name: qsTr("Exploring"),
            sourceType: source,
            host: host,
            port: port,
            freqMhz: freqMhz,
            decodeFlag: "",
            trunking: false
        };
    }

    // ---- Safe area ----
    // From Android 15 (targetSdk 35+) the window is edge-to-edge: the status
    // bar and gesture-nav bar are transparent overlays on the window, whose
    // color paints the full bleed behind them. Every UI layer anchors to this
    // item rather than the window, which keeps content out from under the
    // bars. On desktop the margins are zero and this is the whole window.
    // Bound to the window's margins, not this item's own: positioning an item
    // by its own safe area is a binding loop.
    Item {
        id: safeArea

        objectName: "safeArea"
        focus: true
        Keys.onEscapePressed: mainRoot.requestBack()
        Keys.onBackPressed: mainRoot.requestBack()
        anchors.fill: parent
        anchors.topMargin: mainRoot.SafeArea.margins.top
        anchors.leftMargin: mainRoot.SafeArea.margins.left
        anchors.rightMargin: mainRoot.SafeArea.margins.right
        anchors.bottomMargin: mainRoot.SafeArea.margins.bottom
    }

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: mainRoot.SafeArea.margins.bottom
        color: nav.color
        visible: shell.visible
    }
    // ---- Tab shell ----
    Item {
        id: shell

        anchors.fill: safeArea
        opacity: (mainRoot.monitorMode || mainRoot.wizardOpen || mainRoot.exploreSetupOpen || mainRoot.signalSearchOpen || mainRoot.diagnosticsOpen || mainRoot.licensesOpen || mainRoot.callRecordingsOpen || mainRoot.capturesOpen || mainRoot.mapOpen || mainRoot.radioReferenceAccountOpen || mainRoot.importsOpen || mainRoot.radioReferenceOpen || mainRoot.scanListOpen || mainRoot.sessionDestination.length > 0 || !prefs.welcomeDone) ? 0.0 : 1.0
        visible: opacity > 0.0
        enabled: opacity > 0.9 && !siteChooser.visible

        HomeScreen {
            id: homeScreen
            objectName: "homeScreen"
            exploreSource: mainRoot.exploreKind
            exploreReady: mainRoot.exploreReady
            appReceiverSet: mainRoot.appReceiverSet
            failure: ({
                    message: mainRoot.showFailure ? mainRoot.failureMessage() : "",
                    source: mainRoot.sourceLabel(),
                    canRetry: !decoderHost.sessionActive && !decoderHost.transitioning,
                    retryText: mainRoot.receiverNoticeShown ? qsTr("Reconnect") : qsTr("Retry"),
                    canEdit: !mainRoot.attemptedSource || mainRoot.attemptedSource.kind !== "config",
                    editText: mainRoot.showFailure && mainRoot.failureRepair() === "appExtras" ? qsTr("Edit arguments") : qsTr("Edit source")
                })
            // B1: an Airspy is as much a brokered receiver as an RTL-SDR.
            localDeviceRelevant: !mainRoot.showFailure || !mainRoot.attemptedSource || mainRoot.attemptedSource.system.sourceType === "usb" || mainRoot.attemptedSource.system.sourceType === "airspy"
            requestedSource: mainRoot.awaitingUsbAccess && mainRoot.pendingStart ? mainRoot.pendingStartSource : decoderHost && decoderHost.localDeviceRequestedSource ? decoderHost.localDeviceRequestedSource : ""
            completionMessage: mainRoot.completionMessage
            // #786: a GPS roam that left listening stopped, and the site it left.
            roamNotice: siteRoaming.recoveryNotice
            roamNoticeAction: siteRoaming.recoveryActionText
            onRoamNoticeListen: mainRoot.startSavedByUid(siteRoaming.recoveryUid)
            onRetryFailure: mainRoot.retrySource()
            onEditFailure: mainRoot.editFailedSource()
            onDismissFailure: mainRoot.dismissFailureCard()
            onFailureDetails: failureDetails.visible = true
            // Home hidden, the site chooser it opened closes with Home's own
            // overlays (HomeScreen.closeOverlays()).
            onVisibleChanged: {
                if (!visible)
                    siteChooser.visible = false;
            }
            onReplayAgain: mainRoot.retrySource()
            x: mainRoot.expanded ? nav.width : 0
            y: 0
            width: parent.width - x
            height: parent.height - (mainRoot.expanded ? 0 : nav.height)
            visible: mainRoot.currentTab === 0

            onAddSystem: {
                wizard.openForAdd(false);
                mainRoot.wizardOpen = true;
            }
            onImportSystem: mainRoot.openRadioReference(false)
            onOpenRadioReferenceAccount: mainRoot.radioReferenceAccountOpen = true
            onChooseSites: function (row) {
                mainRoot.openSiteChooser(row);
            }
            onAddSites: function (row) {
                mainRoot.openAddSites(row);
            }
            onPlaySystem: function (row) {
                mainRoot.startSystem(row);
            }
            captureAction: function (uid) {
                return mainRoot.captureAction(uid);
            }
            onRecordSystem: function (uid) {
                mainRoot.startRecordingByUid(uid);
            }
            onPlayScanList: function (row) {
                mainRoot.startScanList(row);
            }
            onPlayConfigEntry: function (entryId) {
                mainRoot.startConfigEntry(entryId);
            }
            onPlayScanLists: function (row, companionUids) {
                mainRoot.startScanBundle(row, companionUids);
            }
            onEditScanList: function (row) {
                scanListEditor.openFor(row);
                mainRoot.scanListOpen = true;
            }
            onAddScanList: {
                scanListEditor.openFor(-1);
                mainRoot.scanListOpen = true;
            }
            onEditSystem: function (row) {
                wizard.openForEdit(row);
                mainRoot.wizardOpen = true;
            }
            onExplore: mainRoot.startExploring()
            onSignalSearch: mainRoot.openSignalSearch()
            onExploreSetup: mainRoot.openExploreSetup()
            onStartPin: function (kind, uid) {
                mainRoot.startPin(kind, uid);
            }
            onShowOnMap: function (record, sheet) {
                mainRoot.openMapFor(record, sheet);
            }
        }

        HistoryScreen {
            id: historyRoot
            objectName: "idleHistoryScreen"
            playlistStatus: mainRoot.playlistStatus
            x: mainRoot.expanded ? nav.width : 0
            y: 0
            width: parent.width - x
            height: parent.height - (mainRoot.expanded ? 0 : nav.height)
            visible: mainRoot.currentTab === 1
            onOpenMap: mainRoot.openMap()
            onShowOnMap: function (record, sheet) {
                mainRoot.openMapFor(record, sheet);
            }
        }

        SettingsScreen {
            id: settingsRoot
            objectName: "idleSettingsScreen"
            x: mainRoot.expanded ? nav.width : 0
            y: 0
            width: parent.width - x
            height: parent.height - (mainRoot.expanded ? 0 : nav.height)
            visible: mainRoot.currentTab === 2

            onOpenDiagnostics: mainRoot.diagnosticsOpen = true
            onOpenImports: mainRoot.importsOpen = true
            onOpenRadioReferenceAccount: mainRoot.radioReferenceAccountOpen = true
            onOpenLicenses: mainRoot.licensesOpen = true
            onOpenCallRecordings: mainRoot.callRecordingsOpen = true
            onOpenCaptures: mainRoot.openCaptures()
            captureNotice: capturesScreen.unseenNotice
            captureNoticeProblem: capturesScreen.unseenProblem
            backupNotice: backupFlow.notice
            backupNoticeProblem: backupFlow.noticeProblem
            backupNoticeAction: backupFlow.noticeAction
            onExportBackupRequested: backupFlow.beginExport()
            onRestoreBackupRequested: backupFlow.beginRestore()
            onCancelRestoreRequested: backupFlow.cancelPendingRestore()
        }

        BottomNav {
            id: nav
            objectName: "primaryNavigation"
            x: 0
            y: mainRoot.expanded ? 0 : parent.height - height
            width: mainRoot.expanded ? Math.max(104, Theme.fontSize(11) * 6 + 24) : parent.width
            height: mainRoot.expanded ? parent.height : Math.max(62, Theme.fontSize(11) + 46)
            vertical: mainRoot.expanded
            currentIndex: mainRoot.currentTab
            onSelected: function (index) {
                mainRoot.cancelPendingRestart("navigate");
                mainRoot.currentTab = index;
            }
        }
    }

    // ---- Explore setup (pushed; idle only, since it starts a session) ----
    ExploreSetupScreen {
        id: exploreSetup

        anchors.fill: safeArea
        opacity: mainRoot.exploreSetupOpen && !mainRoot.monitorMode ? 1.0 : 0.0
        visible: opacity > 0.0
        enabled: opacity > 0.9

        onClosed: {
            mainRoot.exploreSetupBase = null;
            mainRoot.exploreSetupOpen = false;
        }
        onStart: function (sourceType, host, port, freqMhz) {
            var base = mainRoot.exploreSetupBase;
            mainRoot.exploreSetupBase = null;
            if (base) {
                // Editing a failed Explore here: a one-off frequency, as the
                // attempt was, so the remembered answer is not rewritten.
                // Gate r1 F11: its endpoint only when the screen asked for one;
                // under an app receiver it did not, and the detection keeps its
                // own server for a later start As saved.
                var sys = Object.assign(mainRoot.onReceiver(base, sourceType), {
                    freqMhz: freqMhz
                });
                if (exploreSetup.needsHost) {
                    sys.host = host;
                    sys.port = port;
                }
                mainRoot.exploreSetupOpen = false;
                mainRoot.startWithMap(sys, -1, false, {
                    remember: false
                });
                return;
            }
            // Remembered before the start, not after: a start that fails is still
            // the answer the user gave, and asking again would be the app
            // forgetting what it was just told.
            // All four unconditionally: they are one answer to "how to start
            // exploring", and startExploring() reads all four back together.
            // Skipping the empty ones leaves the previous answer's endpoint
            // behind, so switching rtltcp -> usb keeps the old host and the
            // setup sheet shows it again as the current setting. An out-of-range
            // port is corrected by AppPrefs' own sanitiser, not by not writing it.
            // Issue #924 (design 10): only the frequency while an app receiver
            // is set, which the start runs on: Explore's own radio is kept for
            // As saved.
            var saved = prefs.saveExplore(mainRoot.appReceiverSet ? {} : {sourceType: sourceType, host: host, port: port}, freqMhz);
            var own = mainRoot.exploreSetupAnswer || mainRoot.exploreAnswer();
            var map = mainRoot.startMap(saved, mainRoot.onOwnReceiver(mainRoot.exploreSystem(sourceType, host, port, freqMhz), own), function (text) {
                mainRoot.openExploreSetup(null);
                exploreSetup.say(text);
            });
            if (!map)
                return;
            mainRoot.exploreSetupOpen = false;
            mainRoot.startWithMap(map, -1, false);
        }
    }

    // Not over the scan-list editor a Target CSV opened during a session
    // (#831): it would cover Save. The warning comes back when it closes.
    UiPanel {
        id: scanWarningsPanel
        objectName: "scanWarningsPanel"
        z: 21
        visible: mainRoot.monitorMode && (mainRoot.scanWarnings.length > 0 || mainRoot.saveNotice.length > 0) && !mainRoot.scanListOpen
        anchors.left: safeArea.left
        anchors.right: safeArea.right
        anchors.bottom: safeArea.bottom
        height: scanWarningText.implicitHeight + 32
        // Read out once it is there, which is after the start was accepted.
        readonly property string shownNotice: visible ? mainRoot.saveNotice : ""
        onShownNoticeChanged: Navigation.announce(scanWarningsPanel, null, shownNotice)
        // The last one read out and how many have been, for tests.
        property string announced: ""
        property int announcements: 0
        ReadableText {
            id: scanWarningText
            anchors.fill: parent
            anchors.margins: 16
            text: mainRoot.scanWarnings + mainRoot.saveNotice + qsTr("\nTap to dismiss")
            wrapMode: Text.Wrap
            color: Theme.textPrimary
            font.family: Theme.sans
        }
        PointerBarrier {
            onClicked: {
                mainRoot.scanWarnings = "";
                mainRoot.saveNotice = "";
            }
        }
    }

    // WP-S1 editor, kept instantiated so closing a keyboard does not discard edits.
    ScanListScreen {
        id: scanListEditor
        objectName: "scanListScreen"
        anchors.fill: safeArea
        visible: mainRoot.scanListOpen
        z: 20
        onClosed: mainRoot.scanListOpen = false
        // Issue #646 D6: the saved list is on Scan lists when Listen shows.
        onSaved: {
            mainRoot.dismissFailureFor("scan", scanListEditor.editUid);
            homeScreen.showSection("scanLists");
        }
    }

    // How many sites the card of the saved system @p uid has. @p systems is how many there are, for a binding that is to
    // follow when another program removes one.
    function sitesOf(uid, systems) {
        return savedSystems.siteCount(savedSystems.rowForUid(uid));
    }

    // ---- Live monitor (owns the screen while a session is active) ----
    MonitorScreen {
        id: monitor

        objectName: "monitorScreen"
        anchors.fill: safeArea
        system: mainRoot.sessionSystem
        sessionSystemUid: mainRoot.sessionSavedSystemUid
        // Issue #899 (B7, B11): the audio-input Squelch sheet saves to the session's saved system, as Radio does.
        squelchSaveError: radioPersistence.error
        squelchLevelSaveError: radioPersistence.squelchLevelError
        squelchStoreError: radioPersistence.squelchStoreError
        squelchSavesToSystem: radioPersistence.systemUid.length > 0
        savedSquelch: mainRoot.sessionSavedSquelch
        savedSquelchCleared: radioPersistence.squelchCleared
        onSquelchSettingRequested: function (key, value) { radioPersistence.request(key, value); }
        onClearSavedSquelchRequested: radioPersistence.clearSquelch()
        callsPending: mainRoot.sessionStarting
        onSystemProfileSaved: function (uid) {
            if (mainRoot.sessionSavedSystemUid === uid)
                mainRoot.sessionSystem = mainRoot.withSessionReceiver(savedSystems.getByUid(uid));
        }
        scanTargetName: mainRoot.scanTargetLabel()
        // Issue #697: the list on air, by the name this session knows it by.
        // A list removed while this session runs keeps its place; the decoder's
        // name for it stands in.
        scanListName: mainRoot.sessionLists.length > 1 ? mainRoot.sessionListName(metrics.scanActiveList) || metrics.scanListModel.listName(metrics.scanActiveList) : ""
        otherListCount: mainRoot.operatorHolds ? 0 : Math.max(0, mainRoot.sessionLists.length - 1)
        sitesAvailable: mainRoot.running && !mainRoot.diagnosticsOpen && !mainRoot.licensesOpen && !mainRoot.callRecordingsOpen && !mainRoot.capturesOpen && !mainRoot.mapOpen && !mainRoot.radioReferenceAccountOpen && !mainRoot.importsOpen && mainRoot.sessionSystem && mainRoot.sitesOf(mainRoot.sessionSystem.uid || "", mainRoot.sharesLists() ? savedSystems.count : 0) > 0
        onOpenSites: {
            mainRoot.cancelPendingRestart("sites");
            siteChooser.openFor(savedSystems.rowForUid(mainRoot.sessionSystem.uid));
        }
        opacity: mainRoot.monitorMode ? 1.0 : 0.0
        visible: opacity > 0.0
        // Stand down beneath overlays so the monitor cannot acquire passive tap
        // grabs. Otherwise closing an overlay can deliver the same release to
        // "Stop listening" underneath. Session-menu rows keep passive grabs so
        // the sheet can scroll when a drag starts on a destination or Cancel.
        enabled: opacity > 0.9 && !mainRoot.signalSearchOpen && !mainRoot.wizardOpen && !mainRoot.spectrumOpen
            && !mainRoot.radioReferenceOpen && !mainRoot.talkgroupsOpen && !talkgroupsScreen.visible
            && !siteChooser.visible && !sessionMenu.visible && !listenMenu.visible && !sessionRadio.visible
            && !mainRoot.diagnosticsOpen && !mainRoot.licensesOpen && !mainRoot.callRecordingsOpen && !mainRoot.capturesOpen && !mainRoot.mapOpen
            && !mainRoot.radioReferenceAccountOpen && !mainRoot.scanListOpen
            && !(mainRoot.importsOpen && mainRoot.sessionDestination === "settings")
            && mainRoot.sessionDestination.length === 0

        onOpenSpectrum: {
            spectrumLoader.active = true;
            mainRoot.spectrumOpen = true;
        }
        onOpenTalkgroups: mainRoot.talkgroupsOpen = true
        onShowOnMap: function (record, sheet) {
            mainRoot.openMapFor(record, sheet);
        }
        onOpenSessionMenu: sessionMenu.open()
        listenActions: mainRoot.listenActions
        onListenRequested: mainRoot.requestListen()
    }

    // ---- Spectrum (pushed over the monitor) ----
    // Built on first open, then kept. Its waterfall holds a full-resolution
    // history image, which is real memory to hand every user who never opens
    // the view — and rebuilding it on each visit would throw that history away.
    //
    // Built at once, screen reader or not (issue #782). Building it raises a
    // hide for each part created hidden, and Qt's Android bridge answers each
    // with calls into the Qt thread that Android's main thread waits on, so
    // the first open under TalkBack stalls for a few seconds: a Qt limit
    // (android/README.md "Known limits"). Building it a slice at a time did
    // not shorten the stall on a device.
    Loader {
        id: spectrumLoader
        objectName: "spectrumLoader"
        // Issue #902: Escape and Back from a control on the Spectrum go back,
        // as from the safe area: the loader anchors to it but is no child of
        // it, so a key the screen leaves would otherwise reach nothing.
        Keys.onEscapePressed: mainRoot.requestBack()
        Keys.onBackPressed: mainRoot.requestBack()

        anchors.fill: safeArea
        active: false
        sourceComponent: spectrumScreen
        // Issue #940: hidden while Captures (opened from its Radio sheet) covers it, so its visibility handler stops a
        // sweep; Back from Captures shows it again.
        opacity: mainRoot.monitorMode && mainRoot.spectrumOpen && !mainRoot.wizardOpen && !mainRoot.capturesOpen ? 1.0 : 0.0
        visible: opacity > 0.0
        // The wizard can now open over a running session ("Save as a system"), and
        // TapHandlers never take exclusive grabs — without this, a tap meant for a
        // wizard field also reaches the spectrum underneath and retunes the radio.
        enabled: opacity > 0.9 && !mainRoot.wizardOpen && !talkgroupsScreen.visible && !listenMenu.visible
    }

    Component {
        id: spectrumScreen

        SpectrumScreen {
            objectName: "spectrumScreen"
            exploring: mainRoot.exploring
            scanList: mainRoot.sessionScanList
            sharedRadioSheet: sessionRadio
            iqRecorder: iqRecorder
            listenActions: mainRoot.listenActions
            onListenRequested: mainRoot.requestListen()

            onClosed: mainRoot.spectrumOpen = false
            onExploreFromHere: {
                // The engine is the authority on who owns the tuner; this only
                // asks, and a request the queue turns away changes nothing. The
                // session's identity follows the decoder's answer, not the ask
                // (syncOperatorHold()): the release ends the call on air, and
                // that call began under the system it was heard on.
                if (!commands.releaseTuner())
                    return;
                // A scan pauses rather than ends (issue #671): its list stays
                // this session's for Resume scan, and where the operator goes
                // meanwhile is not where an Explore session got to.
                var scan = metrics.scanKind !== 0;
                mainRoot.exploring = true;
                mainRoot.exploreRemembered = !scan && !mainRoot.exploreSaveRefused;
                if (!scan && metrics.optionsKnown)
                    mainRoot.sessionScanList = false;
                // Seeded here rather than waiting for the next tuner reading: the
                // session may never move again, and an empty value would leave the
                // stop handler with nothing to remember this band by.
                //
                // Read once and guarded once. A zero reading — no tuner, or the
                // options snapshot briefly unavailable — is not a frequency, and
                // Util.mhzValueText(0) is the string "0.0000", which the session map,
                // the monitor header and the save-as-system wizard would all then
                // carry as if it were one. Empty is what monitorMeta() already
                // knows to leave out.
                if (metrics.centerFreqHz > 0)
                    mainRoot.lastExploreFreqMhz = Util.mhzValueText(metrics.centerFreqHz);
                mainRoot.exploreRequested = true;
                mainRoot.syncOperatorHold();
            }
            onSaveAsSystem: function (freqHz) {
                wizard.openForFound(mainRoot.foundSessionSystem(), Util.mhzValueText(freqHz));
                mainRoot.wizardOpen = true;
            }
        }
    }

    // WP-D1: associate only the retained completion, using the captured system UUID and tuning.
    TalkgroupSaveFlow {
        id: talkgroupSave
        objectName: "talkgroupSave"
        onSaved: function (uid, path) {
            if (mainRoot.sessionSystem && mainRoot.sessionSystem.uid === uid)
                mainRoot.sessionSystem = Object.assign({}, mainRoot.sessionSystem, {
                    groupCsvPath: path
                });
        }
    }

    // ---- Talkgroups (pushed over the monitor) ----
    TalkgroupsScreen {
        id: talkgroupsScreen

        objectName: "talkgroupsScreen"
        anchors.fill: safeArea
        systemName: monitor.systemName
        // A list persistent only as the file a Save exported but could not add to Imports takes a new Save.
        canSaveList: (!talkgroups.persistent || talkgroups.groupFile === talkgroupSave.unregisteredPath) && (talkgroupSave.pending === null || talkgroupSave.retryAvailable)
        saveListText: talkgroupSave.retryAvailable ? qsTr("Try again") : qsTr("Save talkgroup list")
        saveMessage: talkgroupSave.message
        // The sheet's own policy version; the standalone saved system (none for Explore, a scan list or a hold) and the
        // tuning the decoder runs it with, captured now for the attachment to compare.
        onSaveListRequested: function (context, generation) {
            talkgroupSave.save(mainRoot.sessionSavedSystemUid, context, generation, mainRoot.sessionTuning);
        }
        opacity: mainRoot.monitorMode && mainRoot.talkgroupsOpen && !mainRoot.wizardOpen ? 1.0 : 0.0
        visible: opacity > 0.0
        enabled: opacity > 0.9 && mainRoot.monitorMode && mainRoot.talkgroupsOpen && !mainRoot.wizardOpen && !mainRoot.radioReferenceOpen

        onClosed: {
            mainRoot.talkgroupsOpen = false;
            InputMethod.hide();
        }
    }

    SignalSearchScreen {
        id: signalSearchScreen
        anchors.fill: safeArea
        visible: mainRoot.signalSearchOpen
        enabled: visible && !mainRoot.wizardOpen
        searchModel: typeof signalSearch !== "undefined" ? signalSearch : null
        sessionActive: decoderHost.sessionActive
        leaving: mainRoot.leavingSearch
        sessionSource: metrics.radioSource || ({})
        // A receiver's ending, and a start attempt's own failure, are worded for
        // this screen: the search starts again from here.
        failure: mainRoot.receiverNoticeShown ? mainRoot.receiverNotice(true) : mainRoot.failureText === mainRoot.hostFailure && mainRoot.searchStartFailure().length > 0 ? mainRoot.searchStartFailure() : mainRoot.screenFailureText()
        onBackRequested: mainRoot.requestBack()
        onClosed: {
            mainRoot.abandonSignalSearchStart();
            mainRoot.signalSearchOpen = false;
        }
        onStartRefused: mainRoot.abandonSignalSearchStart()
        onSettingsRead: mainRoot.seedSignalSearch()
        onStop: {
            mainRoot.abandonSignalSearchStart();
            // Stopped from this screen, the search stays on it, ready to restart,
            // whether Home opened it or a running search reopened it after
            // Activity recreation, where only signalSearchOpen's status.owned
            // binding held it open and would close it with the session.
            mainRoot.signalSearchOpen = true;
            decoderHost.stop();
        }
        onStart: function (sourceType, host, port, frequency) {
            // Remembered before the start, as Explore's answer is: a start that
            // fails is still the radio the user chose. Its own keys, so a search
            // never moves where Explore resumes. Issue #924 (design 10): not
            // while an app receiver is set, which the search runs on instead.
            var sys = mainRoot.exploreSystem(sourceType, host, port, frequency);
            sys.signalSearch = true;
            sys.name = qsTr("Signal search");
            // 72 kHz while an enabled range identifies TETRA, else 48 kHz;
            // the app's default bandwidth never applies (issue #748).
            sys.bandwidthKhz = searchModel.searchBandwidthKhz();
            // Issue #924 (gate r5m): the ranges just armed, which the start's
            // checks judge even after a USB wait while the editor stays open.
            sys.searchRanges = searchModel.ranges.slice();
            mainRoot.onOwnReceiver(sys, mainRoot.searchAnswer());
            // After that: a save can have the ranges read again.
            sys = mainRoot.startMap(mainRoot.appReceiverSet || prefs.saveSearch(sourceType, host, port), sys, function (text) {
                mainRoot.abandonSignalSearchStart();
                mainRoot.seedSignalSearch();
                signalSearchScreen.localFailure = text;
            });
            if (!sys)
                return;
            mainRoot.startWithMap(sys, -1, false);
            mainRoot.spectrumOpen = false;
        }
        onExploreDetection: function (hit) {
            // Issue #748 B18, B6: no other receiver stands in for one the app
            // cannot open, nor another decoder for a protocol it does not
            // decode; the screen offers neither action for it.
            if (hit.handoffRefusal)
                return;
            mainRoot.leaveSearchFor({
                kind: "explore",
                system: mainRoot.exploreHereSystem(hit, mainRoot.exploreSystem(sourceType, host, port, hit.freqMHz)),
                remember: false
            });
        }
        onStartSavedSystem: function (uid) {
            mainRoot.leaveSearchFor({
                kind: "saved",
                uid: uid
            });
        }
        onSaveDetection: function (hit) {
            var source = mainRoot.sessionSystem || mainRoot.exploreSystem(sourceType, host, port, hit.freqMHz);
            var found = searchModel.systemForHit(hit, source);
            if (found.handoffRefusal)
                return;
            wizard.openForFound(found, hit.freqMHz, found);
            mainRoot.wizardOpen = true;
        }
    }

    // ---- Add-system wizard (pushed) ----
    // Declared after the monitor and the spectrum because declaration order is
    // z-order among siblings: the monitor paints an opaque background, so a
    // wizard declared before it would be visible, enabled and completely covered.
    WizardScreen {
        id: wizard

        objectName: "wizardScreen"

        anchors.fill: safeArea
        opacity: mainRoot.wizardOpen ? 1.0 : 0.0
        visible: opacity > 0.0
        // Stands down for the RadioReference screen it can push, for the same
        // reason the library and that screen stand down for the monitor: the
        // RadioReference screen is a plain Item with no full-bleed input
        // handler, so a tap on its header strip or button margins would
        // otherwise land on the wizard field underneath as well.
        enabled: opacity > 0.9 && !mainRoot.radioReferenceOpen

        onClosed: {
            mainRoot.wizardOpen = false;
            // Over a session the monitor comes back underneath; without this it
            // returns behind the keyboard the name field was still holding.
            InputMethod.hide();
        }
        onOpenRadioReference: mainRoot.openRadioReference(true)
        onSaved: function (uid) {
            // Saving the system the running session was started from applies its
            // CSV files live — the session's argv was built at start, so without
            // this a changed talkgroup list would silently wait for a restart.
            // Only files that actually changed are pushed: re-importing a channel
            // map replaces the live one wholesale (discarding anything the
            // protocol learned since), and re-importing keys bumps the
            // encrypted-target key epoch, so a name-only edit must not do either.
            // Found by its uid: its row can be another one than the session
            // started from.
            if (decoderHost.running && uid.length > 0 && uid === mainRoot.sessionRowUid) {
                var was = mainRoot.sessionSystem || {};
                var sys = savedSystems.getByUid(uid);
                // In lists that other programs have too it gets the files that were changed in the form, or loses them, and
                // no other: what it has may be neither what it was started with nor what is saved.
                var mine = wizard.sessionFiles;
                if (mine)
                    was = Object.assign({}, sys);
                for (var part in mine || {}) {
                    was[part] = "?"; // whatever that is
                    sys[part] = mine[part][0];
                    if (part === "keyCsvPath")
                        sys.keyCsvHex = mine[part][1];
                }
                // Clearing a picker to "None" is a change like any other, and
                // only the clear commands can express it — the import commands
                // all reject an empty path. Without this the file the user just
                // deselected keeps mapping channels, naming talkgroups and
                // decrypting for the rest of the session.
                if (sys.chanCsvPath !== was.chanCsvPath) {
                    if (sys.chanCsvPath.length > 0)
                        commands.importChannelMap(sys.chanCsvPath);
                    else if ((was.chanCsvPath || "").length > 0)
                        commands.clearChannelMap();
                }
                // The import refuses a talkgroup list whose rows all fail to
                // load (an Excel CSV saved with ';') or that cannot be read,
                // which would leave the previous file's talkgroups live and that
                // file taking this system's edits. Such a file, in the library
                // or not, clears the list instead: the session decodes with no
                // talkgroups and writes no file. A list with no rows at all
                // imports as the empty list it is.
                if (sys.groupCsvPath !== was.groupCsvPath) {
                    var rows = sys.groupCsvPath.length > 0 ? importedFiles.groupListCounts(sys.groupCsvPath) : ({});
                    var unusable = sys.groupCsvPath.length > 0 && (rows.ok !== true || (rows.accepted === 0 && rows.skipped > 0));
                    if (sys.groupCsvPath.length > 0 && !unusable)
                        commands.importGroupList(sys.groupCsvPath);
                    else if (sys.groupCsvPath.length > 0 || (was.groupCsvPath || "").length > 0)
                        commands.clearGroupList();
                }
                if (sys.keyCsvPath !== was.keyCsvPath || sys.keyCsvHex !== was.keyCsvHex) {
                    if (sys.keyCsvPath.length > 0)
                        commands.importKeys(sys.keyCsvPath, sys.keyCsvHex);
                    else if ((was.keyCsvPath || "").length > 0)
                        commands.clearKeys();
                }
                // No clear counterpart: a band plan the session has already
                // merged with what it heard off the air cannot be taken back,
                // so "None" only takes effect at the next start.
                if (sys.p25BandplanCsvPath !== (was.p25BandplanCsvPath || "") && sys.p25BandplanCsvPath.length > 0)
                    commands.importP25Bandplan(sys.p25BandplanCsvPath);
                if (sys.srcCsvPath !== (was.srcCsvPath || "")) {
                    if (sys.srcCsvPath.length > 0)
                        commands.importSrcList(sys.srcCsvPath);
                    else if ((was.srcCsvPath || "").length > 0)
                        commands.clearSrcList();
                }
                // The monitor header reads sessionSystem; without this it keeps
                // naming and metering the system as it was before the edit.
                // Issue #924: still on the receiver the session runs on.
                mainRoot.sessionSystem = mainRoot.withSessionReceiver(sys);
            }
            mainRoot.dismissFailureFor("saved", uid);
            // Issue #646 D6: the saved system is on Systems when Listen shows,
            // now or once a screen still on top (Signal search after Save as
            // system, the monitor during a session) closes.
            homeScreen.showSection("systems");
            mainRoot.wizardOpen = false;
            mainRoot.currentTab = 0;
            InputMethod.hide();
        }
    }

    // Issue #782: TalkBack stuck on a control after a system dialog (see the file).
    ScreenReaderFocusRelease {
        window: mainRoot
        enabled: screenReader.active && mainRoot.onAndroid
    }

    Item {
        id: sessionTools
        objectName: "sessionTools"
        Keys.onEscapePressed: mainRoot.requestBack()
        Keys.onBackPressed: mainRoot.requestBack()
        function restoreLayerFocus() {
            if (visible && enabled) Qt.callLater(function () {
                if (sessionTools.visible && sessionTools.enabled && Navigation.allows(sessionTools) && !Navigation.contains(sessionTools, mainRoot.activeFocusItem))
                    sessionTools.forceActiveFocus();
            });
        }
        onVisibleChanged: restoreLayerFocus()
        onEnabledChanged: restoreLayerFocus()
        anchors.fill: safeArea
        visible: mainRoot.sessionDestination.length > 0
        enabled: visible && !mainRoot.diagnosticsOpen && !mainRoot.licensesOpen && !mainRoot.callRecordingsOpen && !mainRoot.capturesOpen && !mainRoot.mapOpen && !mainRoot.radioReferenceAccountOpen && !mainRoot.importsOpen && !mainRoot.radioReferenceOpen
        Rectangle {
            anchors.fill: parent
            color: Theme.bg
        }
        Item {
            id: sessionToolsHeader
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: Theme.screenPadding
            height: 46

            IconButton {
                id: sessionToolsBack
                objectName: "sessionToolsBack"
                icon: "back"
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                onClicked: sessionToolsLayer.leave()
            }
            ReadableText {
                heading: true
                objectName: "sessionToolsTitle"
                anchors.left: sessionToolsBack.right
                anchors.leftMargin: 14
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                text: mainRoot.sessionDestination === "history" ? qsTr("History") : mainRoot.sessionDestination === "activity" ? qsTr("Activity") : qsTr("Settings")
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(22)
                font.weight: Font.Bold
                font.letterSpacing: -0.22
                color: Theme.textPrimary
                elide: Text.ElideRight
            }
        }
        HistoryScreen {
            objectName: "sessionHistoryScreen"
            playlistStatus: mainRoot.playlistStatus
            showTitle: false
            anchors.top: sessionToolsHeader.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            visible: mainRoot.sessionDestination === "history"
            onOpenMap: mainRoot.openMap()
            onShowOnMap: function (record, sheet) {
                mainRoot.openMapFor(record, sheet);
            }
        }
        // The session's unit activity log; it has no screen outside a session.
        ActivityScreen {
            objectName: "sessionActivityScreen"
            showTitle: false
            anchors.top: sessionToolsHeader.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            visible: mainRoot.sessionDestination === "activity"
        }
        SettingsScreen {
            objectName: "sessionSettingsScreen"
            showTitle: false
            anchors.top: sessionToolsHeader.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            visible: mainRoot.sessionDestination === "settings"
            onOpenDiagnostics: mainRoot.diagnosticsOpen = true
            onOpenImports: mainRoot.importsOpen = true
            onOpenRadioReferenceAccount: mainRoot.radioReferenceAccountOpen = true
            onOpenLicenses: mainRoot.licensesOpen = true
            onOpenCallRecordings: mainRoot.callRecordingsOpen = true
            onOpenCaptures: mainRoot.openCaptures()
            captureNotice: capturesScreen.unseenNotice
            captureNoticeProblem: capturesScreen.unseenProblem
            backupNotice: backupFlow.notice
            backupNoticeProblem: backupFlow.noticeProblem
            backupNoticeAction: backupFlow.noticeAction
            onExportBackupRequested: backupFlow.beginExport()
            onRestoreBackupRequested: backupFlow.beginRestore()
            onCancelRestoreRequested: backupFlow.cancelPendingRestore()
        }
    }
    ActionMenu {
        id: sessionMenu
        objectName: "sessionMenu"
        anchors.fill: safeArea
        title: qsTr("Session options")
        // Issue #949: the Compact view row names what a tap does, as every row
        // of this menu does, and shows no state of its own. Read by the row in
        // its own binding (ActionMenu.label), never by the action list below:
        // a change of the preference with the menu closed then re-runs
        // nothing and rebuilds no row of it.
        label: function (key) {
            return key === "compactView" ? (prefs.compactView ? qsTr("Turn off compact view") : qsTr("Turn on compact view")) : "";
        }
        actions: {
            var items = [];
            if (monitor.sitesAvailable)
                items.push({text: qsTr("Sites"), key: "sites", objectName: "sessionMenuSites"});
            if (metrics.radioInput) {
                items.push({text: qsTr("Radio"), key: "radio", objectName: "sessionMenuRadio"});
                items.push({text: qsTr("Spectrum"), key: "spectrum", objectName: "sessionMenuSpectrum"});
            }
            // Issue #697: a scan of several lists switches them here.
            if (mainRoot.sessionScanList && metrics.scanListCount > 1)
                items.push({text: qsTr("Scan lists"), key: "scanLists", objectName: "sessionMenuScanLists"});
            items.push({text: qsTr("Talkgroups"), key: "talkgroups", objectName: "sessionMenuTalkgroups"});
            // A talkgroup or radio ID typed to hold, at any time: on a busy
            // system Hold TG holds the call on screen instead, and here a hold
            // changes without being released first.
            if (decoderHost.running)
                items.push({text: qsTr("Hold talkgroup"), key: "tgHold", objectName: "sessionMenuTgHold"});
            items.push({text: qsTr("Activity"), key: "activity", objectName: "sessionMenuActivity"});
            // Issue #800: every protocol can carry positions, so always offered.
            items.push({text: qsTr("Map"), key: "map", objectName: "sessionMenuMap"});
            items.push({text: qsTr("History"), key: "history", objectName: "sessionMenuHistory"});
            // Issue #901: the Settings switch, one tap from the session it changes. Its label (Turn on / Turn off,
            // issue #949) is the menu's label(), never the preference read here: a change of it would re-run this
            // list and rebuild every row of the closed menu, and a function in the list is unequal to the last run's
            // on every re-run. This text is only the fallback label() replaces.
            items.push({text: qsTr("Compact view"), key: "compactView", objectName: "sessionMenuCompactView"});
            items.push({text: qsTr("Settings"), key: "settings", objectName: "sessionMenuSettings"});
            items.push({text: qsTr("Diagnostics"), key: "diagnostics", objectName: "sessionMenuDiagnostics"});
            // Another program can have removed it.
            if (mainRoot.sessionRow >= 0 && (!mainRoot.sharesLists() || (savedSystems.count > 0 && savedSystems.rowForUid(mainRoot.sessionRowUid) >= 0)))
                items.push({text: qsTr("Edit saved system"), key: "edit", objectName: "sessionMenuEdit"});
            return items;
        }
        onTriggered: function (index) {
            var key = actions[index].key;
            mainRoot.noteSessionMenuReturn();
            if (key === "sites")
                monitor.openSites();
            else if (key === "radio")
                sessionRadio.open();
            else if (key === "spectrum") {
                spectrumLoader.active = true;
                mainRoot.spectrumOpen = true;
            } else if (key === "scanLists")
                sessionScanLists.open();
            else if (key === "talkgroups")
                mainRoot.talkgroupsOpen = true;
            else if (key === "tgHold")
                monitor.openTgHold();
            else if (key === "history" || key === "settings" || key === "activity")
                mainRoot.sessionDestination = key;
            else if (key === "diagnostics")
                mainRoot.diagnosticsOpen = true;
            else if (key === "map")
                mainRoot.openMap();
            else if (key === "compactView")
                prefs.compactView = !prefs.compactView;
            else if (key === "edit" && savedSystems.rowForUid(mainRoot.sessionRowUid) >= 0) {
                wizard.openForEdit(savedSystems.rowForUid(mainRoot.sessionRowUid));
                mainRoot.wizardOpen = true;
            }
            // A row that opened nothing returns at once.
            mainRoot.settleSessionMenuReturn();
        }
    }
    // Issue #644: the scan-list rows and saved systems on the tuned channel,
    // when there are several to listen to with their own settings.
    ActionMenu {
        id: listenMenu
        objectName: "listenMenu"
        anchors.fill: safeArea
        title: qsTr("Listen with its settings")
        onTriggered: function (index) {
            mainRoot.listenWith(listenMenu.actions[index], listenMenu.actions);
        }
    }

    ScanListsSheet {
        id: sessionScanLists
        anchors.fill: safeArea
        listName: function (number, fallback) {
            return mainRoot.sessionListName(number) || fallback;
        }
    }

    // Shared by Monitor and Spectrum; opening Radio never allocates the waterfall.
    RadioSettingsPersistence {
        id: radioPersistence
        objectName: "radioPersistence"
        systemUid: mainRoot.sessionSavedSystemUid
        active: decoderHost.running
        onSaved: mainRoot.sessionSystem = mainRoot.withSessionReceiver(savedSystems.getByUid(systemUid))
    }

    RadioSheet {
        id: sessionRadio
        anchors.fill: safeArea
        iqRecorder: iqRecorder
        onCapturesRequested: mainRoot.openCaptures()
        saveError: radioPersistence.error
        savesToSystem: radioPersistence.systemUid.length > 0
        savedSquelch: mainRoot.sessionSavedSquelch
        savedSquelchCleared: radioPersistence.squelchCleared
        squelchSaveError: radioPersistence.squelchLevelError
        squelchStoreError: radioPersistence.squelchStoreError
        onSettingRequested: function (key, value) { radioPersistence.request(key, value); }
        onClearSavedSquelchRequested: radioPersistence.clearSquelch()
    }

    // WP-F5 diagnostics overlay.
    DiagnosticsScreen {
        id: diagnosticsScreen
        objectName: "diagnosticsScreen"
        anchors.fill: safeArea
        visible: mainRoot.diagnosticsOpen
        enabled: visible
        onClosed: mainRoot.diagnosticsOpen = false
    }

    // The log is ticked every 250 ms; only an open screen takes its rows (issue #718).
    Binding {
        target: diagnosticsLog
        property: "active"
        value: diagnosticsScreen.visible
    }

    // Discussion #900 F3: the saved system a Tier III channel edit is kept on.
    Binding {
        target: dmrChannels
        property: "sessionSystemUid"
        value: mainRoot.sessionSavedSystemUid
    }

    LicensesScreen {
        id: licensesScreen
        objectName: "licensesScreen"
        anchors.fill: safeArea
        visible: mainRoot.licensesOpen
        enabled: visible
        onClosed: mainRoot.licensesOpen = false
    }

    // Issue #708: pushed from either Settings, over the tab shell and the session tools alike.
    CallRecordingsScreen {
        id: callRecordingsScreen
        objectName: "callRecordingsScreen"
        anchors.fill: safeArea
        visible: mainRoot.callRecordingsOpen
        enabled: visible
        onClosed: mainRoot.callRecordingsOpen = false
    }

    // Issue #940: the I/Q captures Record I/Q made, pushed like Call recordings.
    CapturesScreen {
        id: capturesScreen
        objectName: "capturesScreen"
        anchors.fill: safeArea
        store: captures
        visible: mainRoot.capturesOpen
        enabled: visible
        onClosed: mainRoot.capturesOpen = false
    }

    // ---- Map (issue #800) ----
    // Built on first open, then kept: its view, its tile source and the List's
    // place survive a close. Declared after the session tools, so it covers
    // History in a session as well as the idle History tab.
    Loader {
        id: mapLoader
        objectName: "mapLoader"
        anchors.fill: safeArea
        active: false
        visible: mainRoot.mapOpen
        enabled: visible
        sourceComponent: Component {
            MapScreen {
                objectName: "mapScreen"
                onClosed: mapLayer.leave()
            }
        }
    }

    RadioReferenceAccountScreen {
        id: radioReferenceAccountScreen
        objectName: "radioReferenceAccountScreen"
        anchors.fill: safeArea
        visible: mainRoot.radioReferenceAccountOpen
        enabled: visible
        onClosed: mainRoot.radioReferenceAccountOpen = false
    }

    // ---- Imported-files library (pushed from Settings) ----
    // The monitor owns the screen once a session goes active, so this layer
    // stands down for it the way the explore setup and onboarding do — two lit,
    // enabled full-screen layers means one tap lands on both, and the bottom
    // "Import file" button sits exactly over "Stop listening".
    ImportsScreen {
        id: importsScreen
        objectName: "importsScreen"

        anchors.fill: safeArea
        opacity: mainRoot.importsOpen && (!mainRoot.monitorMode || mainRoot.sessionDestination === "settings") ? 1.0 : 0.0
        visible: opacity > 0.0
        enabled: opacity > 0.9

        onClosed: mainRoot.importsOpen = false
        onOpenRadioReference: mainRoot.openRadioReference(false)
    }

    // ---- RadioReference import (pushed from the library or the wizard) ----
    // Declared after the imports library because declaration order is z-order
    // among siblings and this opens over it.
    //
    // Unlike the library, this does NOT stand down for the monitor. The wizard
    // opens over a running session ("Save as a system") and pushes this screen
    // from its tune step, so a !monitorMode term here left all three layers
    // inert at once — this one unlit and disabled, the wizard disabled by its
    // own !radioReferenceOpen term, the monitor disabled by !wizardOpen — with
    // no back key anywhere in the tree to escape it. It owns a full-bleed
    // opaque Theme.bg backdrop, so it covers the session exactly as the wizard
    // does; the monitor gives up its taps below instead.
    RadioReferenceScreen {
        id: radioReferenceScreen

        objectName: "radioReferenceScreen"

        anchors.fill: safeArea
        opacity: mainRoot.radioReferenceOpen ? 1.0 : 0.0
        visible: opacity > 0.0
        enabled: opacity > 0.9

        onClosed: {
            mainRoot.radioReferenceOpen = false;
            InputMethod.hide();
        }
        // The wizard is the single writer of a saved system, so the generated
        // files and the tune answers go to it rather than to savedSystems.add().
        onImported: function (result) {
            mainRoot.radioReferenceOpen = false;
            // Session tools appear later in this file than the wizard, so they
            // can cover it. Retire their navigation layer before the handoff.
            mainRoot.sessionDestination = "";
            InputMethod.hide();
            if (!mainRoot.radioReferenceFromWizard) {
                // Opened from Home, Settings or the library: the source, gain and name
                // are still unanswered, so the wizard asks for them.
                mainRoot.importsOpen = false;
                wizard.openForAdd(false);
                mainRoot.wizardOpen = true;
            }
            mainRoot.radioReferenceFromWizard = false;
            wizard.applyRadioReference(result);
        }
        onSitesImported: function (result) {
            mainRoot.saveAddedSites(result);
        }
    }

    SiteChooserSheet {
        id: siteChooser
        anchors.fill: safeArea
        currentSiteUid: mainRoot.sessionSystem ? (mainRoot.sessionSystem.uid || "") : ""
        // A switch whose start would be refused keeps the session running.
        switchCheck: function (uid) {
            return mainRoot.savedSwitchRefusal(uid);
        }
        // Any input cancels a site restart still waiting; a Signal search
        // handoff instead takes no input until it finishes (leavingSearch). A
        // GPS roam's restart is no restart the user asked for: input leaves it
        // (#786).
        onUserAction: {
            if (!mainRoot.leavingSearch)
                mainRoot.cancelPendingRestart("interaction");
        }
        onEditSite: function (row) {
            wizard.openForEdit(row);
            mainRoot.wizardOpen = true;
        }
        onStartSite: function (row) {
            mainRoot.startSystem(row);
        }
        // #786: a site the user switches to from a session GPS roaming
        // follows holds roaming on the session it starts. Noted before the
        // stop, while that session still runs.
        onRestartSite: function (uid) {
            siteRoaming.noteSiteChoice(uid);
            if (!mainRoot.restartSite(uid))
                siteRoaming.forgetSiteChoice();
        }
        onOpenRadioReferenceAccount: mainRoot.radioReferenceAccountOpen = true
        onAddSites: function (row) {
            mainRoot.openAddSites(row);
        }
    }

    ModalSheet {
        id: failureDetails
        objectName: "failureDetails"
        anchors.fill: safeArea
        accessibleName: qsTr("Source failure details")
        ReadableText {
            width: parent.width
            text: mainRoot.sourceLabel() + "\n\n" + mainRoot.failureText + (decoderHost.inputFailureCode ? qsTr("\nNative error: %1").arg(decoderHost.inputFailureCode) : "")
            textFormat: Text.PlainText
            wrapMode: Text.WrapAnywhere
            color: Theme.textPrimary
            font.pixelSize: Theme.fontSize(14)
        }
        OutlineButton {
            width: parent.width
            text: qsTr("Close")
            onClicked: failureDetails.visible = false
        }
    }

    ModalSheet {
        id: notificationExplanation
        objectName: "notificationExplanation"
        parent: mainRoot.contentItem
        anchors.fill: safeArea
        accessibleName: qsTr("Background listening")
        dismissHandler: function () {
            prefs.notificationExplained = true;
            visible = false;
        }
        ReadableText {
            width: parent.width
            text: qsTr("Listening can continue when you leave the app. Allow notifications to keep playback status and Stop available outside the app. You can keep using the app if you decline.")
            wrapMode: Text.Wrap
            color: Theme.textPrimary
            font.pixelSize: Theme.fontSize(16)
        }
        GradientButton {
            width: parent.width
            text: qsTr("Allow notifications")
            onClicked: {
                prefs.notificationExplained = true;
                notificationExplanation.visible = false;
                decoderHost.requestNotificationPermission();
            }
        }
        OutlineButton {
            objectName: "notificationNotNow"
            width: parent.width
            text: qsTr("Not now")
            onClicked: {
                prefs.notificationExplained = true;
                notificationExplanation.visible = false;
            }
        }
    }

    // ---- First-run onboarding ----
    OnboardingScreen {
        id: onboarding
        objectName: "onboardingScreen"
        anchors.fill: safeArea
        opacity: !prefs.welcomeDone && !mainRoot.monitorMode ? 1.0 : 0.0
        visible: opacity > 0.0
        enabled: opacity > 0.9

        onGetStarted: prefs.onboardingDone = true
        onNetworkSource: {
            prefs.onboardingDone = true;
            wizard.openForAdd(true);
            mainRoot.wizardOpen = true;
        }
    }

    // ---- A file from another app (#831) ----
    // At the backup flow's z, over every layer the intake lets stay beneath
    // it, and declared first so the backup flow stays the top item: the two
    // never show a sheet at once, since the intake hands off before Restore's
    // sheets open.
    IncomingDocumentFlow {
        id: incomingDocument
        z: 22
        anchors.fill: safeArea
        restoreFlow: backupFlow
        replaying: !!mainRoot.sessionSystem && (mainRoot.sessionSystem.config === true ? metrics.playedInput === true : mainRoot.sessionSystem.sourceType === "file")
        onHandOffRequested: function (target, reference, name, type) {
            mainRoot.routeIncoming(target, reference, name, type);
        }
    }

    // ---- Backup export and restore (issue #580) ----
    // One flow for both Settings screens. Above the scan-list editor (z 20) and
    // the scan warnings (z 21), so its sheets cover every layer, the session's
    // Settings included; with no sheet up it is an empty item taps pass through.
    BackupFlow {
        id: backupFlow
        z: 22
        anchors.fill: safeArea
        replaying: incomingDocument.replaying
        onRestoreBegun: mainRoot.dropPendingStarts("restore")
    }

    // ---- DSD-neo's file browser (issue #830) ----
    // Above every owner and the backup flow's sheets: a pick from an open
    // companion or restore sheet browses over it, and its owner stays visible
    // underneath, so the import or restore it belongs to carries on. Closing for
    // a restart drops the starts waiting here first, as a restore does.
    FileBrowserScreen {
        id: fileBrowserScreen
        objectName: "fileBrowserScreen"
        z: 30
        anchors.fill: safeArea
        // A system being added or edited (a replay file or a CSV import
        // browses from it) is lost with the close.
        unsavedDraft: function () {
            if (!mainRoot.wizardOpen || !wizard.hasUnsavedDraft())
                return "";
            return wizard.editRow >= 0 ? "edit" : "add";
        }
        // So is a scan list being added or edited (Import target CSV browses
        // from it), told apart from the system so both can be named.
        unsavedScanList: function () {
            if (!mainRoot.scanListOpen || !scanListEditor.hasUnsavedDraft())
                return "";
            return scanListEditor.editUid.length ? "edit" : "add";
        }
        onCloseConfirmed: {
            mainRoot.dropPendingStarts("close");
            restartCloser.begin();
        }
    }

    Shortcut {
        sequence: "Ctrl+Q"
        context: Qt.ApplicationShortcut
        enabled: decoderHost.closeQuits === true
        onActivated: mainRoot.close()
    }
    ConfirmDialog {
        id: closingSlowlyDialog
        objectName: "closingSlowlyDialog"
        title: qsTr("DSD-neo is still closing")
        message: qsTr("It is waiting for the session to end or for a file to finish. If you close it now, the end of a recording or that file can be lost.")
        confirmText: qsTr("Close now")
        cancelText: qsTr("Keep waiting")
        destructive: true
        onConfirmed: decoderHost.closeNow()
        onCancelled: decoderHost.keepClosing()
    }
    Connections {
        target: decoderHost
        ignoreUnknownSignals: true
        function onClosingSlowlyChanged() {
            closingSlowlyDialog.visible = decoderHost.closingSlowly === true;
        }
    }
}
