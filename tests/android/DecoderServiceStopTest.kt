// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

import android.app.NotificationManager
import android.content.Context
import android.content.Intent
import android.os.Handler
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import org.json.JSONObject

private var nextStartId = 1
private const val STOP_SESSION = "io.github.arancormonk.dsdneo.extra.STOP_SESSION"
private const val NOTIFICATION_ID = 1
private const val STATUS_POLL_MS = 1000L
private val shade get() = NotificationManager.device

private fun await(latch: CountDownLatch) {
    check(latch.await(5, TimeUnit.SECONDS)) { "service test boundary timed out" }
}

private fun start(service: DecoderService): Int {
    val id = nextStartId++
    service.deliver(Intent().setAction(DecoderService.ACTION_START), id)
    await(DsdNative.enteredRun)
    check(DecoderService.stateName() == "RUNNING")
    return id
}

private fun deliver(service: DecoderService, intent: Intent): Int {
    val id = nextStartId++
    service.deliver(intent, id)
    return id
}

/** Runs the main queue, as its looper would, until [done]; a run's end reaches the service through it. */
private fun pumpUntil(what: String, done: () -> Boolean) {
    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
    while (!done()) {
        check(System.nanoTime() < deadline) { "service test boundary timed out: $what" }
        Handler.pending.poll(10, TimeUnit.MILLISECONDS)?.run()
    }
}

/** The engine worker's last act, taken off the main queue unrun; nothing else may be queued. */
private fun awaitSessionEnd(): Runnable =
    checkNotNull(Handler.pending.poll(5, TimeUnit.SECONDS)) { "the engine worker never handed over its run's end" }

/** Waits for the engine worker to finish its tail, without running anything on the main queue. */
private fun joinEngineWorker() {
    for (worker in Thread.getAllStackTraces().keys.filter { it.name == "dsd-neo-engine" }) {
        worker.join(5000)
        check(!worker.isAlive) { "the engine worker did not finish" }
    }
}

private fun newService(): DecoderService {
    DsdNative.prepareRun()
    shade.clear()
    return DecoderService().also { it.onCreate() }
}

private fun settle(service: DecoderService) {
    check(DecoderService.stateName() == "IDLE")
    check(service.power.created.none { it.isHeld }) { "a completed run must release its wake lock" }
    Handler.pending.clear()
    Handler.timeouts.clear()
}

private fun stopIntent(cause: StopCause? = StopCause.USER): Intent =
    Intent().setAction(DecoderService.ACTION_STOP).also {
        cause?.let { cause -> it.putExtra(DecoderService.EXTRA_STOP_CAUSE, cause.wire) }
    }

private fun finish(service: DecoderService) {
    service.beforeForeground = null
    service.beforeStopSelf = null
    val stopped = service.stoppedIds.size
    DsdNative.finishRun.countDown()
    pumpUntil("the run's end") { service.stoppedIds.size > stopped }
    service.onDestroy()
    settle(service)
}

private fun withRunningService(test: (DecoderService) -> Unit) {
    val service = newService()
    start(service)
    try {
        test(service)
    } finally {
        finish(service)
    }
}

private fun stopDoesNotWaitForIntentDelivery() = withRunningService { service ->
    DecoderService.stopDecoder(service)
    check(DsdNative.stops == listOf(true)) { "Stop must reach native code before any service callback" }
    check(DecoderService.stateName() == "STOPPING")
    check(service.intents.size == 1) { "notification bookkeeping is still queued" }
    val queued = service.intents.peek()
    check(queued.getLongExtra(STOP_SESSION, 0) == JSONObject(DecoderService.lifecycleStatus()).optLong("sessionId"))
}

private fun rejectedDispatchStillCancelsTheRun() {
    for (failure in listOf(IllegalStateException("background restriction"), SecurityException("refused"))) {
        withRunningService { service ->
            service.dispatchFailure = failure
            DecoderService.stopDecoder(service)
            check(DsdNative.stops == listOf(true))
            check(DecoderService.stateName() == "STOPPING")
            check(DsdNative.diagnostics.any { it.contains("dispatch failed") && it.contains(failure.javaClass.simpleName) })
        }
    }
    withRunningService { service ->
        service.dispatchReturnsNull = true
        DecoderService.stopDecoder(service)
        check(DsdNative.stops == listOf(true))
        check(DsdNative.diagnostics.any { it.contains("no component") })
    }
}

