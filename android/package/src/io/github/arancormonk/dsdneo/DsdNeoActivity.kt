// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

import android.content.Intent
import android.content.res.Configuration
import android.media.session.MediaController
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.ViewTreeObserver
import android.os.Bundle
import android.os.Build
import android.os.SystemClock
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import org.qtproject.qt.android.bindings.QtActivity

/**
 * The app's Activity, which is stock [QtActivity] plus one thing it has to do on the way
 * out.
 *
 * `QtActivityBase.onDestroy()` calls `QtNative.terminateQtNativeApplication()`, which
 * blocks until Qt's `main()` returns, and only then `System.exit(0)`. Left alone, `main()`
 * never returns here and that block is permanent. Two things have to line up wrong for
 * that, and both do:
 *
 * 1. Qt's own teardown raises the quit that would end `main()` only when its Android event
 *    dispatcher is *already stopped*; when the dispatcher is still running — the state a
 *    swipe out of recents leaves behind — it sends no quit and waits anyway.
 * 2. Raising the quit by hand is not enough either. Since Qt 6, `QCoreApplication::quit()`
 *    asks every top-level window to close first and abandons the quit if any refuses, and
 *    `Main.qml`'s `onClosing` always refuses: declining the close is how a window dismissal
 *    becomes `moveToBackground()` so a decode session survives the user leaving the app.
 *
 * So [DsdNative.nativeQuitUi] uses `exit()`, which leaves the event loop without consulting
 * windows. See the JNI side in `android/decoder_host_android.cpp`.
 *
 * The deadlock is invisible in a plain Qt app: with nothing holding the process up, Android
 * reaps it as an empty process and the hang goes unnoticed. This app keeps a foreground
 * service for the decoder, so the process is retained, the block persists, and everything
 * queued behind the main thread — the service's own callbacks included — times out into
 * "DSD-neo isn't responding".
 *
 * The foreground goes to [RecordingPlayback] too: leaving it pauses a call recording a sheet plays (#708); a History
 * playlist plays on under its own service (#909).
 *
 * [SignInAutofill] puts its host view into the content once `super.onCreate()` has set Qt's layout there, re-reads the
 * autofill service on each resume, and cancels an open framework session and takes the host away on destroy: Qt's
 * relay ends no session at exit.
 *
 * The Activity also forwards its lifecycle and input to [ScreenSupport] for the screen
 * modes, each as a one-line delegation: creation and destruction; the start, stop, pause,
 * top-resumed, focus and multi-window callbacks; touch events (a tap that brightens a
 * dimmed screen is swallowed, except under TalkBack's touch exploration, where it
 * brightens and passes through); and keys, generic motion and Back as interaction.
 *
 * For the diagnostics (#782) it tells [MainLooperWatchdog.activities] its lifecycle phase, each window attach and each
 * touch event, and records how long each step of its teardown took.
 *
 * The app writes the process environment only before `super.onCreate()` starts Qt's `main()` (#782): [QmlGcPolicy] and
 * the accessibility bridge's variable, with one in-place exception documented in [AccessibilityBridge]. The native
 * library writes none; it keeps its overrides in the engine's in-process store.
 *
 * Qt's accessibility bridge (#782) is decided around `super.onCreate()`, where Qt reads it:
 * [AccessibilityBridge.beforeQt] immediately before keeps the bridge off unless touch exploration (TalkBack) is on,
 * and [AccessibilityBridge.afterQt] immediately after freezes that for the process. The resume, pause, stop and
 * destroy callbacks go to [AccessibilityBridge] too, so the notice for TalkBack turned on later reaches only a resumed
 * activity and is never lost.
 *
 * Qt 6.11.3 restarts the whole process, with none of the teardown below, when a second instance of this activity is
 * created in a process Qt already started (#782). The manifest keeps that from happening: `singleTask`, so all four
 * outside launches (a USB attachment, a document another app opens with or shares to DSD-neo, the launcher icon and the
 * decoding notification) bring this one instance forward, to [onNewIntent] when it runs, and every configuration change
 * handled in place. Each of the four also closes a document picker or permission dialog open in the app's task, which
 * comes back cancelled: the pickers' flows end quietly, and so does a location request ([LocationSupport]). One
 * recreation that gets through anyway is recorded by [LaunchGuard], first among the launch statements, for the next
 * process's `exit:` line.
 *
 * Intents come from other apps too (#831), so each delivered one goes through [IntentExtras] before Qt's `super` call
 * reads its extras: on API 29-32 an unreadable Parcelable there crashes Qt's `addReferrer()`. Its two inputs are then
 * reported: a USB attachment to [UsbSourceManager], and a document to [IncomingDocuments], whose gate takes only one
 * content URI that is not the app's own and that the app holds a read grant for. `onCreate` reports its launch intent
 * only when it is a fresh delivery ([LaunchDelivery]): a relaunch from Recents hands back the intent the task started
 * with, which must not attach a dongle or open a document again.
 *
 * The document pickers are the app's own (#829): [DocumentPicker] launches them for a result, and [onActivityResult]
 * hands it every result first. It claims its own request codes, including a result that comes after process death,
 * when no request waits for it any more (dropped), and the late RESULT_CANCELED Android sends for a launch that found
 * no app; everything else goes on to Qt's listeners.
 *
 * GPS roaming's location feed (#786) runs only while the app is visible: [LocationStream] learns each start, and each
 * stop advances its foreground epoch and stops the feed itself, since Qt's thread, which would stop it, freezes once the
 * activity stops. Location permission answers go to [LocationPermission], the one prompt for both location users.
 */
