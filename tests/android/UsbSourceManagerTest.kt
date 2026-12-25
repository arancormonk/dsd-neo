// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import androidx.core.content.ContextCompat
import java.io.File
import java.net.URLClassLoader
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.TimeUnit
import org.json.JSONObject

// The production UsbSourceManager against a scripted bus: the test plugs, unplugs, grants and answers prompts, and
// reads back what the host's poll would. The manager is a process-wide object, so each case runs in a class loader
// of its own (see main) and starts from a fresh manager, tracker, clock and engine.

private const val RTL_A = "/dev/bus/usb/001/002"
private const val RTL_B = "/dev/bus/usb/001/003"
private const val AIRSPY_A = "/dev/bus/usb/001/004"
private const val AIRSPY_B = "/dev/bus/usb/001/005"
private const val SERIAL = "26A464DC"

private fun rtl(name: String = RTL_A) = UsbDevice(name, 0x0bda, 0x2838, "00000001", "RTL2838UHIDIR")

private fun airspy(name: String = AIRSPY_A, serial: String = SERIAL) = UsbDevice(name, 0x1d50, 0x60a1, serial, "AIRSPY")

// One per case: the manager registers its receiver once, on the first context it sees. [storage] is the app-private
// directory, one a "previous process" wrote to; [present] is on the bus, permitted, before the process starts.
private class Rig(
    storage: File? = null,
    present: List<UsbDevice> = emptyList(),
    storageExecutor: Executor? = null,
    loadWaitMs: Long = 1000L,
) {
    val context = Context()
    val usb: UsbManager get() = context.usb

    init {
        // This thread is the main thread: broadcasts and the service's start run here, and the Qt thread's requests
        // wait in Handler.pending until drain().
        Looper.mainThread = Thread.currentThread()
        // The obligations' storage thread runs its reads and writes inline, so each case sees them at once.
        UsbSourceManager.storageExecutor = storageExecutor ?: Executor { it.run() }
        UsbSourceManager.resetObligationsLoadWaitMs = loadWaitMs
        storage?.let { context.noBackupFilesDir = it }
        for (device in present) {
            usb.plug(device)
            usb.granted += device.deviceName
        }
        UsbSourceManager.initializeAttachments(context)
    }

    fun plug(device: UsbDevice) {
        usb.plug(device)
        context.broadcast(Intent(UsbManager.ACTION_USB_DEVICE_ATTACHED).putExtra(UsbManager.EXTRA_DEVICE, device))
    }

    fun unplug(device: UsbDevice) {
        usb.unplug(device.deviceName)
        context.broadcast(Intent(UsbManager.ACTION_USB_DEVICE_DETACHED).putExtra(UsbManager.EXTRA_DEVICE, device))
    }

    fun prompt(index: Int): Pair<UsbDevice, PendingIntent> {
        check(index < usb.prompts.size) { "expected prompt $index, saw ${usb.prompts.size}" }
        return usb.prompts[index]
    }

    /** The framework's reply to prompt [index]: its intent, with the device and the answer added. */
    fun answer(index: Int, granted: Boolean) {
        val (device, intent) = prompt(index)
        if (granted) usb.granted += device.deviceName
        context.broadcast(
            intent.intent.copy().putExtra(UsbManager.EXTRA_DEVICE, device).putExtra(UsbManager.EXTRA_PERMISSION_GRANTED, granted)
        )
    }

    fun connect(device: UsbDevice) {
        plug(device)
        usb.granted += device.deviceName
        UsbSourceManager.requestAccessForSource(context, UsbReceiverKind.sourceOf(device.vendorId, device.productId), "")
        check(record().optBoolean("ready")) { "the receiver connects: ${record()}" }
    }

    /**
     * The service's take of [source] for a new session, as DecoderService.startDecoding() makes it, with the RTL-SDR
     * [serial] its arguments name.
     */
    fun take(source: String = "usb", serial: String = "") = UsbSourceManager.takeForSession(context, source, serial)

    /** Runs what other threads posted to the main thread. */
    fun drain() = Handler.drain()

    fun record() = JSONObject(UsbSourceManager.deviceStatus())
    fun text() = record().optString("text")
    fun kind() = record().optString("kind")
}

// #647 B9: one PendingIntent identity per request, its generation carried back; only its own answer counts.
private fun eachPromptHasItsOwnIdentity() {
    val rig = Rig()
    rig.plug(rtl())
    UsbSourceManager.requestAccess(rig.context)
    val (_, first) = rig.prompt(0)
    check(first.requestCode == 1 && first.intent.getIntExtra("io.github.arancormonk.dsdneo.extra.USB_REQUEST_GENERATION", 0) == 1) {
        "the first prompt is generation 1, as request code and extra"
    }
    check(first.flags and PendingIntent.FLAG_UPDATE_CURRENT == 0) { "no prompt rewrites another's extras" }
    check(first.flags and PendingIntent.FLAG_CANCEL_CURRENT != 0 && first.flags and PendingIntent.FLAG_MUTABLE != 0)
    check(rig.record().optBoolean("pending") && rig.record().optString("requestedSource") == "usb")
    UsbSourceManager.requestAccess(rig.context)
    check(rig.usb.prompts.size == 1) { "a prompt inside its wait is not repeated" }
    // A reply that names another generation (a replay, or an old dialog) is not this request's answer.
    val forged = first.intent.copy().putExtra("io.github.arancormonk.dsdneo.extra.USB_REQUEST_GENERATION", 7)
    rig.usb.granted += RTL_A
    rig.context.broadcast(forged.putExtra(UsbManager.EXTRA_DEVICE, rtl()).putExtra(UsbManager.EXTRA_PERMISSION_GRANTED, true))
    check(!rig.record().optBoolean("ready") && rig.record().optBoolean("pending")) { "another generation's reply is ignored" }
    rig.answer(0, granted = true)
    check(rig.record().optBoolean("ready") && !rig.record().optBoolean("pending")) { "the prompt's own answer opens it" }
}

// #647 B9: no answer for 60 s retires the prompt on the poll alone; a late reply then changes nothing.
private fun anUnansweredPromptExpiresOnThePoll() {
    val rig = Rig()
    rig.plug(rtl())
    UsbSourceManager.requestAccess(rig.context)
    SystemClock.nowMs += UsbRequestState.TIMEOUT_MS - 1
    check(rig.record().optBoolean("pending"))
    SystemClock.nowMs += 1
    val record = rig.record()
    check(!record.optBoolean("pending") && record.optString("text") == "No answer to the permission request") { "$record" }
    check(record.optString("kind") == "") { "an expiry is no device failure" }
    check(rig.usb.prompts.size == 1) { "expiry never prompts again" }
    rig.answer(0, granted = true)
    check(!rig.record().optBoolean("ready")) { "a reply after expiry is ignored" }
    UsbSourceManager.requestAccess(rig.context)
    check(rig.usb.prompts.size == 1) { "the device is now permitted, so Connect opens it without a prompt" }
    check(rig.record().optBoolean("ready"))
}

// #647 B9: unplugging the requested device before it opens retires its prompt and says so; a re-plug prompts at once.
private fun aDetachRetiresThePromptAndAReplugAsksAgain() {
    val rig = Rig()
    val first = rtl(RTL_A)
    rig.plug(first)
    UsbSourceManager.requestAccess(rig.context)
    rig.unplug(first)
    check(!rig.record().optBoolean("pending")) { "the detach retires the prompt" }
    check(rig.text() == "Device detached: RTL2838UHIDIR" && rig.kind() == "detached") { "the detach says so: ${rig.record()}" }
    check(DsdNative.stopCauses.isEmpty()) { "an unopened device's detach stops nothing" }
    rig.plug(rtl(RTL_B))
    UsbSourceManager.requestAccess(rig.context)
    check(rig.usb.prompts.size == 2) { "Connect prompts for the re-plugged device at once" }
    check(rig.prompt(1).second.requestCode == 2) { "as a new request" }
    rig.answer(0, granted = true)
    check(!rig.record().optBoolean("ready")) { "the old prompt's late answer is ignored" }
    rig.answer(1, granted = true)
    check(rig.record().optBoolean("ready") && rig.text() == "Ready: RTL2838UHIDIR")
}

// #647: a granted Airspy with another serial moves the request on to the next Airspy, as the same request.
private fun theSerialSearchHopsWithinItsRequest() {
    val rig = Rig()
    rig.plug(airspy(AIRSPY_A, "0000000000000001"))
    rig.plug(airspy(AIRSPY_B, SERIAL))
    UsbSourceManager.requestAccessForSource(rig.context, "airspy", SERIAL)
    check(rig.prompt(0).first.deviceName == AIRSPY_A) { "the first unpermitted Airspy is asked first" }
    rig.answer(0, granted = true)
    check(rig.usb.prompts.size == 2 && rig.prompt(1).first.deviceName == AIRSPY_B) { "the search moves to the next Airspy" }
    check(rig.prompt(1).second.requestCode == rig.prompt(0).second.requestCode) { "the hop keeps the request's generation" }
    check(rig.record().optBoolean("pending") && !rig.record().optBoolean("ready"))
    rig.answer(0, granted = true)
    check(!rig.record().optBoolean("ready") && rig.usb.prompts.size == 2) { "a repeated answer for the first Airspy is ignored" }
    rig.answer(1, granted = true)
    val record = rig.record()
    check(record.optBoolean("ready") && record.optString("serial") == SERIAL) { "the requested Airspy connects: $record" }
    check(DsdNative.airspyFd >= 0)
}

// #647 B2: an attach replaces the diagnostic only for the receiver the request waits for, never a live connection's.
private fun anAttachReportsOnlyWhatTheRequestWaitsFor() {
    val rig = Rig()
    rig.plug(rtl(RTL_A))
    check(rig.text() == "RTL2838UHIDIR attached" && rig.kind() == "") { "with no request, any receiver reports: ${rig.record()}" }
    UsbSourceManager.requestAccessForSource(rig.context, "airspy", SERIAL)
    check(rig.text() == "Requested Airspy serial not found" && rig.kind() == "detached")
    rig.plug(rtl(RTL_B))
    check(rig.text() == "Requested Airspy serial not found" && rig.kind() == "detached") { "an RTL attach keeps the Airspy diagnostic" }
    rig.plug(airspy(AIRSPY_A, SERIAL))
    check(rig.text() == "Requested Airspy serial not found") { "an Airspy whose serial cannot be read yet keeps it too" }
    // The edges are still recorded for auto-start, whatever the diagnostic says.
    check(UsbSourceManager.takeAttachment() == "airspy:$AIRSPY_A") { "the newest attachment, with its kind" }
}

private fun attachIntent(device: UsbDevice) =
    Intent(UsbManager.ACTION_USB_DEVICE_ATTACHED).putExtra(UsbManager.EXTRA_DEVICE, device)