private fun aMissingActivityStillAllowsCancellation() = withRunningService { _ ->
    // Reflection keeps this case runnable against the previous non-null signature as well.
    DecoderService::class.java.getMethod("stopDecoder", Context::class.java).invoke(null, null)
    check(DsdNative.stops == listOf(true))
    check(DecoderService.stateName() == "STOPPING")
    check(DsdNative.diagnostics.any { it.contains("no Android context") })
}

private fun notificationStopPrecedesNotificationWork() = withRunningService { service ->
    service.beforeForeground = {
        check(DsdNative.stops == listOf(true)) { "notification binder work must not precede nativeStop" }
    }
    deliver(service, stopIntent())
    check(DecoderService.stateName() == "STOPPING")
}

private fun removingTheTaskStopsWithoutActivityDestruction() = withRunningService { service ->
    service.onTaskRemoved(Intent())
    check(DsdNative.stops == listOf(true)) { "removing Recents must stop even without Activity.onDestroy" }
    check(DecoderService.stateName() == "STOPPING")
}

private fun aUserStopEscalatesAnExistingDrain() = withRunningService { service ->
    deliver(service, stopIntent(null))
    check(DsdNative.stops == listOf(false)) { "an unspecified lifecycle stop still drains" }
    check(DecoderService.stateName() == "STOPPING")
    deliver(service, stopIntent())
    check(DsdNative.stops == listOf(false, true)) { "the user's Stop must abandon the ongoing drain" }
    // #647: each stop names its cause; the native side keeps the session's first.
    check(DsdNative.stopCauses == listOf("lifecycle", "user")) { "each stop must pass its own cause" }
}

// #786: a roaming switch drains like every stop the user did not ask for, and is no user stop for the generation. The
// user's Stop during its drain abandons the uploads left: the service repeats nativeStop for it with the user's cause.
private fun aSwitchDrainsAndTheUsersStopAbandons() = withRunningService { service ->
    val generation = DecoderService.userStopGeneration()
    DecoderService.stopDecoderForSwitch(service)
    check(DsdNative.stops == listOf(false) && DsdNative.stopCauses == listOf("switch")) {
        "a switch must reach native code at once and drain: ${DsdNative.stops} ${DsdNative.stopCauses}"
    }
    check(DecoderService.stateName() == "STOPPING")
    check(DecoderService.userStopGeneration() == generation) { "a switch is no user stop" }
    val queued = service.intents.remove()
    check(queued.getStringExtra(DecoderService.EXTRA_STOP_CAUSE) == "switch") { "the switch's intent names its cause" }
    check(queued.getLongExtra(STOP_SESSION, 0) == JSONObject(DecoderService.lifecycleStatus()).optLong("sessionId")) {
        "the switch's intent is for the session it stops"
    }
    check(queued.getLongExtra(DecoderService.EXTRA_USER_STOP_GENERATION, 0L) == 0L) { "a switch counts no user stop" }
    deliver(service, queued)
    check(DsdNative.stops == listOf(false, false)) { "the switch's delivery still drains" }
    check(DecoderService.userStopGeneration() == generation) { "the switch's delivery is no user stop" }
    DecoderService.stopDecoder(service)
    check(DsdNative.stops == listOf(false, false, true)) { "the user's Stop must abandon the switch's drain" }
    check(DsdNative.stopCauses.last() == "user") { "the user's Stop names its own cause: ${DsdNative.stopCauses}" }
    check(DecoderService.userStopGeneration() == generation + 1) { "the user's Stop is counted" }
    check(DecoderService.stateName() == "STOPPING")
}