class DsdNeoActivity : QtActivity() {
    private var backCallback: OnBackInvokedCallback? = null
    private var keyboardObserver: ViewTreeObserver.OnGlobalLayoutListener? = null

    // WP-S2: intents carry only a validated USB attachment or a gated incoming document, never start options.
    override fun onCreate(savedInstanceState: Bundle?) {
        // Before Qt starts: native diagnostics ask it for the process facts as soon as they start.
        ProcessFacts.attach(this)
        trace.created(this)
        // Before super.onCreate(), where Qt reads the extras (#831 B6).
        IntentExtras.sanitize(intent, HostDiagnostics::submit)
        LaunchGuard.onCreate(ProcessFacts::setStateSummary)
        AccessibilityBridge.effects = AccessibilityRestartNotice
        QmlGcPolicy.beforeQt(HostDiagnostics::submit)
        AccessibilityBridge.beforeQt(this)
        super.onCreate(savedInstanceState)
        AccessibilityBridge.afterQt(this)
        LaunchGuard.afterQt()
        SignInAutofill.attach(this)
        ScreenSupport.attach(this)
        if (Build.VERSION.SDK_INT >= 33) {
            val callback = OnBackInvokedCallback { ScreenSupport.userInteraction(this); AppSupport.requestBack() }
            backCallback = callback
            onBackInvokedDispatcher.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_OVERLAY, callback)
        }
        val observer = ViewTreeObserver.OnGlobalLayoutListener { AppSupport.updateKeyboardBounds(this) }
        keyboardObserver = observer
        window.decorView.viewTreeObserver.addOnGlobalLayoutListener(observer)
        UsbSourceManager.initializeAttachments(this)
        // A relaunch from Recents re-delivers the first launch intent; only a fresh one is reported (#831 B1).
        val fromHistory = (intent.flags and Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0
        val fresh = LaunchDelivery.fresh(savedInstanceState != null, fromHistory)
        if (fresh) {
            UsbSourceManager.reportAttachment(this, intent)
            IncomingDocuments.report(this, intent, HostDiagnostics::submit)
        }
    }

    // Every new intent is a new delivery. Qt reads its extras inside super.onNewIntent() (#831 B6).
    override fun onNewIntent(intent: Intent) {
        IntentExtras.sanitize(intent, HostDiagnostics::submit)
        super.onNewIntent(intent)
        UsbSourceManager.reportAttachment(this, intent)
        IncomingDocuments.report(this, intent, HostDiagnostics::submit)
    }

    // The notification permission, the autofill service and storage access (#830) can change while we are away.
    override fun onResume() {
        super.onResume()
        trace.phase(this, "resumed")
        AppSupport.refreshNotificationPermission()
        AccessibilityBridge.onResume(this)
        SignInAutofill.onResume(this)
        FileBrowser.onResume()
    }