// #924: the attach edge carries the receiver's serial when the app may read it at the attach (the system's "open
// dsd-neo for this device" dialog grants permission), an Airspy's as the broker matches it; without permission, none.
private fun theAttachEdgeCarriesAReadableSerial() {
    val rig = Rig()
    rig.plug(rtl(RTL_A))
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_A") { "no permission, no serial" }
    val allowed = rtlB()
    rig.usb.plug(allowed)
    rig.usb.granted += RTL_B
    rig.context.broadcast(attachIntent(allowed))
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_B:$RTL_SERIAL_B") { "permitted at the attach, its serial" }
    val airspy = airspy(AIRSPY_A, "AIRSPY SN:00000000$SERIAL")
    rig.usb.plug(airspy)
    rig.usb.granted += AIRSPY_A
    rig.context.broadcast(attachIntent(airspy))
    check(UsbSourceManager.takeAttachment() == "airspy:$AIRSPY_A:00000000$SERIAL") { "an Airspy's last 16 characters" }
    check(UsbSourceManager.takeAttachment() == "") { "taken once" }
}

// #924: the serial is not part of the edge's identity. A repeat of the pending edge (the broadcast, then the launch
// intent once the dialog granted permission) adds the serial it can read and is still no new edge; the newest edge
// wins with its own serial or none; a detach drops the edge's serial with it, and a replug starts without one.
private fun theAttachSerialIsNotTheEdgesIdentity() {
    val rig = Rig()
    val device = rtl(RTL_A)
    rig.plug(device)
    rig.usb.granted += RTL_A
    UsbSourceManager.reportAttachment(rig.context, attachIntent(device))
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_A:00000001") { "the repeat adds the serial it reads" }
    UsbSourceManager.reportAttachment(rig.context, attachIntent(device))
    check(UsbSourceManager.takeAttachment() == "") { "a repeat after the take is no new edge" }

    val superseded = rtlB()
    rig.usb.plug(superseded)
    rig.usb.granted += RTL_B
    rig.context.broadcast(attachIntent(superseded))
    val other = rtlWith(RTL_C, "00000003")
    rig.plug(other)
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_C") { "the newest edge wins, with no serial of another's" }

    rig.unplug(device)
    rig.usb.granted -= RTL_A
    rig.plug(rtl(RTL_A))
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_A") { "a replug is a new edge, its serial unread" }
    val readable = rtlWith(RTL_C, "00000003")
    rig.unplug(other)
    rig.usb.plug(readable)
    rig.usb.granted += RTL_C
    rig.context.broadcast(attachIntent(readable))
    rig.unplug(readable)
    check(UsbSourceManager.takeAttachment() == "") { "a detached edge goes, its serial with it" }
    rig.usb.granted -= RTL_C
    rig.plug(rtlWith(RTL_C, "00000003"))
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_C") { "and never comes back with a replug" }
}

private fun anAttachClearsTheFailureItAnswers() {
    val rig = Rig()
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    check(rig.text() == "No RTL-SDR attached" && rig.kind() == "detached")
    rig.plug(rtl())
    check(rig.text() == "RTL2838UHIDIR attached" && rig.kind() == "") { "the awaited receiver replaces it, kind and all" }
}

private fun anAttachNeverOverwritesALiveConnection() {
    val rig = Rig()
    rig.connect(rtl(RTL_A))
    rig.plug(rtl(RTL_B))
    check(rig.text() == "Ready: RTL2838UHIDIR" && rig.record().optBoolean("ready")) { "a second dongle leaves the connection's text" }
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_B")
}

// #647 B10: a plain Connect asks for the request already made, its serial included, before the bus.
private fun aPlainConnectFollowsTheRequest() {
    val rig = Rig()
    rig.plug(airspy())
    UsbSourceManager.requestAccess(rig.context)
    check(rig.prompt(0).first.deviceName == AIRSPY_A) { "a fresh install with only an Airspy asks for the Airspy" }
    check(rig.record().optString("requestedSource") == "airspy")
}

private fun aPlainConnectKeepsTheRequestedSerial() {
    val rig = Rig()
    rig.plug(rtl())
    rig.usb.granted += RTL_A
    UsbSourceManager.requestAccessForSource(rig.context, "airspy", SERIAL)
    UsbSourceManager.requestAccess(rig.context)
    check(!rig.record().optBoolean("ready") && rig.usb.prompts.isEmpty()) { "Connect never opens the RTL-SDR instead" }
    check(rig.text() == "Requested Airspy serial not found" && rig.record().optString("requestedSerial") == SERIAL)
}

// A request that names no serial opens a receiver the app may already use before it prompts for another, whatever the
// bus order: B is listed first and not permitted, A is permitted. Both receiver kinds.
private fun aPlainRequestOpensAPermittedReceiverFirst(source: String) {
    val rig = Rig()
    val (first, second) =
        if (source == "airspy") airspy(AIRSPY_B, "0000000000000002") to airspy(AIRSPY_A) else rtlB() to rtl(RTL_A)
    rig.plug(first)
    rig.plug(second)
    rig.usb.granted += second.deviceName
    UsbSourceManager.requestAccessForSource(rig.context, source, "")
    check(rig.usb.prompts.isEmpty()) { "$source: no prompt while a permitted receiver is attached" }
    val record = rig.record()
    check(record.optBoolean("ready") && record.optString("device") == second.deviceName) {
        "$source: the permitted one opens: $record"
    }
    // A plain Connect asks the same way.
    UsbSourceManager.release()
    UsbSourceManager.requestAccess(rig.context)
    check(rig.usb.prompts.isEmpty() && rig.record().optString("device") == second.deviceName) {
        "$source: Connect opens it too: ${rig.record()}"
    }
}

// With none permitted, the first on the bus is asked for, as before.
private fun aPlainRequestPromptsForTheFirstWhenNonePermitted() {
    val rig = Rig()
    rig.plug(rtlB())
    rig.plug(rtl(RTL_A))
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    check(rig.usb.prompts.size == 1 && rig.prompt(0).first.deviceName == RTL_B) { "the first on the bus is asked for" }
    check(!rig.record().optBoolean("ready") && rig.record().optBoolean("pending"))
}

private fun nothingIsRequestedBeforeTheFirstRequest() {
    val rig = Rig()
    rig.plug(rtl())
    val record = rig.record()
    check(record.optString("requestedSource") == "" && record.optString("requestedSerial") == "" && !record.optBoolean("pending")) {
        "an attach alone requests nothing: $record"
    }
}

// #647 B4, B11: a refused switch is feedback, and the next request that finds the receiver ready rewrites Ready.
private fun aRefusedSwitchIsFeedbackAndReadyIsRewritten() {
    val rig = Rig()
    rig.connect(rtl())
    DsdNative.running = true
    UsbSourceManager.requestAccessForSource(rig.context, "airspy", "")
    check(rig.text() == "Stop the current receiver before switching USB devices" && rig.kind() == "refused") { "${rig.record()}" }
    check(rig.record().optBoolean("ready") && rig.record().optString("source") == "usb") { "the connection stays" }
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    check(rig.text() == "Ready: RTL2838UHIDIR" && rig.kind() == "") { "the ready request rewrites the record: ${rig.record()}" }
    check(rig.record().optString("requestedSource") == "usb")
}

// #647 B8: a detach of the held connection stops the engine only for a session that uses it, and always releases.
// "session" is also the order a detach during a start takes: configure and the detach broadcast both run on the main
// thread, so the detach is handled once configure returned and the native record names the session's receiver.
private fun aDetachStopsOnlyTheSessionThatUsesTheReceiver(owner: String) {
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    DsdNative.sessionUsesLocalReceiver = owner == "session"
    DsdNative.fdInUse = owner == "descriptor"
    rig.unplug(device)
    DsdNative.fdInUse = false
    DsdNative.sessionUsesLocalReceiver = false
    val stops = if (owner == "none") emptyList() else listOf("detached")
    check(DsdNative.stopCauses == stops) { "$owner: stops ${DsdNative.stopCauses}" }
    check(!rig.record().optBoolean("ready") && DsdNative.usbFd == -1) { "$owner: the connection is released either way" }
    check(rig.text() == "Device detached" && rig.kind() == "detached")
    awaitClosed(rig.usb.opened.single(), "$owner: the connection closes once nothing uses it")
}

private fun awaitClosed(connection: UsbDeviceConnection, what: String) {
    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10)
    while (!connection.closed && System.nanoTime() < deadline) Thread.sleep(10)
    check(connection.closed) { what }
}

/**
 * Wait until the deferred close has asked again whether the engine holds a descriptor, twice after this call, so it
 * has seen it held and polled once more (#782 gate r2 H5): a check that the connection is still open then does not
 * depend on how long this thread slept.
 */
private fun awaitHeldRechecked() {
    val target = DsdNative.heldQueries.get() + 2
    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10)
    while (DsdNative.heldQueries.get() < target && System.nanoTime() < deadline) Thread.sleep(5)
    check(DsdNative.heldQueries.get() >= target) { "the deferred close never asked again whether the engine holds it" }
}

// #647: a retained receiver unplugged during an rtl_tcp, UDP or file session is closed at once, not held until that
// session ends (or leaked after the release timeout while it runs on).
private fun aDetachDuringAnotherSessionClosesTheConnection() {
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    DsdNative.running = true
    rig.unplug(device)
    check(DsdNative.stopCauses.isEmpty()) { "the other session keeps running" }
    awaitClosed(rig.usb.opened.single(), "the connection closes while the other session runs")
}

// #647: a session configured for the local receiver is stopped by the detach, and its connection stays open while the
// engine holds the descriptor. #782: only the descriptor itself counts. The detach cleared the slot first, so a session
// that has not taken it yet never will, and its connection closes at once.
private fun aConfiguredSessionKeepsTheConnectionUntilItEnds() {
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    DsdNative.sessionUsesLocalReceiver = true
    val connection = rig.usb.opened.single()
    DsdNative.held = intArrayOf(connection.fileDescriptor, -1)
    rig.unplug(device)
    check(DsdNative.stopCauses == listOf("detached"))
    awaitHeldRechecked()
    check(!connection.closed) { "the connection stays open while the session's engine holds its descriptor" }
    DsdNative.held = intArrayOf(-1, -1)
    awaitClosed(connection, "the connection closes once the engine let go of it")

    // Configured, but the descriptor not taken: nothing can take it now, so the close does not wait for the session.
    val second = rtl(RTL_B)
    rig.connect(second)
    DsdNative.stopCauses.clear()
    rig.unplug(second)
    check(DsdNative.stopCauses == listOf("detached")) { "the configured session is stopped" }
    awaitClosed(rig.usb.opened.last(), "a descriptor nothing holds closes while the session ends")
}