// #786: every user stop request moves the stop generation once, from any source and in any state; nothing else does.
private fun everyUserStopMovesTheGeneration() {
    fun moved(what: String, by: Long, action: () -> Unit) {
        val before = DecoderService.userStopGeneration()
        action()
        val after = DecoderService.userStopGeneration()
        check(after == before + by) { "$what: the generation moved by ${after - before}, expected $by" }
    }
    val idle = newService()
    moved("Stop listening while IDLE", 1) { DecoderService.stopDecoder(idle) }
    moved("its delivery", 0) { deliver(idle, idle.intents.remove()) }
    moved("Stop listening with no Android context", 1) {
        DecoderService::class.java.getMethod("stopDecoder", Context::class.java).invoke(null, null)
    }
    moved("a switch while IDLE", 0) { DecoderService.stopDecoderForSwitch(idle) }
    moved("its delivery", 0) { deliver(idle, idle.intents.remove()) }
    moved("the notification's Stop while IDLE", 1) { deliver(idle, stopIntent()) }
    moved("a stop intent that names no cause", 0) { deliver(idle, stopIntent(null)) }
    moved("an idle teardown", 0) { idle.onDestroy() }
    settle(idle)

    withRunningService { service ->
        moved("the notification's Stop while RUNNING", 1) {
            deliver(service, checkNotNull(shade.shown[NOTIFICATION_ID]).actions.single().intent.intent)
        }
        check(DecoderService.stateName() == "STOPPING")
    }
    withRunningService { service ->
        moved("removing the task from Recents", 1) { service.onTaskRemoved(Intent()) }
    }
    withRunningService { service ->
        moved("Stop listening while RUNNING", 1) { DecoderService.stopDecoder(service) }
        moved("its delivery while STOPPING", 0) { deliver(service, service.intents.remove()) }
        moved("a lifecycle stop", 0) { deliver(service, stopIntent(StopCause.LIFECYCLE)) }
    }
    // While STARTING the stop is ordered behind the start, but counted at once.
    val service = newService()
    DsdNative.configureHook = {
        moved("Stop listening while STARTING", 1) { DecoderService.stopDecoder(service) }
    }
    start(service)
    try {
        moved("its delivery behind the start", 0) { deliver(service, service.intents.remove()) }
        check(DecoderService.stateName() == "STOPPING") { "a manual start's ordered Stop still stops its run" }
    } finally {
        finish(service)
    }
}

// #647: the session's ending and its receiver ride the lifecycle record, for its own session only.
private fun theLifecycleRecordCarriesTheReceiverEnding() = withRunningService { _ ->
    val session = JSONObject(DecoderService.lifecycleStatus()).optLong("sessionId")
    try {
        DsdNative.lifecycle = longArrayOf(session, 1, DsdNative.RUN_PENDING.toLong(), 0, 0, 0, 0, 2, 1)
        var record = JSONObject(DecoderService.lifecycleStatus())
        check(record.optLong("endCause") == 2L && record.optLong("receiverSource") == 1L) {
            "the native ending and receiver must reach the record: $record"
        }
        DsdNative.lifecycle = longArrayOf(session + 1, 1, DsdNative.RUN_PENDING.toLong(), 0, 0, 0, 0, 2, 1)
        record = JSONObject(DecoderService.lifecycleStatus())
        check(record.optLong("endCause") == 0L && record.optLong("receiverSource") == 0L) {
            "another session's ending must not reach this record"
        }
        DsdNative.lifecycle = longArrayOf(session, 1, DsdNative.RUN_PENDING.toLong(), 0, 0, 0, 0)
        record = JSONObject(DecoderService.lifecycleStatus())
        check(record.optLong("endCause") == 0L) { "a record without the fields has no ending" }
        // The UI's acknowledgement of an ending outlives its host; only a newer session moves it.
        val before = record.optLong("endingAcknowledged")
        DecoderService.acknowledgeReceiverEnding(session)
        DecoderService.acknowledgeReceiverEnding(session - 1)
        record = JSONObject(DecoderService.lifecycleStatus())
        check(record.optLong("endingAcknowledged") == maxOf(before, session)) { "the acknowledgement is kept: $record" }
    } finally {
        DsdNative.lifecycle = null
    }
}