    // The screen modes: every lifecycle and input callback that matters to them goes to ScreenSupport.
    override fun onStart() {
        super.onStart()
        trace.phase(this, "started")
        ScreenSupport.onStart(this)
        RecordingPlayback.setForeground(true)
        LocationStream.onActivityStart()
        LocationSupport.onActivityStart()
    }

    override fun onPause() {
        super.onPause()
        trace.phase(this, "paused")
        ScreenSupport.onPause(this)
        AccessibilityBridge.onPause(this)
    }

    // A stop that is part of a recreation is not a loss of the foreground (on Qt 6.11.3 the process restarts right
    // after it; see onDestroy). Leaving the foreground pauses a call recording playing (#708 D10). Every stop, that one
    // included, advances the location feed's foreground epoch and stops the feed (#786), and ends the map's opening fix.
    override fun onStop() {
        super.onStop()
        trace.phase(this, "stopped")
        AccessibilityBridge.onStop(this)
        LocationStream.onActivityStop()
        LocationSupport.onActivityStop()
        if (!isChangingConfigurations) {
            ScreenSupport.onStop(this)
            RecordingPlayback.setForeground(false)
        }
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        trace.windowAttached(this)
    }

    override fun onDetachedFromWindow() {
        trace.windowDetached(this)
        super.onDetachedFromWindow()
    }

    override fun onTopResumedActivityChanged(isTopResumedActivity: Boolean) {
        super.onTopResumedActivityChanged(isTopResumedActivity)
        ScreenSupport.onTopResumedChanged(this, isTopResumedActivity)
    }

    override fun onMultiWindowModeChanged(isInMultiWindowMode: Boolean, newConfig: Configuration) {
        super.onMultiWindowModeChanged(isInMultiWindowMode, newConfig)
        ScreenSupport.onMultiWindowChanged(this, isInMultiWindowMode)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        ScreenSupport.onFocusChanged(this, hasFocus)
    }