private fun anUnrelatedDetachChangesNothing() {
    val rig = Rig()
    rig.connect(rtl(RTL_A))
    DsdNative.sessionUsesLocalReceiver = true
    val other = rtl(RTL_B)
    rig.plug(other)
    rig.unplug(other)
    check(DsdNative.stopCauses.isEmpty() && rig.record().optBoolean("ready")) { "another dongle's detach leaves the session alone" }
}

// #831 B9: the activity is exported, so any app can start it with a USB_DEVICE_ATTACHED intent whose EXTRA_DEVICE no
// class loader here knows. Reading it throws, on API 33+ past IntentExtras' probe, and that must read as no device extra
// rather than crash the running decoder. ATTACHED and DETACHED are protected broadcasts, so only the system sends them
// to the receiver; the broadcasts below check that its reads of the same extra hold too.
private fun anUnreadableDeviceExtraIsNoDevice(sdk: Int) {
    Build.VERSION.SDK_INT = sdk
    val rig = Rig()
    rig.connect(rtl(RTL_A))
    DsdNative.sessionUsesLocalReceiver = true
    UsbSourceManager.takeAttachment()
    val attach = Intent(UsbManager.ACTION_USB_DEVICE_ATTACHED).putUnreadableExtra(UsbManager.EXTRA_DEVICE)
    UsbSourceManager.reportAttachment(rig.context, attach)
    rig.context.broadcast(attach)
    check(UsbSourceManager.takeAttachment() == "") { "API $sdk: nothing is attached" }
    check(DsdNative.stopCauses.isEmpty() && rig.record().optBoolean("ready")) { "API $sdk: the session goes on" }
    // A detach whose device cannot be read is one with no device extra, which counts as the connected receiver's (the
    // broadcast receiver's rule since #647): it stops the session that uses it, as on main.
    rig.context.broadcast(Intent(UsbManager.ACTION_USB_DEVICE_DETACHED).putUnreadableExtra(UsbManager.EXTRA_DEVICE))
    check(DsdNative.stopCauses == listOf("detached") && !rig.record().optBoolean("ready")) {
        "API $sdk: read as a detach with no device: ${DsdNative.stopCauses}"
    }
}

// Below API 33 the platform registers a receiver exported unless it is told otherwise, and any app could then answer a
// permission prompt. ContextCompat's flag closes that on every API level.
private fun theReceiverIsNeverExported(sdk: Int) {
    Build.VERSION.SDK_INT = sdk
    ContextCompat.compatRegistrations.clear()
    val rig = Rig()
    UsbSourceManager.requestAccess(rig.context)
    check(ContextCompat.compatRegistrations == listOf(ContextCompat.RECEIVER_NOT_EXPORTED)) {
        "API $sdk: registered through ContextCompat, which protects it below 33: ${ContextCompat.compatRegistrations}"
    }
    check(rig.context.receiverFlags == listOf(ContextCompat.RECEIVER_NOT_EXPORTED)) {
        "API $sdk: registered once, not exported: ${rig.context.receiverFlags}"
    }
}

private fun await(latch: CountDownLatch, what: String) {
    check(latch.await(2, TimeUnit.SECONDS)) { what }
}

/** Runs [work] on a thread of its own, as the Qt thread calls the broker; returns it started. */
private fun onAnotherThread(work: () -> Unit): Thread = Thread(work, "qt").also { it.start() }

/** Waits for [thread], which has nothing left to wait on: the bound only turns a hang into a failure. */
private fun finish(thread: Thread, what: String) {
    thread.join(TimeUnit.SECONDS.toMillis(10))
    check(!thread.isAlive) { what }
}

// #782 WP7: each session after the first gets a connection of its own, reopened without a prompt while permission
// holds; the retired one is closed and the new descriptor published before configure.
private fun aSecondSessionGetsAFreshDescriptor() {
    val rig = Rig()
    rig.connect(rtl())
    val first = rig.usb.opened.single()
    val taken = rig.take()
    check(taken.failureKind == "" && taken.device == RTL_A && taken.connection == 1L && taken.epoch == 1L) {
        "the first session takes the connection opened for it: $taken"
    }
    check(rig.usb.opened.size == 1 && DsdNative.usbFd == first.fileDescriptor) { "and opens nothing new" }
    val again = rig.take()
    check(again.failureKind == "" && again.connection == 2L && again.device == RTL_A && again.epoch == 1L) {
        "the second session takes a new connection to the same attachment: $again"
    }
    val second = rig.usb.opened.last()
    check(rig.usb.opened.size == 2 && first.closed && !second.closed) { "the retired connection is closed" }
    check(DsdNative.usbFd == second.fileDescriptor && second.fileDescriptor != first.fileDescriptor) {
        "the new descriptor is published: ${DsdNative.usbFd}"
    }
    check(!DsdNative.resetFirst) { "no reset is asked of a descriptor that owes none" }
    check(rig.usb.prompts.isEmpty()) { "no prompt while permission holds" }
    val record = rig.record()
    check(record.optBoolean("ready") && record.optLong("connection") == 2L && record.optString("device") == RTL_A &&
        record.optLong("epoch") == 1L) { "the broker publishes the new connection: $record" }
    check(rig.take().connection == 3L) { "and every later session reopens again" }
}

// #782 (Task 5 minor 1): the Qt poll reads the broker while a session's reopen runs, between the retired connection's
// close and the new one's publish. It reads the connection that is being replaced, never a receiver that is not ready.
private fun theSwapIsNeverReadAsNotReady() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    val during = mutableListOf<JSONObject>()
    rig.usb.openHook = { during += rig.record() }
    val again = rig.take()
    rig.usb.openHook = null
    check(again.failureKind == "" && again.connection == 2L) { "$again" }
    check(during.size == 1 && rig.usb.opened.first().closed) { "the poll ran with the old connection closed" }
    check(during.single().optBoolean("ready") && during.single().optLong("connection") == 1L) {
        "the swap read as not ready: ${during.single()}"
    }
    check(rig.record().optBoolean("ready") && rig.record().optLong("connection") == 2L) { "then the new connection" }
    // A swap that fails ends not ready, with its kind, as before.
    rig.usb.refuseOpen = true
    rig.usb.openHook = { during += rig.record() }
    check(rig.take().failureKind == UsbSessionTake.USB_OPEN_FAILED)
    rig.usb.openHook = null
    check(during.last().optBoolean("ready")) { "a failing swap is not read as not ready while it runs" }
    check(!rig.record().optBoolean("ready") && rig.kind() == "open_failed") { "${rig.record()}" }
}

// #782 (Task 5 minor 5): the detach broadcast queued behind a start that reopened the receiver runs once the start's
// configure returned, so the native record names the session's receiver: the session is stopped, and the new
// connection stays open until the engine lets go of its descriptor, then closes.
private fun aDetachAfterASuccessfulReopenStopsTheSession() {
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    rig.take()
    check(rig.take().connection == 2L) { "the second session reopened the receiver" }
    val first = rig.usb.opened.first()
    val reopened = rig.usb.opened.last()
    check(first.closed && !reopened.closed && DsdNative.usbFd == reopened.fileDescriptor)
    DsdNative.sessionUsesLocalReceiver = true
    DsdNative.held = intArrayOf(reopened.fileDescriptor, -1)
    rig.unplug(device)
    check(DsdNative.stopCauses == listOf("detached")) { "the session on the reopened receiver is stopped" }
    check(!rig.record().optBoolean("ready") && DsdNative.usbFd == -1) { "the connection is released" }
    awaitHeldRechecked()
    check(!reopened.closed) { "the reopened connection stays open while the engine holds its descriptor" }
    DsdNative.held = intArrayOf(-1, -1)
    DsdNative.sessionUsesLocalReceiver = false
    awaitClosed(reopened, "the reopened connection closes once the engine let go of it")
}

// #782: the device is no longer listed when the start reopens it (its detach broadcast is still queued behind the
// start on the main thread). The start fails as usb_gone, and the broker reads not ready.
private fun aDeviceGoneMidSwapFailsTheStart() {
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    rig.take()
    val old = rig.usb.opened.single()
    rig.usb.unplug(RTL_A)
    val taken = rig.take()
    check(taken.failureKind == UsbSessionTake.USB_GONE) { "the start fails as gone: $taken" }
    check(old.closed && DsdNative.usbFd == -1) { "the retired connection is closed and its slot cleared" }
    check(!rig.record().optBoolean("ready") && rig.kind() == "detached") { "the broker reads not ready: ${rig.record()}" }
    // The queued broadcast then finds no connection and no session to stop.
    rig.context.broadcast(Intent(UsbManager.ACTION_USB_DEVICE_DETACHED).putExtra(UsbManager.EXTRA_DEVICE, device))
    check(DsdNative.stopCauses.isEmpty()) { "nothing is stopped" }
    // A detach that was handled before the start leaves nothing to take: the start goes on, as before.
    check(rig.take().failureKind == "" && rig.take().connection == 0L) { "no connection, nothing to take" }
}

// #782: permission was revoked since the last session. The start fails as usb_permission without prompting; Connect
// then takes the normal request path, which prompts.
private fun aRevokedPermissionFailsTheStart() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    rig.usb.granted.remove(RTL_A)
    val taken = rig.take()
    check(taken.failureKind == UsbSessionTake.USB_PERMISSION) { "the start fails for permission: $taken" }
    check(rig.usb.opened.size == 1 && rig.usb.opened.single().closed) { "nothing is reopened; the old one is closed" }
    check(!rig.record().optBoolean("ready") && rig.kind() == "permission") { "${rig.record()}" }
    check(rig.usb.prompts.isEmpty()) { "the start itself never prompts" }
    UsbSourceManager.requestAccess(rig.context)
    check(rig.usb.prompts.size == 1 && rig.prompt(0).first.deviceName == RTL_A) { "Retry asks for permission again" }
}

// #782: Android cannot open the device again. usb_open_failed, and the broker reads not ready.
private fun aFailedReopenFailsTheStart() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    rig.usb.refuseOpen = true
    val taken = rig.take()
    check(taken.failureKind == UsbSessionTake.USB_OPEN_FAILED) { "$taken" }
    check(!rig.record().optBoolean("ready") && rig.kind() == "open_failed" && DsdNative.usbFd == -1) { "${rig.record()}" }
    rig.usb.refuseOpen = false
    UsbSourceManager.requestAccess(rig.context)
    check(rig.record().optBoolean("ready")) { "Retry opens it again on the normal path" }
}

// #782: the previous session still owns a receiver: the start is refused as still stopping, and nothing is touched.
private fun aStartWhileThePreviousSessionHoldsTheReceiverIsRefused(owner: String) {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    DsdNative.sessionUsesLocalReceiver = owner == "session"
    DsdNative.fdInUse = owner == "descriptor"
    val taken = rig.take()
    check(taken.failureKind == UsbSessionTake.PREVIOUS_STOPPING) { "$owner: $taken" }
    check(rig.usb.opened.size == 1 && !rig.usb.opened.single().closed && rig.record().optBoolean("ready")) {
        "$owner: the connection is left alone"
    }
}