private fun aRefusedNativeStopRemainsRetryable() = withRunningService { service ->
    DsdNative.nativeStopCode = -2
    DecoderService.stopDecoder(service)
    check(DecoderService.stateName() == "RUNNING") { "a refused cancellation must not latch STOPPING" }
    check(DsdNative.diagnostics.any { it.contains("nativeStop=-2") })
    DsdNative.nativeStopCode = DsdNative.STATUS_OK
    deliver(service, service.intents.remove())
    check(DecoderService.stateName() == "STOPPING")
}

// #963: the record a stop writes once it has asked the engine to stop says when, on the uptime clock the other host
// records use, so the diagnostics place it against a restart. The refused stop's says when too; no other stop record
// carries a time.
private fun theStopRecordCarriesTheUptime() = withRunningService { service ->
    val session = JSONObject(DecoderService.lifecycleStatus()).optLong("sessionId")
    DsdNative.diagnostics.clear()
    Handler.nowMs += 345
    DecoderService.stopDecoder(service)
    val stamped = DsdNative.diagnostics.filter { " at uptime " in it }
    val expected = "Stop session $session cause=user state=RUNNING nativeStop=0 at uptime ${HostRecordText.uptime(Handler.nowMs)}"
    check(stamped == listOf(expected)) { "${DsdNative.diagnostics}" }
    check(Regex(" at uptime \\d+\\.\\d{3} s$").containsMatchIn(stamped.single())) { stamped.single() }
    // The refused stop's record is stamped the same way, and the stop intent's delivery writes another.
    DsdNative.nativeStopCode = -2
    DsdNative.diagnostics.clear()
    deliver(service, service.intents.remove())
    check(DsdNative.diagnostics.filter { " at uptime " in it } ==
        listOf("Stop session $session cause=user state=STOPPING nativeStop=-2 at uptime ${HostRecordText.uptime(Handler.nowMs)}")) {
        "${DsdNative.diagnostics}"
    }
    DsdNative.nativeStopCode = DsdNative.STATUS_OK
}

private fun aLateStopCannotCancelTheNextRun() {
    val first = newService()
    start(first)
    DecoderService.stopDecoder(first)
    val delayed = first.intents.remove()
    finish(first)
    // The platform creates a new instance for the next start once the last one is destroyed.
    DsdNative.prepareRun()
    val service = DecoderService()
    service.onCreate()
    start(service)
    try {
        deliver(service, delayed)
        check(DsdNative.stops.isEmpty()) { "old session's deferred Stop must not cancel its replacement" }
        check(DecoderService.stateName() == "RUNNING")
        check(DsdNative.diagnostics.any { it.contains("stale stop") })
    } finally {
        finish(service)
    }
}

private fun stopDuringConfigureUsesOrderedDelivery() {
    DsdNative.prepareRun()
    val service = DecoderService()
    service.onCreate()
    DsdNative.configureHook = {
        DecoderService.stopDecoder(service)
        check(DsdNative.stops.isEmpty()) { "configure can still reset the native stop flags" }
        check(DecoderService.stateName() == "STARTING")
    }
    start(service)
    try {
        deliver(service, service.intents.remove())
        check(DsdNative.stops == listOf(true))
        check(DecoderService.stateName() == "STOPPING")
    } finally {
        finish(service)
    }
}

private fun stopBeforeStartDeliveryStillStopsThatStart() {
    DsdNative.prepareRun()
    val service = DecoderService()
    service.onCreate()
    DecoderService.startDecoder(service, emptyArray())
    DecoderService.stopDecoder(service)
    check(DsdNative.stops.isEmpty())
    deliver(service, service.intents.remove())
    await(DsdNative.enteredRun)
    try {
        deliver(service, service.intents.remove())
        check(DsdNative.stops == listOf(true))
        check(DecoderService.stateName() == "STOPPING")
    } finally {
        finish(service)
    }
}