    // A tap on a dimmed screen only brightens it: its whole gesture is swallowed (never under touch exploration).
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        trace.touched()
        if (ScreenSupport.dispatchTouch(this, ev)) return true
        return super.dispatchTouchEvent(ev)
    }

    // Mouse, hover and scroll count as interaction, like keys in dispatchKeyEvent; neither is ever swallowed.
    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        ScreenSupport.userInteraction(this)
        return super.dispatchGenericMotionEvent(ev)
    }

    // Qt also translates hardware Back into a key/close event. Consume that
    // path here so each physical press reaches the shell exactly once. On API
    // 29-32 a Back gesture is that key too, so onBackPressed(), which the key's
    // default handling calls, is never reached. From API 33 on Back goes to the
    // callback onCreate registers. QML dismisses the IME before navigation.
    // While a History playlist's session is open, media keys (a headset's
    // button, Bluetooth or car controls) skip Qt, which would consume them,
    // and go to that playlist's own session through a controller on its
    // token, then are consumed: left unhandled, Android would give them to
    // whichever session it routes media buttons to, another app's while the
    // playlist is paused (#909). With no playlist open they stay with Qt.
    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.action == KeyEvent.ACTION_DOWN) ScreenSupport.userInteraction(this)
        // Android 10-12 send Back only as this key; from 13 on it goes to the callback onCreate registers.
        //noinspection GestureBackNavigation
        if (event.keyCode == KeyEvent.KEYCODE_BACK) {
            if (event.action == KeyEvent.ACTION_UP && !event.isCanceled) AppSupport.requestBack()
            return true
        }
        val session = MediaKeys.sessionFor(event.keyCode, RecordingPlayback.playlistSession())
        if (session != null) {
            MediaController(this, session).dispatchMediaButtonEvent(event)
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    // WP-D3: location permission and Activity lifetime. The file browser's Android 10 storage requests (#830) come first:
    // it claims its own codes, a late answer to a cancelled request included.
    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        if (FileBrowser.onRequestPermissionsResult(this, requestCode, permissions, grantResults)) {
            return
        }
        if (AppSupport.ownsPermissionRequest(requestCode)) {
            AppSupport.refreshNotificationPermission()
            return
        }
        if (!LocationPermission.onRequestPermissionsResult(this, requestCode, grantResults)) {
            super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        }
    }

    // #829: the app's document picker owns its request codes; every other result goes on to Qt.
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (!DocumentPicker.onActivityResult(this, requestCode, resultCode, data)) {
            super.onActivityResult(requestCode, resultCode, data)
        }
    }

    override fun onDestroy() {
        trace.phase(this, "destroying")
        AccessibilityBridge.onDestroy(this)
        SignInAutofill.detach(this)
        ScreenSupport.detach(this)
        keyboardObserver?.let { window.decorView.viewTreeObserver.removeOnGlobalLayoutListener(it) }
        keyboardObserver = null
        if (Build.VERSION.SDK_INT >= 33) {
            backCallback?.let { onBackInvokedDispatcher.unregisterOnBackInvokedCallback(it) }
            backCallback = null
        }
        LocationSupport.onDestroy(this)
        LocationStream.onDestroy()
        // Not on a recreation. The manifest handles every configuration change in place
        // (configChanges, pinned by launch_policy), so a change never destroys this
        // activity. A recreation that happens anyway skips this teardown, as Qt skips
        // its own, and on Qt 6.11.3 the new instance's super.onCreate() then restarts
        // the whole process without it (#782; LaunchGuard records it, and docs/code_map.md
        // "Launch policy" documents the limit).
        if (!isChangingConfigurations) {
            val uptime = HostRecordText.uptime(SystemClock.uptimeMillis())
            HostDiagnostics.submit("teardown: activity ${trace.snapshot.activity} destroying at uptime $uptime")
            // Signal before Qt teardown. Service intents are delivered on this very
            // thread, which is about to block inside super.onDestroy() and then never
            // come back, so queued service bookkeeping cannot complete here. nativeStop()
            // only raises the engine's stop flag, so it is safe to call from here.
            //
            // This thread does not wait for the engine to finish unwinding, since it is the
            // one whose blocking this override exists to prevent. Qt's main() does wait, on
            // its own thread and bounded, once its event loop has returned: it asks the engine
            // to stop too and gives the session up to 2 s to close its USB receiver, which
            // powers the dongle down (#979). A teardown, not the user's Stop: it does not
            // abandon pending rdio uploads (#718 D4).
            timedStage("engine stop request") { EngineStop.request(StopCause.LIFECYCLE, DsdNative::nativeStop) }

            // Withdraws the service's outstanding start request, and it has to happen
            // before the process goes. The engine thread is what normally calls stopSelf(),
            // once nativeRun() returns — but Qt's teardown ends in System.exit(0) and will
            // not wait for that. A process that dies with a start request still standing is
            // a *crashed* service to ActivityManager, which duly restarts it:
            //
            //   Process ... has died: fg +50 FGS
            //   Scheduling restart of crashed service .DecoderService for start-requested
            //   Start proc ... for service {.DecoderService}
            //
            // — a decoder respawned with no UI and no way to have asked for it, holding a
            // notification the user just swiped away. stopService() is an ActivityManager
            // call rather than a queued callback, so it lands even though this thread is
            // about to block.
            timedStage("stopService") { stopService(Intent(this, DecoderService::class.java)) }

            // A call recording playing ends with the app, and gives the audio focus back (#708). A History playlist's
            // service is withdrawn by its phase (#909): a promoted one is stopped here, as the decoder's is; a start
            // not promoted yet is left to promote and retire, since stopping it first would crash the app.
            RecordingPlayback.release()

            // The process may end with Qt's teardown; start writing the last diagnostics now, without waiting. main() in
            // android/main.cpp makes them and everything after durable with the teardown's one bounded flush wait,
            // once Qt's teardown is done.
            timedStage("diagnostics flush request") { DsdNative.nativeFlushDiagnostics() }
            timedStage("nativeQuitUi") { DsdNative.nativeQuitUi() }
            // A held relaunch shows up here: Qt's teardown below waits for main() to return.
            trace.phase(this, "in Qt teardown")
        }
        super.onDestroy()
        trace.destroyed(this)
    }

    private inline fun timedStage(name: String, stage: () -> Unit) {
        val start = SystemClock.uptimeMillis()
        stage()
        HostDiagnostics.submit("teardown: $name took ${SystemClock.uptimeMillis() - start} ms")
    }

    private val trace get() = MainLooperWatchdog.activities
}