// #782: the Airspy gets the same rule through its own slot.
private fun anAirspySessionGetsAFreshDescriptor() {
    val rig = Rig()
    rig.connect(airspy())
    rig.take("airspy")
    val first = rig.usb.opened.single()
    val again = rig.take("airspy")
    check(again.failureKind == "" && first.closed && DsdNative.airspyFd == rig.usb.opened.last().fileDescriptor) {
        "the Airspy is reopened: $again, fd ${DsdNative.airspyFd}"
    }
    check(DsdNative.usbFd == -1) { "the RTL-SDR slot is not touched" }
    check(rig.take("usb").connection == 0L) { "an RTL-SDR start takes nothing from an Airspy connection" }
}

// #782: a serial-specific request keeps its serial through the reopen, and a different device under the same name is
// not taken for it.
private fun aSerialRequestKeepsItsSerial() {
    val rig = Rig()
    rig.plug(airspy(AIRSPY_A, "0000000000000001"))
    rig.plug(airspy(AIRSPY_B, SERIAL))
    rig.usb.granted += AIRSPY_A
    rig.usb.granted += AIRSPY_B
    UsbSourceManager.requestAccessForSource(rig.context, "airspy", SERIAL)
    rig.take("airspy")
    check(rig.take("airspy").device == AIRSPY_B) { "the requested Airspy is reopened" }
    val record = rig.record()
    check(record.optString("serial") == SERIAL && record.optString("requestedSerial") == SERIAL) {
        "the serial stays the request's: $record"
    }
    // The name now belongs to another Airspy: not the one the request asked for.
    rig.usb.unplug(AIRSPY_B)
    rig.usb.plug(airspy(AIRSPY_B, "0000000000000002"))
    rig.usb.granted += AIRSPY_B
    check(rig.take("airspy").failureKind == UsbSessionTake.USB_GONE) { "another serial under the name is not taken" }
}

// #782: a session configured for the receiver, not yet running, owns it: a switch is refused as during a run.
private fun aConfiguredSessionRefusesASwitch(owner: String) {
    val rig = Rig()
    rig.plug(airspy())
    rig.usb.granted += AIRSPY_A
    rig.connect(rtl())
    DsdNative.running = false
    DsdNative.sessionUsesLocalReceiver = owner == "session"
    DsdNative.fdInUse = owner == "descriptor"
    UsbSourceManager.requestAccessForSource(rig.context, "airspy", "")
    check(rig.kind() == "refused" && rig.record().optString("source") == "usb") { "$owner: ${rig.record()}" }
    check(rig.usb.opened.size == 1 && !rig.usb.opened.single().closed) { "$owner: the connection stays" }
}

// #782 WP4: the Qt thread's requests are run by the broker's owner, in order; switches back and forth leave one open
// connection, the last one asked for, and close the others.
private fun concurrentSwitchesAreSerialized() {
    val rig = Rig()
    rig.plug(rtl())
    rig.plug(airspy())
    rig.usb.granted += RTL_A
    rig.usb.granted += AIRSPY_A
    val qt = onAnotherThread {
        UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
        UsbSourceManager.requestAccessForSource(rig.context, "airspy", "")
        UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    }
    finish(qt, "the Qt thread posts its requests")
    check(rig.usb.opened.isEmpty() && !rig.record().optBoolean("ready")) { "nothing changes off the main thread" }
    rig.drain()
    val record = rig.record()
    check(record.optBoolean("ready") && record.optString("source") == "usb") { "the last request wins: $record" }
    check(rig.usb.opened.size == 3) { "each switch opened its receiver once: ${rig.usb.opened.size}" }
    awaitClosed(rig.usb.opened[0], "the first RTL-SDR connection closes")
    awaitClosed(rig.usb.opened[1], "the Airspy connection closes")
    check(!rig.usb.opened[2].closed && DsdNative.usbFd == rig.usb.opened[2].fileDescriptor && DsdNative.airspyFd == -1) {
        "one connection stays open, published"
    }
}

// #782: a released connection waits only on its own descriptor, never on a later session's flags or descriptor.
private fun aDeferredCloseWaitsOnlyOnItsOwnDescriptor() {
    val rig = Rig()
    val first = rtl(RTL_A)
    rig.connect(first)
    val old = rig.usb.opened.single()
    // A session runs on it: the global flags say a session uses a receiver and a descriptor is wrapped.
    DsdNative.held = intArrayOf(old.fileDescriptor, -1)
    DsdNative.sessionUsesLocalReceiver = true
    DsdNative.fdInUse = true
    rig.unplug(first)
    awaitHeldRechecked()
    check(!old.closed) { "held: the retired connection stays open" }
    // A replacement attaches and a session runs on it, holding its own descriptor; the global flags stay raised
    // throughout, as they would for the new session.
    rig.connect(rtl(RTL_B))
    val replacement = rig.usb.opened.last()
    DsdNative.held = intArrayOf(replacement.fileDescriptor, -1)
    awaitClosed(old, "the retired connection closes once its own descriptor is let go, whatever the new session holds")
    check(!replacement.closed) { "the replacement stays open" }
}

// The connection closes in the engine stub's event list and the records written around them, in order; nothing else.
// A close of an unusable descriptor shows as "close -1".
private val CLOSE_EVENT = Regex("^close -?\\d+$|^record usb: closing connection \\d+$|^record usb: connection \\d+ closed$")

private fun closeEvents(): List<String> = DsdNative.events.filter { CLOSE_EVENT.matches(it) }

// What a release or a reopen does to a connection, in order: the diagnostics arms, the closes and their records, and a
// give-up's record. Other records (the detach's own, from the main thread) can land between them and are left out.
private val OUTCOME_EVENT = Regex("^arm$|${CLOSE_EVENT.pattern}|^record usb: connection \\d+ stays open: .*$")

private fun outcomeEvents(events: List<String> = DsdNative.events.toList()): List<String> =
    events.filter { OUTCOME_EVENT.matches(it) }

/** Waits until [event] is in the engine stub's event list: the release worker writes on a thread of its own. */
private fun awaitEvent(event: String, what: String) {
    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10)
    while (event !in DsdNative.events && System.nanoTime() < deadline) Thread.sleep(10)
    check(event in DsdNative.events) { "$what: ${DsdNative.events}" }
}

// #963: the release worker records the close of the connection it was handed, by that connection's number, although
// the broker forgot the connection when it released it: one record right before the close and one right after, with the
// diagnostics' window armed before each, since the close can come after the stop's window has run out and has no bound
// of its own. The detach's own record comes from the main thread and may land anywhere among them.
private fun theReleaseWorkerRecordsTheClose() {
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    rig.take()
    check(rig.take().connection == 2L) { "the second session reopened the receiver" }
    val reopened = rig.usb.opened.last()
    DsdNative.events.clear()
    rig.unplug(device)
    check(rig.record().optLong("connection") == 0L) { "the broker forgot the connection: ${rig.record()}" }
    awaitEvent("record usb: connection 2 closed", "the release worker records the close")
    val close = "close ${reopened.fileDescriptor}"
    val expected = listOf("arm", "record usb: closing connection 2", close, "arm", "record usb: connection 2 closed")
    check(outcomeEvents() == expected) { "${DsdNative.events}" }
}

// #963: a session's reopen arms the diagnostics' window before it closes the old connection, and records that close
// by the old connection's number, also when the device is gone or permission was lost: the close is unconditional.
private fun aReopenRecordsTheOldConnectionsClose(case: String) {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    val old = rig.usb.opened.single()
    when (case) {
        "gone" -> rig.usb.unplug(RTL_A)
        "permission" -> rig.usb.granted.remove(RTL_A)
    }
    DsdNative.events.clear()
    val taken = rig.take()
    val failure = mapOf("ready" to "", "gone" to UsbSessionTake.USB_GONE, "permission" to UsbSessionTake.USB_PERMISSION)
    check(taken.failureKind == failure.getValue(case)) { "$case: $taken" }
    check(old.closed) { "$case: the old connection is closed" }
    // Up to the old connection's close: its records around the close, each armed for. The reopen's open arms again later.
    val close = "close ${old.fileDescriptor}"
    val expected = listOf("arm", "record usb: closing connection 1", close, "arm", "record usb: connection 1 closed")
    val all = DsdNative.events.toList()
    val closed = all.indexOf(expected.last())
    check(closed >= 0 && outcomeEvents(all.subList(0, closed + 1)) == expected) { "$case: $all" }
    check(closeEvents() == expected.filter { it != "arm" }) { "$case: only the old connection closes: $all" }
}

// #963: a release worker that gives up waiting for the engine records it, with the connection's number and the bound
// it waited, the diagnostics' window armed again first (the stop's has run out by then), and neither closes the
// connection nor records a close.
private fun aReleaseThatGivesUpRecordsIt() {
    check(UsbSourceManager.releaseTimeoutMs == 10000L) { "the release waits 10 s for the engine" }
    UsbSourceManager.releaseTimeoutMs = 200L
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    val connection = rig.usb.opened.single()
    DsdNative.sessionUsesLocalReceiver = true
    DsdNative.held = intArrayOf(connection.fileDescriptor, -1)
    DsdNative.events.clear()
    rig.unplug(device)
    val record = "record usb: connection 1 stays open: the engine still holds the receiver after 200 ms"
    awaitEvent(record, "the give-up is recorded")
    // The worker's return, not its record, ends what it does: a close written after the record would come before it.
    val worker = checkNotNull(UsbSourceManager.releaseWorker) { "the release ran on a worker" }
    worker.join(TimeUnit.SECONDS.toMillis(10))
    check(!worker.isAlive) { "the release worker returned" }
    check(outcomeEvents() == listOf("arm", record)) { "${DsdNative.events}" }
    check(!connection.closed && closeEvents().isEmpty()) { "nothing closes after the give-up: ${DsdNative.events}" }
}

// #963: a release worker that cannot ask the engine (the held-descriptor query fails every time) keeps the connection
// open, as for a held one, but its record says the release could not be confirmed rather than that the engine holds it.
private fun aReleaseThatCannotAskRecordsItUnconfirmed() {
    UsbSourceManager.releaseTimeoutMs = 200L
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    val connection = rig.usb.opened.single()
    DsdNative.sessionUsesLocalReceiver = true
    DsdNative.held = intArrayOf(-1, -1)
    DsdNative.heldQueryFails = true
    DsdNative.events.clear()
    val queriesBefore = DsdNative.heldQueries.get()
    rig.unplug(device)
    val record = "record usb: connection 1 stays open: its release could not be confirmed after 200 ms"
    awaitEvent(record, "the unconfirmed release is recorded")
    // Asked at the start and again after each of the four 50 ms polls of the 200 ms bound, the last at the bound
    // itself: not given up on the first failed answer, nor on a stale one.
    check(DsdNative.heldQueries.get() - queriesBefore >= 5) {
        "the failed query was retried through the bound: ${DsdNative.heldQueries.get() - queriesBefore} queries"
    }
    val worker = checkNotNull(UsbSourceManager.releaseWorker) { "the release ran on a worker" }
    worker.join(TimeUnit.SECONDS.toMillis(10))
    check(!worker.isAlive) { "the release worker returned" }
    check(outcomeEvents() == listOf("arm", record)) { "${DsdNative.events}" }
    check(!connection.closed && closeEvents().isEmpty()) { "nothing closes when the release is unconfirmed: ${DsdNative.events}" }
}