// The old run's end waits on the main queue behind a START, which the main thread handles first.
private fun completedRunKeepsItsOwnStopId() {
    val service = newService()
    val oldStart = start(service)
    Handler.drain()
    DsdNative.finishRun.countDown()
    val oldEnd = awaitSessionEnd()
    DsdNative.prepareRun()
    val newStart = start(service)
    service.beforeStopSelf = { id -> check(id == oldStart) }
    try {
        oldEnd.run()
        check(service.stoppedIds.toList() == listOf(oldStart)) { "the old run's end must stop with its own id" }
        check(newStart > oldStart)
        check(DsdNative.stops.isEmpty())
        check(DecoderService.stateName() == "RUNNING")
        // The newer run owns the service again: its notification and polling stay.
        check(service.foreground && shade.shown.containsKey(NOTIFICATION_ID)) {
            "the old run's end took the new run's notification"
        }
        check(NOTIFICATION_ID !in shade.cancels)
        check(Handler.pending.isNotEmpty() || Handler.timeouts.isNotEmpty()) { "the new run's polling was removed" }
    } finally {
        finish(service)
    }
}

private fun aStartInNotificationWorkCannotLendItsIdToTheOldRun() {
    val service = newService()
    val oldStart = start(service)
    Handler.drain()
    var oldEnd: Runnable? = null
    service.beforeForeground = {
        // A new START has entered onStartCommand, but not reached its start decision.
        // Let the previous engine finish while notification promotion is in progress.
        DsdNative.finishRun.countDown()
        oldEnd = awaitSessionEnd()
        DsdNative.prepareRun()
    }
    start(service)
    try {
        // The main thread reaches the old run's end once the START has returned.
        checkNotNull(oldEnd).run()
        check(service.stoppedIds.toList() == listOf(oldStart)) { "completion must not borrow the arriving start's id" }
        check(DecoderService.stateName() == "RUNNING")
    } finally {
        finish(service)
    }
}

// #782 (F9): a run ends on a slow phone. The engine returns while a status tick is already due on the main queue;
// stopSelf() takes the foreground notification down at once; whatever is queued runs; onDestroy() comes later. A tick
// that posted in that window left "Stopping..." in the shade with nothing to remove it.
private fun endTheRunBehindAQueuedTick(service: DecoderService) {
    DsdNative.notificationStatus = "status"
    Handler.drain()
    check(Handler.timeouts.isNotEmpty()) { "the first tick re-arms the poll" }
    Handler.nowMs += STATUS_POLL_MS
    Handler.queueDue()
    val posts = shade.posts.size
    DsdNative.finishRun.countDown()
    joinEngineWorker()
    Handler.drain()
    check(service.stoppedIds.isNotEmpty()) { "the run's end must stop the service" }
    check(!service.foreground)
    service.onDestroy()
    Handler.drain()
    check(shade.shown.isEmpty()) { "a notification outlived the session" }
    check(shade.posts.size == posts) { "nothing may post once the run has ended" }
}

private fun aRunThatEndsLeavesNoNotification() {
    val service = newService()
    start(service)
    endTheRunBehindAQueuedTick(service)
    settle(service)
}

private fun aFailedOpenLeavesNoNotification() {
    val service = newService()
    // The receiver opens inside nativeRun, so a device that fails to open ends the run with a failure.
    DsdNative.runCode = -1
    start(service)
    endTheRunBehindAQueuedTick(service)
    check(JSONObject(DecoderService.lifecycleStatus()).optLong("reason") == DsdNative.RUN_FAILED.toLong())
    settle(service)
}

private fun aFailedOrRefusedStartLeavesNoNotification() {
    val refusals = listOf(
        "configure failure" to { service: DecoderService ->
            DsdNative.configureCode = -3
            deliver(service, Intent().setAction(DecoderService.ACTION_START))
        },
        // A one-shot configuration (help and the like) that ends without a session.
        "configuration exit" to { service: DecoderService ->
            DsdNative.configureCode = DsdNative.STATUS_CONFIG_EXIT
            deliver(service, Intent().setAction(DecoderService.ACTION_START))
        },
        "nativeInit failure" to { service: DecoderService ->
            DsdNative.initCode = -2
            deliver(service, Intent().setAction(DecoderService.ACTION_START))
        },
        "stop with nothing running" to { service: DecoderService ->
            deliver(service, Intent().setAction(DecoderService.ACTION_STOP))
        },
        "unrecognised action" to { service: DecoderService -> deliver(service, Intent().setAction("unknown")) },
    )
    for ((what, refuse) in refusals) {
        val service = newService()
        val id = refuse(service)
        Handler.drain()
        check(service.stoppedIds.toList() == listOf(id)) { "$what: the service must stop against its start" }
        check(!service.foreground) { "$what: the service stayed in the foreground" }
        service.onDestroy()
        Handler.drain()
        check(shade.shown.isEmpty()) { "$what: a notification outlived the start" }
        settle(service)
    }
}