// #963: a connection an open never installed (here its descriptor is unusable) has no number: it is closed directly,
// with no closing or closed record around it. [case] "open" is the first open, "reopen" a session's reopen, which
// still records the installed connection it replaces.
private fun anUninstalledConnectionClosesUnrecorded(case: String) {
    val rig = Rig()
    val device = rtl()
    val all: List<String>
    val unusable: UsbDeviceConnection
    if (case == "open") {
        rig.plug(device)
        rig.usb.granted += device.deviceName
        rig.usb.reuseFd = -1
        DsdNative.events.clear()
        UsbSourceManager.requestAccessForSource(rig.context, UsbReceiverKind.sourceOf(device.vendorId, device.productId), "")
        check(rig.kind() == "open_failed") { "the unusable descriptor is refused: ${rig.record()}" }
        unusable = rig.usb.opened.single()
        all = DsdNative.events.toList()
        check(closeEvents() == listOf("close -1")) { "only the unusable connection closes, unrecorded: $all" }
    } else {
        rig.connect(device)
        rig.take()
        val old = rig.usb.opened.single()
        rig.usb.reuseFd = -1
        DsdNative.events.clear()
        val taken = rig.take()
        check(taken.failureKind == UsbSessionTake.USB_OPEN_FAILED) { "the unusable descriptor is refused: $taken" }
        unusable = rig.usb.opened.last()
        all = DsdNative.events.toList()
        val expected = listOf(
            "record usb: closing connection 1", "close ${old.fileDescriptor}", "record usb: connection 1 closed", "close -1",
        )
        check(closeEvents() == expected) { "the old connection's close is recorded, the unusable one's is not: $all" }
    }
    check(unusable.fileDescriptor == -1 && unusable.closed) { "$case: the unusable connection is closed" }
    check(all.none { it.startsWith("record usb: closing connection") && it != "record usb: closing connection 1" }) {
        "$case: no number for the unusable connection: $all"
    }
}

// #782 WP4: the Qt thread's attachment poll lists the bus outside the lock. A listing older than an attach applied
// meanwhile is dropped, so it never clears the newer pending edge, and the broadcast never waits on the poll.
private fun aStaleListingNeverClearsANewerAttach() {
    val rig = Rig()
    val listed = CountDownLatch(1)
    val resume = CountDownLatch(1)
    rig.usb.listHook = { listed.countDown(); resume.await(5, TimeUnit.SECONDS) }
    var first = "unset"
    val qt = onAnotherThread { first = UsbSourceManager.takeAttachment() }
    await(listed, "the poll lists the bus")
    rig.usb.listHook = null
    val attached = CountDownLatch(1)
    val main = Thread { rig.plug(rtl()); attached.countDown() }.also { it.start() }
    await(attached, "the attach broadcast is handled while the poll's listing is held up")
    main.join()
    resume.countDown()
    finish(qt, "the poll ends once its listing is let go")
    check(first == "") { "the stale listing is dropped: $first" }
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_A") { "the attach is still pending for the next poll" }
}

// #782 WP4: unplugged and plugged back in (a new device name) while the poll's listing was held up.
private fun aStaleListingAcrossAReplug() {
    val rig = Rig()
    rig.plug(rtl(RTL_A))
    val listed = CountDownLatch(1)
    val resume = CountDownLatch(1)
    rig.usb.listHook = { listed.countDown(); resume.await(5, TimeUnit.SECONDS) }
    var first = "unset"
    val qt = onAnotherThread { first = UsbSourceManager.takeAttachment() }
    await(listed, "the poll lists the bus")
    rig.usb.listHook = null
    val main = Thread { rig.unplug(rtl(RTL_A)); rig.plug(rtl(RTL_B)) }.also { it.start() }
    main.join(2000)
    check(!main.isAlive) { "the replug is handled while the poll's listing is held up" }
    resume.countDown()
    finish(qt, "the poll ends once its listing is let go")
    check(first == "") { "a listing from before the replug is dropped, not taken as the old device: $first" }
    check(UsbSourceManager.takeAttachment() == "usb:$RTL_B") { "the replugged device is pending" }
    check(rig.record().optLong("epoch") == 0L) { "nothing is connected" }
}

// #782 WP4: a detach while the listing was held up: the old device is never reported attached.
private fun aStaleListingAcrossADetach() {
    val rig = Rig()
    rig.plug(rtl(RTL_A))
    val listed = CountDownLatch(1)
    val resume = CountDownLatch(1)
    rig.usb.listHook = { listed.countDown(); resume.await(5, TimeUnit.SECONDS) }
    var first = "unset"
    val qt = onAnotherThread { first = UsbSourceManager.takeAttachment() }
    await(listed, "the poll lists the bus")
    rig.usb.listHook = null
    val main = Thread { rig.unplug(rtl(RTL_A)) }.also { it.start() }
    main.join(2000)
    check(!main.isAlive) { "the detach is handled while the poll's listing is held up" }
    resume.countDown()
    finish(qt, "the poll ends once its listing is let go")
    check(first == "" && UsbSourceManager.takeAttachment() == "") { "the unplugged device is never reported: $first" }
}

// #782 WP4 / F5: a serial read (a binder call) held up inside an attach never holds the broker's lock: the host's poll
// and another broadcast go on meanwhile.
private fun aBlockedSerialReadBlocksNothing() {
    val rig = Rig()
    rig.connect(rtl(RTL_A))
    val other = rtl(RTL_B)
    rig.plug(other)
    val slow = airspy()
    val reading = CountDownLatch(1)
    val resume = CountDownLatch(1)
    slow.serialHook = { reading.countDown(); resume.await(5, TimeUnit.SECONDS) }
    rig.usb.plug(slow)
    val attach = onAnotherThread {
        UsbSourceManager.reportAttachment(rig.context, Intent(UsbManager.ACTION_USB_DEVICE_ATTACHED).putExtra(UsbManager.EXTRA_DEVICE, slow))
    }
    await(reading, "the attach reads the serial")
    val answered = CountDownLatch(1)
    val receiver = Thread {
        UsbSourceManager.deviceStatus()
        UsbSourceManager.takeAttachment()
        rig.context.broadcast(Intent(UsbManager.ACTION_USB_DEVICE_DETACHED).putExtra(UsbManager.EXTRA_DEVICE, other))
        answered.countDown()
    }.also { it.start() }
    await(answered, "the poll and the detach broadcast go on while the serial read is held up")
    resume.countDown()
    finish(attach, "the attach ends once its serial read is let go")
    finish(receiver, "the poll and the detach broadcast end")
    check(rig.record().optBoolean("ready")) { "the connection is untouched" }
}

private val RTL_SERIAL_B = "00000002"

private fun rtlB(name: String = RTL_B) = UsbDevice(name, 0x0bda, 0x2838, RTL_SERIAL_B, "RTL2838UHIDIR")

/** What the broker keeps in app-private storage. */
private fun stored(rig: Rig) = File(rig.context.noBackupFilesDir, "usb-reset-owed").let { if (it.isFile) it.readText() else "" }

// #782 WP1: a stall leaves the RTL-SDR owing a USB reset. The run's end records it on the attachment (and stores it);
// the next session's fresh connection carries it to the engine with its descriptor; a reset that succeeded clears it.
private fun aStallsResetTravelsWithTheNextDescriptor() {
    val rig = Rig()
    rig.connect(rtl())
    check(DsdNative.publishedResetFirst.toList() == listOf(false)) { "a fresh attachment owes nothing" }
    rig.take()
    val first = rig.usb.opened.single()
    // The engine's stall verdict on the session's descriptor.
    DsdNative.resetOwed = first.fileDescriptor
    UsbSourceManager.noteSessionEnded()
    check("usb: RTL2838UHIDIR owes a USB reset before its next open" in DsdNative.diagnostics) { "${DsdNative.diagnostics}" }
    check(stored(rig).startsWith("$RTL_A\t${0x0bda}\t${0x2838}\t00000001")) { "kept in storage: ${stored(rig)}" }
    val second = rig.take()
    check(second.failureKind == "" && second.connection == 2L) { "$second" }
    val reopened = rig.usb.opened.last()
    check(DsdNative.usbFd == reopened.fileDescriptor && DsdNative.publishedResetFirst.last()) {
        "the new descriptor goes to the engine with the reset: ${DsdNative.publishedResetFirst}"
    }
    check(DsdNative.resetOwed == reopened.fileDescriptor) { "bound to the new descriptor, not the old one" }
    check("usb: RTL2838UHIDIR owes a USB reset; the engine resets it before opening it" in DsdNative.diagnostics)
    // The open reset it.
    DsdNative.resetOwed = -1
    UsbSourceManager.noteSessionEnded()
    check(stored(rig) == "") { "a reset that succeeded clears it: ${stored(rig)}" }
    rig.take()
    check(!DsdNative.publishedResetFirst.last()) { "and the session after it opens without one" }
}

// #782: the obligation reaches the next descriptor even when the worker's report has not run yet: the swap reads the
// engine before it lets the old descriptor go (Stop during the grace, then a start at once).
private fun theSwapReadsTheObligationItself() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    DsdNative.resetOwed = rig.usb.opened.single().fileDescriptor
    rig.take()
    check(DsdNative.publishedResetFirst.last() && DsdNative.resetOwed == rig.usb.opened.last().fileDescriptor) {
        "the reopened descriptor carries the reset"
    }
}

// #782: A owes a reset; B is selected and opened without one; back on A, A's open resets it.
private fun eachReceiverKeepsItsOwnObligation() {
    val rig = Rig()
    rig.plug(rtl())
    rig.plug(rtlB())
    rig.usb.granted += RTL_A
    rig.usb.granted += RTL_B
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "00000001")
    rig.take()
    DsdNative.resetOwed = rig.usb.opened.single().fileDescriptor
    UsbSourceManager.noteSessionEnded()
    UsbSourceManager.requestAccessForSource(rig.context, "usb", RTL_SERIAL_B)
    check(rig.record().optString("serial") == RTL_SERIAL_B) { "B is connected: ${rig.record()}" }
    check(!DsdNative.publishedResetFirst.last() && DsdNative.resetOwed == -1) { "B never gets A's reset" }
    rig.take()
    UsbSourceManager.noteSessionEnded()
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "00000001")
    check(rig.record().optString("serial") == "00000001") { "A is connected again: ${rig.record()}" }
    check(DsdNative.publishedResetFirst.toList() == listOf(false, false, true)) {
        "A's own reset is asked of its next open: ${DsdNative.publishedResetFirst}"
    }
}