// The Activity's stopService() destroys the service while it runs. The platform drops the foreground first, so the
// "Stopping..." that onDestroy() posts on its way out must not stay behind it.
private fun aServiceDestroyedWhileRunningLeavesNoNotification() {
    val service = newService()
    start(service)
    DsdNative.stopHook = { DsdNative.finishRun.countDown() }
    service.bringDown()
    service.onDestroy()
    // The released run can end before onDestroy() looks for its thread, which then has nothing to join: its session
    // end still reaches the main queue, and must not land in the next case's.
    joinEngineWorker()
    Handler.drain()
    check(DsdNative.stops == listOf(false)) { "a destroyed service drains its run" }
    check(shade.shown.isEmpty()) { "onDestroy() left a notification behind" }
    settle(service)
}

// A join that timed out destroyed the instance that started the run. A START then created a replacement, which the
// still-STOPPING run left in the foreground with no poll. Only its own stopSelf() can stop it.
private fun aReplacementInstanceGetsTheEndOfTheRunItFronts() {
    val old = newService()
    start(old)
    DecoderService.stopDecoder(old)
    deliver(old, old.intents.remove())
    old.bringDown()
    old.onDestroy()
    check(DecoderService.stateName() == "STOPPING") { "the engine is still draining" }
    val replacement = DecoderService()
    replacement.onCreate()
    val id = deliver(replacement, Intent().setAction(DecoderService.ACTION_START))
    check(replacement.foreground && Handler.pending.isEmpty() && Handler.timeouts.isEmpty())
    DsdNative.finishRun.countDown()
    joinEngineWorker()
    Handler.drain()
    check(replacement.stoppedIds.toList() == listOf(id)) { "the run's end must stop the instance that fronts it" }
    check(old.stoppedIds.isEmpty()) { "the destroyed instance has nothing left to stop" }
    check(!replacement.foreground && shade.shown.isEmpty())
    replacement.onDestroy()
    check(shade.shown.isEmpty())
    settle(replacement)
}

// A START refused because a run is RUNNING is not that run's end.
private fun aDuplicateStartKeepsTheRunningNotification() = withRunningService { service ->
    DsdNative.notificationStatus = "status"
    Handler.drain()
    val cancels = shade.cancels.size
    deliver(service, Intent().setAction(DecoderService.ACTION_START))
    check(DecoderService.stateName() == "RUNNING")
    check(service.foreground && shade.shown.containsKey(NOTIFICATION_ID)) {
        "the running session lost its notification"
    }
    check(shade.cancels.size == cancels && service.stoppedIds.isEmpty())
    check(JSONObject(DecoderService.lifecycleStatus()).optLong("reason") == DsdNative.RUN_PENDING.toLong())
    Handler.drain()
    check(Handler.timeouts.isNotEmpty()) { "the running session's polling must go on" }
}

/** A v4 record with one active encrypted DMR group call on slot 0 leading, its algorithm and key ID as given. */
private fun encryptedCallRecord(algid: String, kid: String): String = listOf(
    "v4", "DMR", "1", "0", "0", "0", "0", "0", "0", "0", "0",
    "2", "Dispatch", "4101", "7001", "4101", "1", algid, kid, "1500", "0", "0", "2", "Dispatch", "DMR",
    "0", "", "", "", "0", "0", "0", "0", "0", "0", "0", "0", "", "",
).joinToString("\t")