// #782: a reset the kernel refused leaves the obligation in the engine, so it is kept for the next open too.
private fun aRefusedResetIsAskedAgain() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    DsdNative.resetOwed = rig.usb.opened.single().fileDescriptor
    rig.take()
    check(stored(rig).isNotEmpty()) { "handing the reset to the engine does not consume it; only the engine's answer does" }
    // The engine's open was refused the reset: the obligation stays bound to the descriptor it took.
    check(DsdNative.resetOwed == rig.usb.opened.last().fileDescriptor)
    UsbSourceManager.noteSessionEnded()
    check(stored(rig).isNotEmpty()) { "still owed" }
    rig.take()
    check(DsdNative.publishedResetFirst.takeLast(2) == listOf(true, true)) { "asked again: ${DsdNative.publishedResetFirst}" }
    // That session streamed: its samples cleared the obligation in the engine, and the broker drops the stored entry.
    DsdNative.resetOwed = -1
    UsbSourceManager.noteSessionEnded()
    check(stored(rig) == "") { "samples after a refused reset clear it: ${stored(rig)}" }
    rig.take()
    check(!DsdNative.publishedResetFirst.last()) { "and the next open resets nothing" }
}

// #782: a detach takes the obligation with it; the device comes back as a new enumeration that owes nothing.
private fun aDetachDropsTheObligation() {
    val rig = Rig()
    val device = rtl()
    rig.connect(device)
    rig.take()
    DsdNative.resetOwed = rig.usb.opened.single().fileDescriptor
    UsbSourceManager.noteSessionEnded()
    rig.unplug(device)
    check(stored(rig) == "") { "dropped from storage too: ${stored(rig)}" }
    check("usb: RTL2838UHIDIR was detached; it no longer owes a USB reset" in DsdNative.diagnostics) { "${DsdNative.diagnostics}" }
    rig.connect(rtl(RTL_A_REPLUGGED))
    check(!DsdNative.publishedResetFirst.last()) { "the re-plugged device opens without a reset" }
}

private const val RTL_A_REPLUGGED = "/dev/bus/usb/001/009"
private const val STORAGE = "dsdneo.test.storage"

// #782: a new process meets the stored obligations. A, still attached, is reset on its first open; B, detached while
// no process ran, is dropped from storage; B plugged in again later opens without a reset.
private fun aNewProcessHonoursWhatIsStillAttached() {
    val storage = android.content.usbTestDir("dsd-usb-process")
    System.setProperty(STORAGE, storage.path)
    inNewProcess("process_first")
    inNewProcess("process_second")
}

private fun firstProcessLeavesTwoObligations() {
    val rig = Rig(storage = File(System.getProperty(STORAGE)))
    rig.plug(rtl())
    rig.plug(rtlB())
    rig.usb.granted += RTL_A
    rig.usb.granted += RTL_B
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "00000001")
    rig.take()
    DsdNative.resetOwed = DsdNative.usbFd
    UsbSourceManager.noteSessionEnded()
    UsbSourceManager.requestAccessForSource(rig.context, "usb", RTL_SERIAL_B)
    rig.take()
    DsdNative.resetOwed = DsdNative.usbFd
    UsbSourceManager.noteSessionEnded()
    check(stored(rig).lines().filter { it.isNotEmpty() }.map { it.substringBefore('\t') } == listOf(RTL_A, RTL_B)) {
        "both are stored: ${stored(rig)}"
    }
}

private fun secondProcessHonoursA() {
    val rig = Rig(storage = File(System.getProperty(STORAGE)), present = listOf(rtl()))
    check(stored(rig).lines().filter { it.isNotEmpty() }.map { it.substringBefore('\t') } == listOf(RTL_A)) {
        "B, no longer attached, is dropped: ${stored(rig)}"
    }
    check("usb: $RTL_A still owes a USB reset from an earlier process" in DsdNative.diagnostics) { "${DsdNative.diagnostics}" }
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    check(rig.record().optBoolean("ready") && DsdNative.publishedResetFirst.toList() == listOf(true)) {
        "A's first open resets it: ${DsdNative.publishedResetFirst}"
    }
    rig.plug(rtlB())
    rig.usb.granted += RTL_B
    UsbSourceManager.requestAccessForSource(rig.context, "usb", RTL_SERIAL_B)
    check(DsdNative.publishedResetFirst.last() == false) { "B, plugged in again, opens without one" }
}

// #782: the stored obligations are read and written on a storage thread, never the main thread, in order; the first
// open still sees what was stored, waiting for the read when it has not finished.
private fun storageRunsOffTheMainThread() {
    val dir = android.content.usbTestDir("dsd-usb-storage")
    File(dir, "usb-reset-owed").writeText("$RTL_A\t${0x0bda}\t${0x2838}\t00000001\n")
    val main = Thread.currentThread()
    val onMain = java.util.concurrent.atomic.AtomicInteger()
    val ran = java.util.concurrent.atomic.AtomicInteger()
    val release = CountDownLatch(1)
    val worker = java.util.concurrent.Executors.newSingleThreadExecutor()
    // The first task, the read, is held until the open asks for it.
    UsbSourceManager.storageExecutor = Executor { task ->
        val first = ran.get() == 0
        worker.execute {
            if (first) release.await(5, TimeUnit.SECONDS)
            if (Thread.currentThread() === main) onMain.incrementAndGet()
            task.run()
            ran.incrementAndGet()
        }
    }
    // The read is let go before the open, so the open's wait ends with it: the long bound only turns a stalled storage
    // thread into a failure, where the app's second would make a slow host's read look late.
    val rig = Rig(storage = dir, present = listOf(rtl()), storageExecutor = UsbSourceManager.storageExecutor, loadWaitMs = 10_000L)
    check(ran.get() == 0) { "the read waits on the storage thread" }
    release.countDown()
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    check(DsdNative.publishedResetFirst.toList() == listOf(true)) { "the first open saw the stored obligation" }
    rig.take()
    DsdNative.resetOwed = -1
    UsbSourceManager.noteSessionEnded()
    // One storage thread runs its tasks in order: once a task queued after the write has run, the write has run and been
    // counted. The file alone says so too early, empty from the write's rename on, before its task is counted.
    val written = CountDownLatch(1)
    worker.execute { written.countDown() }
    check(written.await(10, TimeUnit.SECONDS)) { "the storage thread ran the write" }
    check(stored(rig) == "") { "the cleared record is written: ${stored(rig)}" }
    check(onMain.get() == 0 && ran.get() >= 2) { "every read and write ran off the main thread: ${ran.get()}" }
    rig.drain()
    worker.shutdown()
}

/**
 * A storage thread whose first task, the stored obligations' read, waits for [release]: an open meanwhile waits out
 * its bound and publishes without them (#782 gate r1 G1, G2).
 */
private class SlowStore {
    val release = CountDownLatch(1)
    private val worker = java.util.concurrent.Executors.newSingleThreadExecutor()
    private val tasks = java.util.concurrent.atomic.AtomicInteger()
    val executor = Executor { task ->
        val first = tasks.getAndIncrement() == 0
        worker.execute {
            if (first) release.await(5, TimeUnit.SECONDS)
            task.run()
        }
    }

    /** Lets the read finish, then applies it on the main thread, as the main looper would run the apply it posts. */
    fun finishRead() {
        release.countDown()
        val apply = android.os.Handler.pending.poll(5, TimeUnit.SECONDS)
        check(apply != null) { "the finished read posts its apply to the main thread" }
        apply.run()
    }

    /** Waits until every write handed to the storage thread so far has landed. */
    fun flush() {
        val done = CountDownLatch(1)
        executor.execute { done.countDown() }
        check(done.await(5, TimeUnit.SECONDS)) { "the storage thread finished its writes" }
    }

    fun shutdown() = worker.shutdown()
}

/** A read the test holds back is outwaited in this rather than the app's full second, which slow runners add up. */
private const val HELD_READ_WAIT_MS = 50L

private fun storageWith(text: String): File =
    android.content.usbTestDir("dsd-usb-late").also { File(it, "usb-reset-owed").writeText(text) }

// #782 gate r1 G1: the stored read outlasts the open's wait, so the descriptor goes to the engine without A's stored
// obligation, which loads afterwards. The engine was never handed it, so its "owes nothing" for that descriptor must not
// delete it: the next descriptor carries it, and only the engine's answer for that one clears it.
private fun aLateLoadedObligationWaitsForTheEngine() {
    val store = SlowStore()
    val rig = Rig(
        storage = storageWith("$RTL_A\t${0x0bda}\t${0x2838}\t00000001\n"),
        present = listOf(rtl()),
        storageExecutor = store.executor,
        loadWaitMs = HELD_READ_WAIT_MS,
    )
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    check(DsdNative.publishedResetFirst.toList() == listOf(false)) { "the open went without the unread store" }
    store.finishRead()
    check("usb: $RTL_A still owes a USB reset from an earlier process" in DsdNative.diagnostics) { "${DsdNative.diagnostics}" }
    rig.take()
    // The open from that descriptor failed: the engine answers that it owes nothing, since it was never told.
    check(DsdNative.resetOwed == -1)
    UsbSourceManager.noteSessionEnded()
    store.flush()
    check(stored(rig).startsWith("$RTL_A\t")) { "the late-loaded obligation is kept: ${stored(rig)}" }
    rig.take()
    check(DsdNative.publishedResetFirst.last()) { "the next descriptor carries it: ${DsdNative.publishedResetFirst}" }
    // That descriptor's engine answer speaks for it: a reset that succeeded clears it.
    DsdNative.resetOwed = -1
    UsbSourceManager.noteSessionEnded()
    store.flush()
    check(stored(rig) == "") { "the engine's answer for a descriptor that carried it clears it: ${stored(rig)}" }
    store.shutdown()
}

// #782 gate r1 G2: a session stalls before the stored read finished. Its obligation is recorded in memory, and stored
// once the read is applied, though the store held nothing to drop.
private fun anObligationBeforeTheLoadIsStored() {
    val store = SlowStore()
    val rig = Rig(
        storage = storageWith(""),
        present = listOf(rtl()),
        storageExecutor = store.executor,
        loadWaitMs = HELD_READ_WAIT_MS,
    )
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    rig.take()
    DsdNative.resetOwed = DsdNative.usbFd
    UsbSourceManager.noteSessionEnded()
    store.finishRead()
    store.flush()
    check(stored(rig).startsWith("$RTL_A\t${0x0bda}\t${0x2838}\t00000001")) {
        "the obligation recorded before the read is stored: ${stored(rig)}"
    }
    store.shutdown()
}