/** The notification's collapsed line and expanded text, apart, after the status poll renders @p record. */
private fun layoutsFor(record: String): Pair<String, String> {
    DsdNative.notificationStatus = record
    Handler.nowMs += STATUS_POLL_MS
    Handler.queueDue()
    Handler.drain()
    val shown = checkNotNull(shade.shown[NOTIFICATION_ID]) { "no notification for $record" }
    return Pair(checkNotNull(shown.text) { "no collapsed line" }, checkNotNull(shown.bigText) { "no expanded text" })
}

// Issues #995 and #1063: the crypto words each layout shows, the collapsed line and the expanded text alike. The
// algorithm shows without a key ID the call never named (kid -1, never "KID FFFFFFFF"); a key ID the call named shows
// though no algorithm is known; a named 0 is "KID 0000", and the poll that brings it re-posts the notification.
private fun theNotificationShowsOnlyANamedKeyId() = withRunningService {
    val encrypted = "resource-${R.string.notif_encrypted}"
    val alg = "resource-${R.string.notif_alg}("
    val kid = "resource-${R.string.notif_kid}("
    for (layout in layoutsFor(encryptedCallRecord("33", "-1")).toList()) {
        check(encrypted in layout && "${alg}21)" in layout) { layout }
        check(kid !in layout) { "a key ID no message named was shown: $layout" }
    }
    for (layout in layoutsFor(encryptedCallRecord("0", "258")).toList()) {
        check(encrypted in layout && "${kid}0102)" in layout) { layout }
        check(alg !in layout) { "an unknown algorithm was shown: $layout" }
    }
    layoutsFor(encryptedCallRecord("33", "-1"))
    val posts = shade.posts.size
    for (layout in layoutsFor(encryptedCallRecord("33", "0")).toList()) {
        check("${alg}21)" in layout && "${kid}0000)" in layout) { layout }
    }
    check(shade.posts.size > posts) { "a key ID named 0 changed the notification but did not re-post it" }
}

// Each intent is logged as it arrives, with how long it took when its sender stamped it.
private fun receiptsLogTheDelayOfDirectSenders() {
    val service = newService()
    DecoderService.startDecoder(service, emptyArray())
    Handler.nowMs += 40
    val startId = deliver(service, service.intents.remove())
    await(DsdNative.enteredRun)
    val log = DsdNative.diagnostics
    check("service: received START id=$startId state=IDLE delay=40 ms" in log) { log }
    DecoderService.stopDecoder(service)
    Handler.nowMs += 250
    val stopId = deliver(service, service.intents.remove())
    check("service: received STOP id=$stopId state=STOPPING delay=250 ms" in log) { log }
    finish(service)
}

// The notification's Stop is an immutable PendingIntent built once: it has no send time, however old it is.
private fun anAgedNotificationStopLogsNoDelay() = withRunningService { service ->
    val stop = checkNotNull(shade.shown[NOTIFICATION_ID]).actions.single().intent.intent
    Handler.nowMs += 60_000
    DsdNative.diagnostics.clear()
    val id = deliver(service, stop)
    val log = DsdNative.diagnostics
    check("service: received STOP id=$id state=RUNNING delay unavailable" in log) { log }
    check(log.none { "delay=" in it }) { "a PendingIntent has no send time: $log" }
    check(DecoderService.stateName() == "STOPPING")
}

private fun aStopThatFindsNothingRunningIsLogged() {
    val service = newService()
    DecoderService.stopDecoder(service)
    val log = DsdNative.diagnostics
    check(log.any { it.startsWith("Stop session ") && it.endsWith("cause=user state=IDLE: no run to cancel") }) { log }
    val id = deliver(service, service.intents.remove())
    check(log.any { it.startsWith("service: received STOP id=$id state=IDLE delay=") }) { log }
    // The service's own teardown at IDLE, which follows every session end, is no stop anybody asked for.
    service.onDestroy()
    check(log.none { "cause=lifecycle" in it }) { "an idle teardown logged a stop: $log" }
    settle(service)
}