// G2: a reset that succeeded before the stored read finished clears the obligation for good: the stored entry, older,
// does not bring it back, and storage is rewritten without it.
private fun aClearBeforeTheLoadWins() {
    val store = SlowStore()
    val rig = Rig(
        storage = storageWith("$RTL_A\t${0x0bda}\t${0x2838}\t00000001\n"),
        present = listOf(rtl()),
        storageExecutor = store.executor,
        loadWaitMs = HELD_READ_WAIT_MS,
    )
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "")
    rig.take()
    DsdNative.resetOwed = DsdNative.usbFd
    UsbSourceManager.noteSessionEnded()
    rig.take()
    check(DsdNative.publishedResetFirst.last()) { "the stall's reset goes with the next descriptor" }
    DsdNative.resetOwed = -1
    UsbSourceManager.noteSessionEnded()
    store.finishRead()
    store.flush()
    check(stored(rig) == "") { "the stored entry does not undo the reset: ${stored(rig)}" }
    rig.take()
    check(!DsdNative.publishedResetFirst.last()) { "and the next open resets nothing: ${DsdNative.publishedResetFirst}" }
    store.shutdown()
}

/** Runs [case] as a new process would: in a class loader of its own, so every object starts afresh. */
private fun inNewProcess(case: String) {
    val classpath = System.getProperty("java.class.path").split(File.pathSeparator).map { File(it).toURI().toURL() }
    URLClassLoader(classpath.toTypedArray(), ClassLoader.getPlatformClassLoader()).use { loader ->
        val run = loader.loadClass("io.github.arancormonk.dsdneo.UsbSourceManagerTestKt").getMethod("runCase", String::class.java)
        try {
            run.invoke(null, case)
        } catch (e: java.lang.reflect.InvocationTargetException) {
            throw IllegalStateException("$case: ${e.targetException.message}", e.targetException)
        }
    }
}

private fun rtlWith(name: String, serial: String) = UsbDevice(name, 0x0bda, 0x2838, serial, "RTL2838UHIDIR")

private const val RTL_C = "/dev/bus/usb/001/006"

// An RTL-SDR request by serial: matched exactly and whole (B5), and one not attached says so as an RTL-SDR's (B4).
private fun anRtlSerialRequestMatchesExactly() {
    val rig = Rig()
    val long = "RTL-SDR-BLOG-V4-0000000000000001"
    rig.plug(rtlWith(RTL_A, "abc"))
    rig.plug(rtlWith(RTL_B, long))
    rig.usb.granted += RTL_A
    rig.usb.granted += RTL_B
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "ABC")
    check(!rig.record().optBoolean("ready") && rig.text() == "Requested RTL-SDR serial not found" && rig.kind() == "detached") {
        "another case is another dongle, and the text names an RTL-SDR: ${rig.record()}"
    }
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "abc")
    check(rig.record().optBoolean("ready") && rig.record().optString("serial") == "abc") { "the exact serial: ${rig.record()}" }
    UsbSourceManager.release()
    UsbSourceManager.requestAccessForSource(rig.context, "usb", long)
    val record = rig.record()
    check(record.optBoolean("ready") && record.optString("serial") == long) { "a long serial is matched whole: $record" }
    UsbSourceManager.release()
    UsbSourceManager.requestAccessForSource(rig.context, "usb", long.takeLast(16))
    check(!rig.record().optBoolean("ready") && rig.text() == "Requested RTL-SDR serial not found") {
        "its last 16 characters are not its serial"
    }
}

// D2: two dongles this app may read with the serial asked for are refused, whether found by the request, already the
// ready connection, or made readable by the grant that completes a prompt. One it may not read never counts.
private fun twinRtlSerialsAreRefused() {
    val rig = Rig()
    rig.plug(rtlWith(RTL_A, "00000001"))
    rig.plug(rtlWith(RTL_B, "00000001"))
    rig.usb.granted += RTL_A
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "00000001")
    check(rig.record().optBoolean("ready")) { "one readable dongle with it, one not readable: it connects ${rig.record()}" }
    rig.usb.granted += RTL_B
    UsbSourceManager.requestAccessForSource(rig.context, "usb", "00000001")
    check(rig.text() == "2 RTL-SDRs carry serial 00000001; give each its own with rtl_eeprom -s" &&
        rig.kind() == UsbRequestState.REFUSED) { "a ready twin is refused: ${rig.record()}" }
    val take = rig.take("usb", "00000001")
    check(take.failureKind == UsbSessionTake.USB_SERIAL_DUPLICATE &&
        take.message == "2 RTL-SDRs have serial 00000001, so the app cannot tell which one to open. Unplug the extra " +
        "one, or give each its own serial with rtl_eeprom -s on a computer.") {
        "and a session's take of it, with its own kind and the fix: $take"
    }
}

// D2 at the grant: a grant that completes a prompt while another dongle with the serial has become readable.
private fun aGrantThatMakesATwinReadableIsRefused() {
    val prompted = Rig()
    prompted.plug(rtlWith(RTL_A, "00000001"))
    prompted.plug(rtlWith(RTL_B, "00000001"))
    UsbSourceManager.requestAccessForSource(prompted.context, "usb", "00000001")
    check(prompted.prompt(0).first.deviceName == RTL_A) { "the first dongle not readable yet is asked for" }
    prompted.usb.granted += RTL_B
    prompted.answer(0, granted = true)
    check(!prompted.record().optBoolean("ready") && prompted.kind() == UsbRequestState.REFUSED) {
        "a grant that makes a twin readable is refused: ${prompted.record()}"
    }
}

// The take follows the serial the start's own arguments name: another dongle connected is switched for it at once
// while permission holds; one not attached, or not readable yet, fails the start with the broker's reason.
private fun theTakeFollowsTheArgumentsSerial() {
    val rig = Rig()
    rig.connect(rtl())
    rig.plug(rtlB())
    rig.usb.granted += RTL_B
    val taken = rig.take("usb", RTL_SERIAL_B)
    check(taken.failureKind == "" && taken.device == RTL_B) { "the named dongle is taken: $taken" }
    check(rig.record().optString("serial") == RTL_SERIAL_B && DsdNative.usbFd == rig.usb.opened.last().fileDescriptor) {
        "its descriptor is the one published: ${rig.record()}"
    }
    awaitClosed(rig.usb.opened.first(), "the other dongle's connection is closed")
    check(rig.usb.prompts.isEmpty()) { "no prompt while permission holds" }
    val same = rig.take("usb", RTL_SERIAL_B)
    check(same.failureKind == "" && same.device == RTL_B) { "a later session reopens it as before: $same" }

    val missing = rig.take("usb", "00000009")
    check(missing.failureKind == UsbSessionTake.USB_SERIAL_MISSING && missing.message == "No RTL-SDR with serial " +
        "00000009 is plugged in. Plug it in, or change the serial in the source's settings.") {
        "a serial not attached fails the start with its own kind and the fix: $missing"
    }
    check(rig.text() == "Requested RTL-SDR serial not found") { "the broker's own line says it too: ${rig.text()}" }
}

// A dongle the arguments name that is not readable yet is prompted for, and the start fails until it is granted.
private fun theTakeAsksForADongleNotReadableYet() {
    val unread = Rig()
    unread.connect(rtl())
    unread.plug(rtlWith(RTL_C, "00000003"))
    val waiting = unread.take("usb", "00000003")
    check(waiting.failureKind == UsbSessionTake.USB_PERMISSION) { "a dongle not readable yet is asked for: $waiting" }
    check(unread.usb.prompts.size == 1 && unread.prompt(0).first.deviceName == RTL_C) { "with a prompt" }
    unread.answer(0, granted = true)
    check(unread.record().optString("serial") == "00000003" && unread.take("usb", "00000003").failureKind == "") {
        "once granted, the start takes it"
    }
}

// #963: a session whose receiver stopped completing USB transfers retires its connection. When the session ends the
// broker replaces it: closes it and opens the same attachment again, with the reset the engine says it owes; the next
// session then takes the new connection without another reopen.
private fun aRetiredConnectionIsReplacedWhenTheSessionEnds() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    val first = rig.usb.opened.single()
    DsdNative.retired = intArrayOf(first.fileDescriptor, -1)
    DsdNative.resetOwed = first.fileDescriptor
    UsbSourceManager.noteSessionEnded()
    check(rig.usb.opened.size == 2 && first.closed) { "the retired connection is closed and the attachment reopened" }
    val second = rig.usb.opened.last()
    check(!second.closed && DsdNative.usbFd == second.fileDescriptor && DsdNative.publishedResetFirst.last()) {
        "the new descriptor goes to the engine with the reset: ${DsdNative.publishedResetFirst}"
    }
    check("usb: RTL2838UHIDIR stopped completing USB transfers; replacing its connection" in DsdNative.diagnostics) {
        "${DsdNative.diagnostics}"
    }
    check(rig.record().optBoolean("ready") && rig.record().optLong("connection") == 2L) { "${rig.record()}" }
    val taken = rig.take()
    check(taken.failureKind == "" && taken.connection == 2L && rig.usb.opened.size == 2) {
        "the next session takes the replacement as it is: $taken"
    }
    // Ending a session whose connection is not retired replaces nothing.
    UsbSourceManager.noteSessionEnded()
    check(rig.usb.opened.size == 2) { "a usable connection stays" }
}

// #963: a session configured from the saved settings alone takes the descriptor in the engine without a take here, so
// sessionsTaken never moved. Its retirement is still found before the next take, which replaces the connection.
private fun aConfigOnlySessionsRetirementIsReplacedAtTheTake() {
    val rig = Rig()
    rig.connect(rtl())
    val first = rig.usb.opened.single()
    DsdNative.retired = intArrayOf(first.fileDescriptor, -1)
    val taken = rig.take()
    check(taken.failureKind == "" && taken.connection == 2L && first.closed) { "the retired connection is replaced: $taken" }
    check(DsdNative.usbFd == rig.usb.opened.last().fileDescriptor) { "and the new descriptor published" }
    check(rig.take().connection == 3L) { "a later session reopens as before" }
}

// #963: the engine binds a retirement to the connection's publish, not to its number, so a fresh connection the kernel
// hands the same descriptor number is usable, and the next session takes it without another reopen.
private fun aFreshConnectionReusingTheNumberIsAccepted() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    val first = rig.usb.opened.single()
    DsdNative.retired = intArrayOf(first.fileDescriptor, -1)
    rig.usb.reuseFd = first.fileDescriptor
    UsbSourceManager.noteSessionEnded()
    val second = rig.usb.opened.last()
    check(rig.usb.opened.size == 2 && second.fileDescriptor == first.fileDescriptor && !second.closed) {
        "the replacement reuses the number"
    }
    val taken = rig.take()
    check(taken.failureKind == "" && taken.connection == 2L && rig.usb.opened.size == 2) {
        "the fresh connection is taken as it is: $taken"
    }
}

// #963: while the engine still holds the receiver when the session's end is reported, the replacement waits for the
// next take, which replaces it once the engine let go.
private fun aRetiredConnectionWaitsForTheEngine() {
    val rig = Rig()
    rig.connect(rtl())
    rig.take()
    val first = rig.usb.opened.single()
    DsdNative.retired = intArrayOf(first.fileDescriptor, -1)
    DsdNative.fdInUse = true
    UsbSourceManager.noteSessionEnded()
    check(rig.usb.opened.size == 1 && !first.closed) { "nothing closes under a descriptor the engine holds" }
    DsdNative.fdInUse = false
    check(rig.take().connection == 2L && first.closed) { "the take replaces it once the engine let go" }
}

// #963: an unreadable answer counts as no retirement (the engine refuses a retired connection itself).
private fun anUnreadableRetirementIsNone() {
    val rig = Rig()
    rig.connect(rtl())
    DsdNative.retired = intArrayOf(rig.usb.opened.single().fileDescriptor, -1)
    DsdNative.retiredQueryFails = true
    check(rig.take().connection == 1L && rig.usb.opened.size == 1) { "the first session takes the connection as it is" }
}

// #963: an Airspy's retired connection is replaced too, with no reset asked (the broker keeps none for an Airspy),
// and the RTL-SDR slot's answer says nothing about it.
private fun aRetiredAirspyConnectionIsReplaced() {
    val rig = Rig()
    rig.connect(airspy())
    rig.take("airspy")
    val first = rig.usb.opened.single()
    DsdNative.retired = intArrayOf(-1, first.fileDescriptor)
    UsbSourceManager.noteSessionEnded()
    check(rig.usb.opened.size == 2 && first.closed) { "the Airspy's retired connection is replaced" }
    check(DsdNative.airspyFd == rig.usb.opened.last().fileDescriptor) { "and its new descriptor published" }
    check(DsdNative.publishedResetFirst.isEmpty()) { "an Airspy owes no reset: nothing goes to the RTL-SDR slot" }
    DsdNative.retired = intArrayOf(rig.usb.opened.last().fileDescriptor, -1)
    check(rig.take("airspy").connection == 2L) { "the Airspy connection is taken as it is" }
}

private val CASES = linkedMapOf<String, () -> Unit>(
    "identity" to ::eachPromptHasItsOwnIdentity,
    "expiry" to ::anUnansweredPromptExpiresOnThePoll,
    "replug" to ::aDetachRetiresThePromptAndAReplugAsksAgain,
    "hop" to ::theSerialSearchHopsWithinItsRequest,
    "attach_scope" to ::anAttachReportsOnlyWhatTheRequestWaitsFor,
    "attach_clears" to ::anAttachClearsTheFailureItAnswers,
    "attach_connected" to ::anAttachNeverOverwritesALiveConnection,
    "attach_serial" to ::theAttachEdgeCarriesAReadableSerial,
    "attach_serial_identity" to ::theAttachSerialIsNotTheEdgesIdentity,
    "connect_order" to ::aPlainConnectFollowsTheRequest,
    "connect_serial" to ::aPlainConnectKeepsTheRequestedSerial,
    "plain_permitted_rtl" to { aPlainRequestOpensAPermittedReceiverFirst("usb") },
    "plain_permitted_airspy" to { aPlainRequestOpensAPermittedReceiverFirst("airspy") },
    "plain_none_permitted" to ::aPlainRequestPromptsForTheFirstWhenNonePermitted,
    "no_request" to ::nothingIsRequestedBeforeTheFirstRequest,
    "refusal" to ::aRefusedSwitchIsFeedbackAndReadyIsRewritten,
    "detach_unused" to { aDetachStopsOnlyTheSessionThatUsesTheReceiver("none") },
    "detach_session" to { aDetachStopsOnlyTheSessionThatUsesTheReceiver("session") },
    "detach_descriptor" to { aDetachStopsOnlyTheSessionThatUsesTheReceiver("descriptor") },
    "detach_other_session" to ::aDetachDuringAnotherSessionClosesTheConnection,
    "detach_configured" to ::aConfiguredSessionKeepsTheConnectionUntilItEnds,
    "detach_unrelated" to ::anUnrelatedDetachChangesNothing,
    "unreadable_device_extra_30" to { anUnreadableDeviceExtraIsNoDevice(30) },
    "unreadable_device_extra_33" to { anUnreadableDeviceExtraIsNoDevice(33) },
    "unreadable_device_extra_36" to { anUnreadableDeviceExtraIsNoDevice(36) },
    "receiver_not_exported_30" to { theReceiverIsNeverExported(30) },
    "receiver_not_exported_33" to { theReceiverIsNeverExported(33) },
    "swap_second_session" to ::aSecondSessionGetsAFreshDescriptor,
    "swap_gone" to ::aDeviceGoneMidSwapFailsTheStart,
    "swap_permission" to ::aRevokedPermissionFailsTheStart,
    "swap_open_failed" to ::aFailedReopenFailsTheStart,
    "swap_never_not_ready" to ::theSwapIsNeverReadAsNotReady,
    "swap_then_detach" to ::aDetachAfterASuccessfulReopenStopsTheSession,
    "swap_previous_session" to { aStartWhileThePreviousSessionHoldsTheReceiverIsRefused("session") },
    "swap_previous_descriptor" to { aStartWhileThePreviousSessionHoldsTheReceiverIsRefused("descriptor") },
    "swap_airspy" to ::anAirspySessionGetsAFreshDescriptor,
    "swap_serial" to ::aSerialRequestKeepsItsSerial,
    "rtl_serial_exact" to ::anRtlSerialRequestMatchesExactly,
    "rtl_serial_twins" to ::twinRtlSerialsAreRefused,
    "rtl_serial_twins_grant" to ::aGrantThatMakesATwinReadableIsRefused,
    "rtl_serial_take" to ::theTakeFollowsTheArgumentsSerial,
    "rtl_serial_take_prompt" to ::theTakeAsksForADongleNotReadableYet,
    "switch_configured" to { aConfiguredSessionRefusesASwitch("session") },
    "switch_descriptor" to { aConfiguredSessionRefusesASwitch("descriptor") },
    "switch_concurrent" to ::concurrentSwitchesAreSerialized,
    "close_own_descriptor" to ::aDeferredCloseWaitsOnlyOnItsOwnDescriptor,
    "close_records" to ::theReleaseWorkerRecordsTheClose,
    "close_records_reopen" to { aReopenRecordsTheOldConnectionsClose("ready") },
    "close_records_reopen_gone" to { aReopenRecordsTheOldConnectionsClose("gone") },
    "close_records_reopen_permission" to { aReopenRecordsTheOldConnectionsClose("permission") },
    "close_records_give_up" to ::aReleaseThatGivesUpRecordsIt,
    "close_records_unconfirmed" to ::aReleaseThatCannotAskRecordsItUnconfirmed,
    "close_unrecorded_open" to { anUninstalledConnectionClosesUnrecorded("open") },
    "close_unrecorded_reopen" to { anUninstalledConnectionClosesUnrecorded("reopen") },
    "stale_attach" to ::aStaleListingNeverClearsANewerAttach,
    "stale_replug" to ::aStaleListingAcrossAReplug,
    "stale_detach" to ::aStaleListingAcrossADetach,
    "blocked_serial" to ::aBlockedSerialReadBlocksNothing,
    "reset_owed_swap" to ::aStallsResetTravelsWithTheNextDescriptor,
    "reset_owed_unreported" to ::theSwapReadsTheObligationItself,
    "reset_owed_per_receiver" to ::eachReceiverKeepsItsOwnObligation,
    "reset_owed_refused" to ::aRefusedResetIsAskedAgain,
    "reset_owed_detach" to ::aDetachDropsTheObligation,
    "reset_owed_process" to ::aNewProcessHonoursWhatIsStillAttached,
    "reset_owed_storage_thread" to ::storageRunsOffTheMainThread,
    "reset_owed_late_load" to ::aLateLoadedObligationWaitsForTheEngine,
    "reset_owed_before_load" to ::anObligationBeforeTheLoadIsStored,
    "reset_owed_cleared_before_load" to ::aClearBeforeTheLoadWins,
    "retired_session_end" to ::aRetiredConnectionIsReplacedWhenTheSessionEnds,
    "retired_config_only" to ::aConfigOnlySessionsRetirementIsReplacedAtTheTake,
    "retired_fd_reused" to ::aFreshConnectionReusingTheNumberIsAccepted,
    "retired_engine_holds" to ::aRetiredConnectionWaitsForTheEngine,
    "retired_query_fails" to ::anUnreadableRetirementIsNone,
    "retired_airspy" to ::aRetiredAirspyConnectionIsReplaced,
)

// Run only inside reset_owed_process, each as its own process.
private val PROCESSES = linkedMapOf<String, () -> Unit>(
    "process_first" to ::firstProcessLeavesTwoObligations,
    "process_second" to ::secondProcessHonoursA,
)

/** Entry point inside a case's own class loader. */
fun runCase(name: String) {
    (CASES[name] ?: PROCESSES.getValue(name))()
}

fun main() {
    val classpath = System.getProperty("java.class.path").split(File.pathSeparator).map { File(it).toURI().toURL() }
    // Every case's storage folders go in one scratch folder, removed when the run ends, passed or not.
    val scratch = java.nio.file.Files.createTempDirectory("dsd-usb-tests").toFile()
    System.setProperty(android.content.USB_TEST_SCRATCH, scratch.path)
    try {
        for (name in CASES.keys) {
            // Parent is the platform loader, so every class here, the manager's objects included, loads afresh.
            URLClassLoader(classpath.toTypedArray(), ClassLoader.getPlatformClassLoader()).use { loader ->
                val case = loader.loadClass("io.github.arancormonk.dsdneo.UsbSourceManagerTestKt").getMethod("runCase", String::class.java)
                try {
                    case.invoke(null, name)
                } catch (e: java.lang.reflect.InvocationTargetException) {
                    throw IllegalStateException("UsbSourceManagerTest $name: ${e.targetException.message}", e.targetException)
                }
            }
            println("UsbSourceManagerTest: $name OK")
        }
    } finally {
        removeTree(scratch.toPath())
    }
}

/**
 * Remove [root] and what is in it without following a link: Files.walk() lists a link as itself, and Files.delete()
 * removes the link, never what it names. A failure to remove anything is an error, not something left behind quietly.
 */
private fun removeTree(root: java.nio.file.Path) {
    java.nio.file.Files.walk(root).use { paths -> paths.sorted(Comparator.reverseOrder()).forEach(java.nio.file.Files::delete) }
}