// The acquire is a binder call; the Qt thread's lifecycle reads and stops must not wait behind it.
private fun aSlowWakeLockAcquireBlocksNoLockReader() {
    val service = newService()
    val acquiring = CountDownLatch(1)
    val acquired = CountDownLatch(1)
    service.power.acquireHook = {
        acquiring.countDown()
        // Held until the test lets go, however long the reader below takes to be scheduled.
        check(acquired.await(30, TimeUnit.SECONDS)) { "the test never released the wake-lock acquire" }
    }
    val startId = nextStartId++
    val starter = Thread { service.deliver(Intent().setAction(DecoderService.ACTION_START), startId) }
    starter.start()
    try {
        await(acquiring)
        val read = CountDownLatch(1)
        Thread {
            DecoderService.lifecycleStatus()
            DecoderService.stopDecoder(service)
            read.countDown()
        }.start()
        // A blocked reader never finishes; the bound only has to outlast a loaded runner's scheduling (#782 gate r2 H5).
        check(read.await(10, TimeUnit.SECONDS)) { "a wake-lock acquire blocked lifecycleStatus() or stopDecoder()" }
        // A stop while STARTING is not lost: the intent it sends cancels the run once the start has published it.
        check(DsdNative.diagnostics.any { it.endsWith("cause=user state=STARTING: deferred to the stop intent ordered behind its start") }) {
            DsdNative.diagnostics
        }
    } finally {
        acquired.countDown()
        starter.join(5000)
        service.power.acquireHook = null
    }
    await(DsdNative.enteredRun)
    check(DecoderService.stateName() == "RUNNING")
    check(service.power.created.single().isHeld) { "the run holds its wake lock" }
    deliver(service, service.intents.remove())
    check(DecoderService.stateName() == "STOPPING") { "the stop sent during the acquire still stops the run" }
    finish(service)
}

fun main(args: Array<String>) {
    val tests = linkedMapOf<String, () -> Unit>(
        "direct" to ::stopDoesNotWaitForIntentDelivery,
        "dispatch_failure" to ::rejectedDispatchStillCancelsTheRun,
        "no_activity" to ::aMissingActivityStillAllowsCancellation,
        "notification" to ::notificationStopPrecedesNotificationWork,
        "task_removed" to ::removingTheTaskStopsWithoutActivityDestruction,
        "drain" to ::aUserStopEscalatesAnExistingDrain,
        "switch_drain" to ::aSwitchDrainsAndTheUsersStopAbandons,
        "stop_generation" to ::everyUserStopMovesTheGeneration,
        "receiver_ending" to ::theLifecycleRecordCarriesTheReceiverEnding,
        "native_failure" to ::aRefusedNativeStopRemainsRetryable,
        "stop_record_uptime" to ::theStopRecordCarriesTheUptime,
        "stale" to ::aLateStopCannotCancelTheNextRun,
        "configure" to ::stopDuringConfigureUsesOrderedDelivery,
        "pending_start" to ::stopBeforeStartDeliveryStillStopsThatStart,
        "completion" to ::completedRunKeepsItsOwnStopId,
        "arriving_start" to ::aStartInNotificationWorkCannotLendItsIdToTheOldRun,
        "end_notification" to ::aRunThatEndsLeavesNoNotification,
        "failed_open_notification" to ::aFailedOpenLeavesNoNotification,
        "refused_start_notification" to ::aFailedOrRefusedStartLeavesNoNotification,
        "destroyed_notification" to ::aServiceDestroyedWhileRunningLeavesNoNotification,
        "replacement" to ::aReplacementInstanceGetsTheEndOfTheRunItFronts,
        "duplicate_start" to ::aDuplicateStartKeepsTheRunningNotification,
        "crypto_text" to ::theNotificationShowsOnlyANamedKeyId,
        "receipt_delay" to ::receiptsLogTheDelayOfDirectSenders,
        "receipt_pending_intent" to ::anAgedNotificationStopLogsNoDelay,
        "receipt_idle_stop" to ::aStopThatFindsNothingRunningIsLogged,
        "wake_lock" to ::aSlowWakeLockAcquireBlocksNoLockReader
    )
    for ((name, test) in tests) {
        if (args.isNotEmpty() && name !in args) continue
        test()
        println("DecoderServiceStopTest: $name OK")
    }
}
