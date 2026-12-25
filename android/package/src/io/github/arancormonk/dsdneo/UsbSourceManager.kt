// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.concurrent.ExecutionException
import java.util.concurrent.Executor
import java.util.concurrent.Executors
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException
import androidx.core.content.ContextCompat
import org.json.JSONObject

/**
 * Owns the USB-OTG side of a locally attached RTL-SDR or Airspy.
 *
 * An app cannot open `/dev/bus/usb` nodes, so the descriptor has to come from
 * [UsbDeviceConnection]. This object obtains it — prompting for permission when
 * needed — and hands it to the engine through [DsdNative.nativeSetUsbFd]; librtlsdr
 * then wraps it instead of enumerating, which is why the engine also skips its own
 * device scan while a descriptor is set.
 *
 * The connection is released on detach or a stopped-session source switch: Java
 * keeps ownership of the descriptor for as long as the engine might use it, and the
 * decoder service deliberately leaves it alone when it is destroyed, which happens
 * at the end of every session. Whatever survives that is closed by process death.
 * Each session gets a connection of its own (#782): the first takes the one opened
 * for it, and every later one reopens the device ([takeForSession]), so a descriptor
 * a session left unusable is never handed to the next.
 *
 * A stalled dongle can need a USB reset before it streams again (#782). Which attachments owe one is kept in
 * [resetObligations], read back from the engine ([reconcileResetOwed]) and handed to it with each new descriptor
 * ([publish]); it survives a process restart in app-private storage.
 *
 * A receiver that stopped completing USB transfers retires its connection (#963): the engine never opens it again
 * ([DsdNative.nativeRetiredUsbFds]). The connection is replaced, closed and the same attachment opened again, once
 * the session ended ([noteSessionEnded]) and before any session takes it ([takeForSession]).
 *
 * One serialized owner (#782): changes to this state run on the main thread, where
 * the USB broadcasts and the service's start arrive; the Qt thread's access requests
 * are posted there ([onMain]). Two reads of the Qt thread's poll also change state,
 * each in one step under [lock]: [deviceStatus] retires an unanswered permission
 * request, and [takeAttachment] takes the attach edge. Otherwise [lock] only makes
 * the state readable from other threads, and it is never held across a binder call: the bus listing and serial
 * reads come before the change they feed, and a listing older than an attach or
 * detach applied since is discarded ([events]).
 */
object UsbSourceManager {
    private const val TAG = "dsd-neo"
    private const val ACTION_USB_PERMISSION = "io.github.arancormonk.dsdneo.action.USB_PERMISSION"
    /** Which permission request a reply answers; see [UsbRequestState]. */
    private const val EXTRA_GENERATION = "io.github.arancormonk.dsdneo.extra.USB_REQUEST_GENERATION"

    /** How long release() waits for the engine before it gives up and leaks the fd. */
    private const val RELEASE_TIMEOUT_MS = 10000L
    private const val RELEASE_POLL_MS = 50L

    /** The release's bound, [RELEASE_TIMEOUT_MS]; a test of the give-up shortens it. */
    @Volatile
    internal var releaseTimeoutMs = RELEASE_TIMEOUT_MS

    private const val NO_ANSWER = "No answer to the permission request"

    /** Where the attachments that owe a USB reset are kept across processes, in app-private storage (#782). */
    private const val RESET_OBLIGATIONS_FILE = "usb-reset-owed"
    /**
     * How long an open waits for the stored obligations' read, started at process start, before it goes without. A
     * test that holds the read back shortens it.
     */
    @Volatile
    internal var resetObligationsLoadWaitMs = 1000L

    private val lock = Any()
    private var connection: UsbDeviceConnection? = null
    /** While a session's reopen runs, the record [deviceStatus] answered with before it began; null otherwise. */
    private var reopening: String? = null
    private var attachedName: String? = null
    private var status: String = ""
    /** WP-S2: the application, from the first Activity on; never the Activity. */
    private var applicationContext: Context? = null
    // WP-D5: Android openDevice supplies no claim-owner information.
    private var failureKind: String = ""
    private var deviceLabel: String = "RTL-SDR"
    /** Product and VID:PID of the last device opened, for the diagnostics session line. */
    private var diagnosticsLabel: String? = null
    private var connectedSource: String = ""
    private var connectedSerial: String = ""
    private var connectedVendorId = 0
    private var connectedProductId = 0
    /** The connected receiver's name, for "Ready: <device>". */
    private var connectedLabel: String = ""
    /** The access request and its permission prompt; guarded by [lock]. */
    private val requests = UsbRequestState { SystemClock.elapsedRealtime() }

    /** Set while [open] is between claiming the slot and installing a connection. */
    private var opening = false

    /** Attach and detach events applied so far; a bus listing taken before the newest one is stale (#782). */
    private var events = 0L
    /** Validated attach edges seen so far, and each attached device's at its edge: the attach epoch (#782). */
    private var attaches = 0L
    private val attachEpochs = HashMap<String, Long>()
    /** Connections installed so far; the current one's number, its attach epoch and how many sessions took it. */
    private var connections = 0L
    private var connectionId = 0L
    private var connectedEpoch = 0L
    private var sessionsTaken = 0
    /**
     * Whether the engine's reset answer for the connected descriptor speaks for its attachment's obligation (#782 gate
     * r1 G1): the stored obligations were applied before it was published, it went with a reset, or the engine has
     * since said it owes one. Otherwise it was published while the store was still being read, and an obligation that
     * loaded afterwards never reached the engine, so the engine's "owes nothing" says nothing about it.
     */
    private var connectedResetKnown = false

    /**
     * The attachments that owe a USB reset before their next open (#782). The record here is authoritative; storage
     * follows it. It is read from storage once per process ([resetObligationsLoad]) and applied before the first open
     * publishes a descriptor; nothing is written back before then, so a write can never drop what was stored. A change
     * made meanwhile is merged into what was read, and the merged record written once it is applied (gate r1 G2).
     */
    private val resetObligations = UsbResetObligations()
    private var resetObligationsLoad: FutureTask<String>? = null
    private var resetObligationsLoaded = false

    /**
     * Runs the obligations' file reads and writes, in order, off the main thread (#782). One thread, so each write
     * lands after the one before it; the main thread only hands it the encoded record. A test runs them inline.
     */
    @Volatile
    internal var storageExecutor: Executor? = null
    private val defaultStorageExecutor: Executor by lazy {
        Executors.newSingleThreadExecutor { work -> Thread(work, "dsd-neo-usb-store").apply { isDaemon = true } }
    }

    private fun storage(): Executor = storageExecutor ?: defaultStorageExecutor

    private val mainHandler: Handler by lazy { Handler(Looper.getMainLooper()) }

    /** Runs [work] on the main thread, the broker's one owner: at once when already there, else posted. */
    private fun onMain(work: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            work()
        } else {
            mainHandler.post { work() }
        }
    }

    /**
     * Guards receiver registration only.
     *
     * Deliberately not [lock]: registerReceiver is a binder call, and holding the lock
     * that every setStatus takes across it would put the main thread behind it.
     */
    private val receiverLock = Any()
    private var receiverRegistered = false

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (intent.action) {
                ACTION_USB_PERMISSION -> permissionAnswered(context, intent)
                UsbManager.ACTION_USB_DEVICE_DETACHED -> deviceDetached(context, intent)
                UsbManager.ACTION_USB_DEVICE_ATTACHED -> reportAttachment(context, intent)
            }
        }
    }

    /** The user's answer to a permission prompt, on the main thread. */
    private fun permissionAnswered(context: Context, intent: Intent) {
        val device = usbDeviceExtra(intent)
        val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
        // Only the outstanding prompt's own answer counts: a reply to an older prompt, for another
        // device, or delivered twice changes nothing (#647 B9).
        val reply = synchronized(lock) {
            requests.onReply(intent.getIntExtra(EXTRA_GENERATION, 0), device?.deviceName.orEmpty(), granted)
        }
        when (reply) {
            UsbRequestState.Reply.IGNORED -> Log.i(TAG, "usb: ignoring a permission reply for another request")
            // A matched reply names the requested device, so it is never null here.
            UsbRequestState.Reply.GRANTED -> if (device != null) open(context, device)
            // Declined USB permission does not prevent using rtl_tcp.
            UsbRequestState.Reply.DENIED -> setStatus("USB permission denied", "permission")
        }
    }

    /** A device left the bus, on the main thread: ours or any other. */
    private fun deviceDetached(context: Context, intent: Intent) {
        val device = usbDeviceExtra(intent)
        // Listed before the state change, never under the lock: the listing is a binder call (#782).
        val current = currentDevices(context)
        val (attached, requestedGone) = synchronized(lock) { recordDetach(device, current) }
        // The filter sees every device on the bus, so an unresolvable
        // EXTRA_DEVICE counts as ours only when there is an "ours" to lose.
        // Without that, unplugging an unrelated accessory would stop an
        // rtl_tcp, UDP or file session that never touched USB at all.
        if (attached != null && (device == null || device.deviceName == attached)) {
            endDetachedConnection()
        } else if (device != null && requestedGone) {
            setStatus("Device detached: ${describe(device)}", "detached")
        }
        // Whatever the detached device owed went with it: it comes back as a new enumeration (#782).
        if (device != null && synchronized(lock) { resetObligations.detach(device.deviceName) }) {
            logStatus("${describe(device)} was detached; it no longer owes a USB reset")
            saveResetObligations()
        }
    }

    /**
     * Under [lock]: [device] is gone and [current] is the bus without it. Returns the connected device's name, and
     * whether [device] is one that was asked for and not opened yet.
     */
    private fun recordDetach(
        device: UsbDevice?,
        current: Set<UsbAttachmentTracker.Identity>,
    ): Pair<String?, Boolean> {
        // The requested device going before it was opened retires its prompt, so Connect prompts
        // again at once after a re-plug instead of waiting out the old one (B9).
        val unopened = device != null && requests.device == device.deviceName && attachedName != device.deviceName
        if (device != null) {
            UsbAttachmentTracker.detach(identity(device))
            requests.onDetach(device.deviceName)
            attachEpochs.remove(device.deviceName)
        }
        UsbAttachmentTracker.reconcile(current)
        events += 1
        return attachedName to unopened
    }

    /** The connected receiver is gone: the session that uses it stops, and the connection is let go of either way. */
    private fun endDetachedConnection() {
        // A connection outlives the sessions that used it, so holding one is not enough: the
        // session must actually use the local receiver, or the engine have the descriptor wrapped
        // (#647 B8). A session being configured is not asked about: configure runs on this main
        // thread too, so the detach lands after it, once the native record names the receiver.
        val ownsSession = DsdNative.nativeSessionUsesLocalReceiver() ||
            DsdNative.nativeIsUsbFdInUse()
        if (ownsSession) {
            Log.i(TAG, "SDR detached; stopping the engine")
            // The engine is mid-transfer on a descriptor that just went
            // away: ask it to stop, and let release() close the connection
            // once it has actually unwound. A normal end, so pending rdio uploads
            // still drain (#718 D4).
            EngineStop.request(StopCause.DEVICE_DETACHED, DsdNative::nativeStop)
        } else {
            Log.i(TAG, "SDR detached; no session is using it")
        }
        release()
        setStatus("Device detached", "detached")
    }

    /** Short human-readable attachment/permission state for the UI. */
    @JvmStatic
    fun statusText(): String = synchronized(lock) { status }

    // WP-S2: Activity intents and broadcasts share validation and dedupe.
    fun initializeAttachments(context: Context) {
        val app = context.applicationContext
        synchronized(lock) { applicationContext = app }
        ensureReceiver(app)
        startLoadingResetObligations(app)
    }

    /** An attach edge, from the broadcast or the Activity's launch intent; main thread. */
    fun reportAttachment(context: Context, intent: Intent?) {
        if (intent?.action != UsbManager.ACTION_USB_DEVICE_ATTACHED) return
        val device = usbDeviceExtra(intent) ?: return
        if (!isKnown(device)) return
        // Both binder calls come before the state change, never under the lock (#782): a slow serial read must not
        // hold up the host's poll or another broadcast.
        val current = currentDevices(context)
        val serial = serialOf(device)
        synchronized(lock) {
            events += 1
            // Every validated edge is recorded for auto-start, with the serial when it was readable (#924); the shown
            // diagnostic is replaced only by the receiver the request is waiting for, or by any receiver when nothing
            // is asked and nothing connected (#647 B2).
            if (UsbAttachmentTracker.report(identity(device), current, serial)) {
                attaches += 1
                attachEpochs[device.deviceName] = attaches
                if (requests.attachReplacesDiagnostic(sourceOf(device), serial, connection != null)) {
                    // Cold Activity startup may precede native library initialization.
                    status = "${describe(device)} attached"
                    failureKind = ""
                }
            }
        }
    }

    /** WP-D5: publish diagnostic fields together for the UI's existing poll. */
    @JvmStatic
    fun deviceStatus(): String {
        // The host polls this every 250 ms, so a prompt whose answer never came is retired here, with no new request
        // and without prompting again: Connect comes back instead (#647 B9). Retired and written in one locked step,
        // so a detach's diagnostic cannot land between the two and be overwritten; logged after.
        var expired = false
        val record = synchronized(lock) {
            // A session's reopen in progress reads as the connection it replaces (#782).
            reopening?.let { return@synchronized it }
            if (requests.expireIfStale()) {
                expired = true
                status = NO_ANSWER
                failureKind = ""
            }
            recordLocked()
        }
        if (expired) logStatus(NO_ANSWER)
        return record
    }

    /** The record [deviceStatus] answers with, under [lock]. */
    private fun recordLocked(): String =
            JSONObject().put("ready", connection != null).put("text", status)
                .put("kind", failureKind).put("name", deviceLabel).put("source", connectedSource).put("serial", connectedSerial)
                .put("pending", requests.pending).put("requestedSource", requests.requestedSource)
                .put("requestedSerial", requests.requestedSerial)
                // #782: which connection is ready, so the host shows a session's receiver error only for its own.
                .put("device", attachedName.orEmpty()).put("epoch", if (connection != null) connectedEpoch else 0L)
                .put("connection", if (connection != null) connectionId else 0L).toString()

    /**
     * The kind of receiver attached right now, for the UI's existing poll: "usb", "airspy", "both" or empty.
     *
     * Reads the bus, not the permission state: listing devices needs no permission, so this answers before any
     * prompt, and the UI can start on the receiver that is actually plugged in.
     */
    @JvmStatic
    fun attachedSource(): String {
        val context = synchronized(lock) { applicationContext } ?: return ""
        val manager = context.getSystemService(Context.USB_SERVICE) as? UsbManager ?: return ""
        return UsbReceiverKind.attachedKind(manager.deviceList.values.map { it.vendorId to it.productId })
    }

    /**
     * Retained attach edge for the UI's existing poll, independent of permission: "<kind>:<device name>" with kind
     * "usb" or "airspy", so auto-start can match the receiver that was plugged in (#647 D3), or empty. When the app
     * could read the receiver's serial at the edge (permission at the attach), ":<serial>" follows, an Airspy's as
     * [UsbReceiverKind.serialOf] gives it (#924).
     */
    @JvmStatic
    fun takeAttachment(): String {
        // The Qt thread's poll: the bus is listed outside the lock, and a listing older than an attach or detach
        // applied meanwhile is dropped rather than applied, so it can never clear a newer pending edge (#782). The
        // next poll, 250 ms later, lists again.
        val (context, seen) = synchronized(lock) { applicationContext to events }
        if (context == null) return ""
        val current = currentDevices(context)
        return synchronized(lock) { if (events != seen) "" else UsbAttachmentTracker.take(current) }
    }

    private fun identity(device: UsbDevice) =
        UsbAttachmentTracker.Identity(device.deviceName, device.vendorId, device.productId)

    private fun currentDevices(context: Context): Set<UsbAttachmentTracker.Identity> {
        val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        return manager.deviceList.values.map { identity(it) }.toSet()
    }

    /** Whether a descriptor has been handed to the engine. */
    @JvmStatic
    fun isReady(): Boolean = synchronized(lock) { connection != null }

    /**
     * Find an attached SDR and make it usable, prompting for permission if needed.
     *
     * Safe to call repeatedly; the outcome shows up in [statusText] and [isReady]
     * because the permission dialog answer arrives asynchronously.
     */
    @JvmStatic
    fun requestAccess(context: Context) {
        // From the Qt thread: run by the broker's owner, so it cannot change the connection in the middle of a
        // session's swap or a broadcast (#782).
        onMain {
            // The request already made comes first (its serial included), then the connected receiver, then the bus
            // (#647 B10): a plain Connect after an Airspy request never opens whichever RTL-SDR happens to be listed first.
            val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
            val bus = manager.deviceList.values.filter { isKnown(it) }.map { sourceOf(it) }
            val (source, serial) = synchronized(lock) { requests.accessTarget(if (connection != null) connectedSource else "", bus) }
            requestDevice(context, source, serial, hop = false)
        }
    }

    @JvmStatic
    fun requestAccessForSource(context: Context, source: String, serial: String) {
        onMain { requestDevice(context, source, serial, hop = false) }
    }

    /**
     * Body of [requestAccessForSource]. [hop] is the serial search moving on from a granted device that carries
     * another serial: the same request, so it keeps its generation.
     */
    private fun requestDevice(context: Context, source: String, serial: String, hop: Boolean) {
        if (source != "usb" && source != "airspy") return
        if (!releaseForSwitch(source, serial)) return
        synchronized(lock) { requests.select(source, serial) }

        val appContext = context.applicationContext
        ensureReceiver(appContext)
        val manager = appContext.getSystemService(Context.USB_SERVICE) as UsbManager
        // Two readable dongles with the serial asked for cannot be told apart: refused, a ready one included.
        if (refusedTwins(manager, source, serial)) return

        if (isReady()) {
            // Rewritten even though nothing changes: a failure written while ready (a refused switch, a stale
            // attach) must not outlive the request that finds the receiver ready (#647 B4).
            setStatus("Ready: ${synchronized(lock) { connectedLabel }}")
            return
        }

        val device = candidate(manager, source, serial)
        if (device == null) {
            setStatus(notFoundText(source, serial), "detached")
            return
        }

        if (manager.hasPermission(device)) {
            synchronized(lock) { requests.aim(device.deviceName) }
            open(appContext, device)
            return
        }

        val generation = synchronized(lock) { promptGeneration(source, serial, device, hop) } ?: return
        prompt(appContext, manager, device, generation)
    }

    /**
     * Lets go of the connection when a request for [source] and [serial] needs another receiver; false, with the
     * request answered, while a session owns the one it has.
     */
    private fun releaseForSwitch(source: String, serial: String): Boolean {
        // A configured session owns its receiver before it runs (#782), as the detach and the swap ask too.
        val owned = DsdNative.nativeIsRunning() || DsdNative.nativeSessionUsesLocalReceiver() ||
            DsdNative.nativeIsUsbFdInUse()
        val switch = synchronized(lock) {
            UsbRequestState.switchFor(if (connection != null) connectedSource else "", connectedSerial, source, serial, owned)
        }
        when (switch) {
            UsbRequestState.Switch.REFUSE -> {
                // The connection works; this is an answer to the request, not a device failure (#647 B11).
                setStatus("Stop the current receiver before switching USB devices", UsbRequestState.REFUSED)
                return false
            }
            UsbRequestState.Switch.RELEASE -> release()
            UsbRequestState.Switch.KEEP -> {}
        }
        return true
    }

    /** The attached receiver a request for [source] and [serial] opens or prompts for, or null with none. */
    private fun candidate(manager: UsbManager, source: String, serial: String): UsbDevice? {
        val candidates = manager.deviceList.values.filter { isKnown(it) && sourceOf(it) == source }
        // Without a serial, a receiver the app may already use opens before another is prompted for: the bus order is
        // arbitrary on a phone, and the user has already allowed that one.
        if (serial.isEmpty()) {
            return candidates.firstOrNull { manager.hasPermission(it) } ?: candidates.firstOrNull()
        }
        return candidates.firstOrNull { manager.hasPermission(it) && matchesSerial(it, serial) } ?:
            candidates.firstOrNull { !manager.hasPermission(it) }
    }

    /** Under [lock]: the generation to prompt for [device] under, or null when a prompt is up and none is due. */
    private fun promptGeneration(source: String, serial: String, device: UsbDevice, hop: Boolean): Int? {
        // The permission broadcast can go missing — the dialog is dismissed by a
        // configuration change, or the process is backgrounded while it is up. A prompt
        // still inside its wait is not repeated; one past it has already been retired by
        // the deviceStatus() poll, so this Connect asks afresh.
        requests.expireIfStale()
        return when {
            // A Connect may already have prompted for this device between the granted reply and here.
            hop && requests.pending && requests.device == device.deviceName -> null
            hop -> requests.hop(device.deviceName)
            requests.pending -> null
            else -> requests.begin(source, serial, device.deviceName)
        }
    }

    /** Puts Android's permission prompt for [device] up; [permissionAnswered] gets the answer. */
    private fun prompt(appContext: Context, manager: UsbManager, device: UsbDevice, generation: Int) {
        setStatus("Requesting permission for ${describe(device)}")
        // One PendingIntent identity per request: the generation is both the request code and the extra the reply
        // carries back. FLAG_CANCEL_CURRENT retires a leftover with the same code (from an earlier process) rather
        // than reusing it; FLAG_MUTABLE lets the framework add the device and the answer.
        val intent = Intent(ACTION_USB_PERMISSION).setPackage(appContext.packageName).putExtra(EXTRA_GENERATION, generation)
        val flags = PendingIntent.FLAG_CANCEL_CURRENT or PendingIntent.FLAG_MUTABLE
        manager.requestPermission(device, PendingIntent.getBroadcast(appContext, generation, intent, flags))
    }

    /** The last release's worker, kept so a test can wait for it to return. */
    @Volatile
    internal var releaseWorker: Thread? = null

    /**
     * Drop the descriptor and close the connection.
     *
     * Clearing the native slot only affects the *next* open: a device the engine
     * already has wrapped in libusb keeps working, and closing the connection
     * underneath it would be a use-after-close. The close therefore happens on a
     * background thread once the engine has actually stopped — callers (a detach
     * broadcast, service teardown) must not block waiting for that, and the engine
     * may take a moment to unwind.
     *
     * Note that discovery does not come back: `rtlsdr_open_fd()` sets libusb's
     * process-global LIBUSB_OPTION_NO_DEVICE_DISCOVERY, which cannot be undone. That
     * costs nothing here, because an app cannot enumerate `/dev/bus/usb` anyway.
     */
    @JvmStatic
    fun release() {
        val detached = detachConnection() ?: return
        val worker = Thread({ closeWhenReleased(detached) }, "dsd-neo-usb-release")
        releaseWorker = worker
        worker.start()
    }

    /** A connection the broker has let go of, with its number ([connectionId] then), for whoever closes it (#963). */
    private class Detached(val connection: UsbDeviceConnection, val id: Long)

    /**
     * Forgets the connection and clears both native slots; returns it with its number, or null when there was none.
     * The slots are cleared before anything closes it: once they are, the engine either holds the descriptor (and the
     * held query says so) or can no longer take it.
     */
    private fun detachConnection(): Detached? {
        // What the last session left the attachment owing is read while the engine still names this descriptor: the
        // clears below drop it from the engine (#782).
        reconcileResetOwed()
        val detached = synchronized(lock) {
            // The number is taken with the connection, in this step: the clears below forget it.
            val current = connection?.let { Detached(it, connectionId) }
            connection = null
            attachedName = null
            connectedSource = ""
            connectedSerial = ""
            connectedVendorId = 0
            connectedProductId = 0
            connectedLabel = ""
            connectionId = 0L
            connectedEpoch = 0L
            sessionsTaken = 0
            connectedResetKnown = false
            current
        } ?: return null
        DsdNative.nativeSetUsbFd(-1, false)
        DsdNative.nativeSetAirspyUsbFd(-1)
        return detached
    }

    /**
     * Waits for the engine to let go of the released connection's own descriptor, then closes the connection.
     *
     * Bound to that descriptor (#782): [DsdNative.nativeHeldUsbFds] names the descriptor libusb has wrapped, from
     * just before the wrap until the device is closed, and the slot was cleared first, so a session that has not
     * taken it yet never will. A later session on a replacement connection holds another descriptor and keeps
     * nothing here waiting; global "a session uses the receiver" flags would, and would leak the connection after
     * the timeout. Nor is it asked whether the engine runs: an rtl_tcp, UDP or file session never takes the
     * descriptor (#647).
     *
     * If it never lets go the connection is deliberately leaked: one file descriptor
     * held for the rest of the process's life is a far better outcome than pulling it
     * out from under an in-flight USB transfer.
     */
    private fun closeWhenReleased(detached: Detached) {
        val fd = detached.connection.fileDescriptor
        var waited = 0L
        var held = heldState(fd)
        while (held != false) {
            if (waited >= releaseTimeoutMs) {
                Log.e(TAG, "engine release not seen after ${releaseTimeoutMs}ms; leaking the USB connection")
                // Written after the wait, when the stop's diagnostics window has run out: armed again first (#963).
                // A failed query says nothing about the engine, so the record does not blame it.
                val why = if (held == null) "its release could not be confirmed" else "the engine still holds the receiver"
                DsdNative.nativeArmStartupDiagnostics()
                DsdNative.nativeHostDiagnostic("usb: connection ${detached.id} stays open: $why after $releaseTimeoutMs ms")
                return
            }
            try {
                Thread.sleep(RELEASE_POLL_MS)
            } catch (e: InterruptedException) {
                Log.w(TAG, "interrupted waiting for the engine to release the descriptor", e)
                Thread.currentThread().interrupt()
                return
            }
            waited += RELEASE_POLL_MS
            held = heldState(fd)
        }
        closeRecorded(detached)
        Log.i(TAG, "usb: connection closed")
    }

    /**
     * Closes [detached], recorded by its number on either side (#963): a phone that restarts right after a Stop still
     * shows whether the close began and whether it returned. The diagnostics' window is armed before each record, so
     * both are synced as they are written however long after the stop the close comes (the release worker waits for
     * the engine first) and however long the close itself takes. The arm does not block.
     */
    private fun closeRecorded(detached: Detached) {
        DsdNative.nativeArmStartupDiagnostics()
        DsdNative.nativeHostDiagnostic("usb: closing connection ${detached.id}")
        detached.connection.close()
        DsdNative.nativeArmStartupDiagnostics()
        DsdNative.nativeHostDiagnostic("usb: connection ${detached.id} closed")
    }

    /**
     * Whether the engine holds [fd], or null when the query failed: the caller treats that as held, so nothing closes
     * under a transfer, but does not report it as one.
     */
    private fun heldState(fd: Int): Boolean? {
        val held = DsdNative.nativeHeldUsbFds() ?: return null
        return held.any { it == fd }
    }

    private fun open(context: Context, device: UsbDevice) {
        if (!isKnown(device)) return
        val wanted = synchronized(lock) { sourceOf(device) == requests.requestedSource && device.deviceName == requests.device }
        if (!wanted) return

        val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        val physical = manager.deviceList[device.deviceName] ?: return
        if (physical.vendorId != device.vendorId || physical.productId != device.productId) return
        // Below API 33 a dynamically registered receiver is implicitly exported, so a
        // broadcast claiming permission was granted is not by itself trustworthy. Ask
        // the framework rather than believing the extra.
        if (!manager.hasPermission(device)) {
            setStatus("No permission for ${describe(device)}", "permission")
            return
        }

        // Claim the slot before touching the framework. This path runs again for a
        // device we already hold — the re-prompt in requestAccess racing a late first
        // dialog result. Opening a second connection there leaks the first
        // descriptor for the life of the process and hands the engine a new fd while
        // libusb is still transferring on the old one; repeat it and the process runs
        // out of descriptors. hasPermission above cannot catch this: permission
        // genuinely is held.
        val serial = synchronized(lock) { requests.requestedSerial }
        if (serial.isNotEmpty() && !matchesSerial(device, serial)) {
            requestDevice(context, sourceOf(device), serial, hop = true)
            return
        }
        // A grant can make a second dongle with the serial asked for readable.
        if (refusedTwins(manager, sourceOf(device), serial)) return
        synchronized(lock) {
            if (connection != null || opening) {
                Log.i(TAG, "usb: already holding a descriptor; ignoring a duplicate open")
                return
            }
            opening = true
        }
        try {
            openClaimed(manager, device)
        } finally {
            synchronized(lock) { opening = false }
        }
    }

    /** Product and VID:PID of the connected receiver when it is of kind [source] ("usb" or "airspy"), else null. */
    @JvmStatic
    fun diagnosticsLabel(source: String): String? =
        synchronized(lock) { UsbReceiverKind.labelFor(source, if (connection != null) connectedSource else "", diagnosticsLabel) }

    /** Body of [open], with the open slot claimed so nothing else can install one. */
    private fun openClaimed(manager: UsbManager, device: UsbDevice) {
        val label = String.format("%s %04x:%04x", describe(device), device.vendorId, device.productId)
        synchronized(lock) {
            deviceLabel = describe(device)
            diagnosticsLabel = label
        }
        // The open is a step into the kernel's USB stack: re-arm the durable start window here too, since a
        // permission dialog can outlast the one the start opened (issue #745).
        DsdNative.nativeArmStartupDiagnostics()
        DsdNative.nativeHostDiagnostic("usb: opening $label")
        val opened = try {
            manager.openDevice(device)
        } catch (e: SecurityException) {
            setStatus("No permission for ${describe(device)}", "permission")
            return
        }
        if (opened == null) {
            // Recheck after open: detach or permission revocation can race it.
            when {
                !manager.deviceList.containsKey(device.deviceName) ->
                    setStatus("Device detached: ${describe(device)}", "detached")
                !manager.hasPermission(device) ->
                    setStatus("No permission for ${describe(device)}", "permission")
                else -> setStatus("Android could not open ${describe(device)} (open_failed).", "open_failed")
            }
            return
        }

        val fd = opened.fileDescriptor
        if (fd < 0) {
            opened.close()
            setStatus("No descriptor for ${describe(device)} (open_failed)", "open_failed")
            return
        }

        if (!manager.deviceList.containsKey(device.deviceName)) { opened.close(); return }
        val serial = serialOf(device)
        applyResetObligations()
        var reset = ResetCheck(owes = false, dropped = false)
        val rc = synchronized(lock) {
            if (sourceOf(device) != requests.requestedSource || device.deviceName != requests.device ||
                !requests.satisfiedBy(sourceOf(device), serial)) {
                DsdNative.STATUS_ERROR
            } else {
                val epoch = attachEpochs[device.deviceName] ?: 0L
                reset = owesReset(device, serial)
                val result = publish(sourceOf(device), fd, reset.owes)
                if (result == DsdNative.STATUS_OK) {
                    connection = opened
                    attachedName = device.deviceName
                    connectedSource = sourceOf(device)
                    connectedSerial = serial
                    connectedVendorId = device.vendorId
                    connectedProductId = device.productId
                    connectedLabel = describe(device)
                    connections += 1
                    connectionId = connections
                    connectedEpoch = epoch
                    sessionsTaken = 0
                    connectedResetKnown = resetObligationsLoaded || reset.owes
                }
                result
            }
        }
        if (rc != DsdNative.STATUS_OK) {
            opened.close()
            setStatus("Engine rejected the descriptor ($rc)", "open_failed")
            return
        }
        noteResetCheck(reset, describe(device))
        setStatus("Ready: ${describe(device)}")
    }

    /**
     * Hands the engine [fd] for a receiver of kind [source]. [resetFirst] asks the RTL-SDR open that takes it to reset
     * the device first, for an attachment that owes a reset (#782); the engine binds it to [fd].
     */
    private fun publish(source: String, fd: Int, resetFirst: Boolean): Int =
        if (source == UsbReceiverKind.AIRSPY) {
            DsdNative.nativeSetAirspyUsbFd(fd)
        } else {
            DsdNative.nativeSetUsbFd(fd, resetFirst)
        }

    /** Whether an open's descriptor goes with a reset, and whether the check dropped an entry for another device. */
    private class ResetCheck(val owes: Boolean, val dropped: Boolean)

    /** Whether [device], with [serial], owes a USB reset before it is opened; under [lock]. Only an RTL-SDR's open can reset it. */
    private fun owesReset(device: UsbDevice, serial: String): ResetCheck {
        if (sourceOf(device) != UsbReceiverKind.RTL) return ResetCheck(owes = false, dropped = false)
        val before = resetObligations.entries.size
        val owes = resetObligations.owes(device.deviceName, device.vendorId, device.productId, serial)
        return ResetCheck(owes, dropped = resetObligations.entries.size != before)
    }

    /** After the publish: says when the descriptor went with a reset, and stores a drop the check made. */
    private fun noteResetCheck(check: ResetCheck, label: String) {
        if (check.owes) {
            DsdNative.nativeHostDiagnostic("usb: $label owes a USB reset; the engine resets it before opening it")
        }
        if (check.dropped) saveResetObligations()
    }

    /**
     * Records on the connected RTL-SDR's attachment whether its dongle owes a USB reset, as the engine says for the
     * descriptor it was handed (#782): set by a stall, cleared by samples since or a reset that succeeded. The engine's
     * answer names a descriptor, so it only ever applies to the connection that has it. A "no" for a descriptor
     * published before the stored obligations were applied clears nothing: the engine was never handed what loaded
     * later, so it is kept for the next descriptor ([connectedResetKnown], gate r1 G1). Main thread; persisted when it
     * changed.
     */
    private fun reconcileResetOwed() {
        val owedFd = DsdNative.nativeUsbResetOwed()
        val (changed, owes, label) = synchronized(lock) {
            val open = connection
            if (open == null || connectedSource != UsbReceiverKind.RTL) return
            val owes = owedFd >= 0 && owedFd == open.fileDescriptor
            if (owes) {
                connectedResetKnown = true
            } else if (!connectedResetKnown) {
                return
            }
            val attachment = UsbResetObligations.Attachment(
                attachedName.orEmpty(), connectedVendorId, connectedProductId, connectedSerial
            )
            Triple(resetObligations.record(attachment, owes), owes, connectedLabel)
        }
        if (!changed) return
        logStatus(if (owes) "$label owes a USB reset before its next open" else "$label no longer owes a USB reset")
        saveResetObligations()
    }

    /**
     * After a session ended, from its worker: records what it left its RTL-SDR owing (#782), on the main thread, so a
     * process that dies before the next start still keeps it, and replaces the connection when the session retired it
     * (#963). A start reads both again on its own before it takes the connection.
     */
    @JvmStatic
    fun noteSessionEnded() {
        onMain {
            reconcileResetOwed()
            replaceRetired()
        }
    }

    /**
     * Whether the engine retired descriptor [fd] of a receiver of kind [source] (#963): its receiver stopped completing
     * USB transfers, and the engine never opens that connection again. The answer is bound to the publish, so a fresh
     * connection that reuses the number is not retired. An unreadable answer counts as not retired: the engine refuses a
     * retired connection itself, and the start then fails as an open that failed.
     */
    private fun isRetired(source: String, fd: Int): Boolean {
        val retired = DsdNative.nativeRetiredUsbFds() ?: return false
        val slot = if (source == UsbReceiverKind.AIRSPY) 1 else 0
        return fd >= 0 && retired.size > slot && retired[slot] == fd
    }

    /** The connection, read in one locked step for a take or a replacement; null when there is none of kind [source]. */
    private fun heldOf(source: String): Held? = synchronized(lock) {
        val open = connection
        if (open == null || connectedSource != source) {
            null
        } else {
            Held(attachedName.orEmpty(), connectedSerial, connectedLabel, connectedEpoch, connectionId, sessionsTaken, open.fileDescriptor)
        }
    }

    /**
     * After a session ended: a connection it retired is replaced now, so the receiver reads as ready on a usable
     * connection (#963). Left for the next take while a session still owns the receiver; main thread.
     */
    private fun replaceRetired() {
        val source = synchronized(lock) { if (connection != null) connectedSource else "" }
        val held = heldOf(source) ?: return
        if (!isRetired(source, held.fd)) return
        if (DsdNative.nativeSessionUsesLocalReceiver() || DsdNative.nativeIsUsbFdInUse()) return
        val context = synchronized(lock) { applicationContext } ?: return
        logStatus("${held.label} stopped completing USB transfers; replacing its connection")
        reopen(context, source, held, forSession = false)
    }

    /**
     * At process start (#782): reads the stored obligations on the storage thread, then applies them on the main
     * thread ([applyResetObligations]). Once per process.
     */
    private fun startLoadingResetObligations(context: Context) {
        val file = obligationsFile(context)
        val load = synchronized(lock) {
            if (resetObligationsLoad != null) return
            FutureTask { readResetObligations(file) }.also { resetObligationsLoad = it }
        }
        storage().execute {
            load.run()
            onMain { applyResetObligations() }
        }
    }

    private fun readResetObligations(file: File): String = try {
        if (file.isFile) file.readText() else ""
    } catch (e: IOException) {
        Log.w(TAG, "usb: could not read the stored USB reset obligations", e)
        ""
    }

    /**
     * Applies the stored obligations, keeping those whose device is attached now with the same VID:PID (#782). Main
     * thread, once. The storage thread posts it when its read is done, and an open calls it first, so the first
     * descriptor published is handed with what storage held: should the read still be running, the open waits for it
     * (at most [resetObligationsLoadWaitMs]; past that it goes without, and the posted apply applies it later).
     */
    private fun applyResetObligations() {
        val load = synchronized(lock) { if (resetObligationsLoaded) null else resetObligationsLoad } ?: return
        val text = try {
            load.get(resetObligationsLoadWaitMs, TimeUnit.MILLISECONDS)
        } catch (_: TimeoutException) {
            Log.w(TAG, "usb: the stored USB reset obligations are not read yet; opening without them")
            return
        } catch (_: ExecutionException) {
            ""
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
            return
        }
        val app = synchronized(lock) { applicationContext } ?: return
        val manager = app.getSystemService(Context.USB_SERVICE) as? UsbManager ?: return
        // The listing is a binder call: outside the lock.
        val attached = manager.deviceList.values.associate { it.deviceName to (it.vendorId to it.productId) }
        val (rewrite, entries) = synchronized(lock) {
            if (resetObligationsLoaded) return
            resetObligationsLoaded = true
            resetObligations.restore(text, attached) to resetObligations.entries
        }
        for (entry in entries) {
            DsdNative.nativeHostDiagnostic("usb: ${entry.name} still owes a USB reset from an earlier process")
        }
        // Storage lacks a change this process made while it was read, or holds an entry the restore dropped (G2).
        if (rewrite) saveResetObligations()
    }

    /**
     * Stores the obligations: the record is encoded here, on the main thread, and written on the storage thread (a
     * temporary file renamed over the old one), in the order the changes were made. Nothing is written before the
     * stored record was applied; a change made before then is written with the merged record when it is
     * ([applyResetObligations]).
     */
    private fun saveResetObligations() {
        val (app, text) = synchronized(lock) {
            if (!resetObligationsLoaded) return
            applicationContext to resetObligations.encode()
        }
        val file = obligationsFile(app ?: return)
        storage().execute {
            val temporary = File(file.parentFile, "${file.name}.tmp")
            try {
                temporary.writeText(text)
                // Files.move, not File.renameTo: renameTo refuses to replace an existing file on some platforms.
                Files.move(
                    temporary.toPath(),
                    file.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (e: IOException) {
                Log.w(TAG, "usb: could not store the USB reset obligations", e)
            }
        }
    }

    private fun obligationsFile(context: Context) = File(context.noBackupFilesDir, RESET_OBLIGATIONS_FILE)

    /** The connection a start found, read in one locked step. */
    private class Held(
        val name: String,
        val serial: String,
        val label: String,
        val epoch: Long,
        val id: Long,
        val sessions: Int,
        val fd: Int,
    )

    /**
     * A start's take of its local receiver [source] ("usb" or "airspy"), on the main thread between the service's
     * IDLE->STARTING and nativeConfigure() (#782). Nothing else can change the broker meanwhile: the broadcasts and
     * the Qt thread's requests run on this thread too.
     *
     * - No connection of that kind: nothing to take, and the start goes on as before.
     * - The previous session still owns a receiver (configured, or the descriptor still wrapped): refused, as
     *   "previous session still stopping".
     * - A connection no session took yet, and not retired: this session takes it.
     * - One a session already took, or one the engine retired (#963; a session configured from the saved settings
     *   alone can take and retire it without a take here): one transaction closes it and opens the same UsbDevice
     *   again (no prompt while permission holds), then publishes the new descriptor. A descriptor the last session
     *   left unusable is never reused (the reporter's "Failed to open rtlsdr device from descriptor"). If the device
     *   is gone, permission was revoked or the open fails, the start fails before configure with that kind, and the
     *   broker reads not ready: Connect or Retry takes the normal request path.
     *
     * [serial] is the RTL-SDR serial the start's own arguments name (UsbReceiverKind.rtlSerialOf(), "" for none), so an
     * "-i rtl:serial=B" among the Advanced options is honoured whatever the saved system asked for. A connection to
     * another dongle is not the session's: the broker is asked for that serial as Connect asks ([requestDevice]),
     * which opens it at once when permission holds, or prompts for it and fails the start with the broker's reason.
     * Two readable dongles with that serial refuse the start. The engine checks the descriptor's serial again.
     */
    internal fun takeForSession(context: Context, source: String, serial: String = ""): UsbSessionTake {
        if (source != UsbReceiverKind.RTL && source != UsbReceiverKind.AIRSPY) return UsbSessionTake()
        if (source == UsbReceiverKind.RTL && serial.isNotEmpty()) {
            takeBySerial(context, source, serial)?.let { return it }
        }
        val held = heldOf(source) ?: return UsbSessionTake()
        if (DsdNative.nativeSessionUsesLocalReceiver() || DsdNative.nativeIsUsbFdInUse()) {
            return UsbSessionTake.failed(
                UsbSessionTake.PREVIOUS_STOPPING,
                "usb: ${held.label} is still held by the previous session; not reopened"
            )
        }
        val retired = isRetired(source, held.fd)
        if (held.sessions == 0 && !retired) {
            synchronized(lock) { sessionsTaken = 1 }
            DsdNative.nativeHostDiagnostic("usb: the session takes ${held.label} (connection ${held.id})")
            return UsbSessionTake(device = held.name, epoch = held.epoch, connection = held.id)
        }
        if (retired) {
            logStatus("${held.label} stopped completing USB transfers; replacing its connection")
        }
        return reopen((synchronized(lock) { applicationContext } ?: context.applicationContext), source, held, forSession = true)
    }

    /**
     * The part of [takeForSession] for a start whose arguments name RTL-SDR [serial]: null when the connection is to
     * that dongle (or now is, opened without a prompt), so the take goes on with it; else the start's failure. The
     * connection is left as the request leaves it, so Connect or Retry continues from there.
     */
    private fun takeBySerial(context: Context, source: String, serial: String): UsbSessionTake? {
        val app = synchronized(lock) { applicationContext } ?: context.applicationContext
        val manager = app.getSystemService(Context.USB_SERVICE) as UsbManager
        if (refusedTwins(manager, source, serial)) {
            return UsbSessionTake.failed(
                UsbSessionTake.USB_SERIAL_DUPLICATE,
                "usb: more than one RTL-SDR carries serial $serial; not opened",
                message = duplicateSerialText(twinCount(manager, source, serial), serial),
            )
        }
        if (connectedTo(source, serial)) return null
        if (DsdNative.nativeSessionUsesLocalReceiver() || DsdNative.nativeIsUsbFdInUse()) {
            return UsbSessionTake.failed(
                UsbSessionTake.PREVIOUS_STOPPING,
                "usb: the receiver is still held by the previous session; RTL-SDR $serial not opened"
            )
        }
        DsdNative.nativeHostDiagnostic("usb: the start names RTL-SDR serial $serial; asking for it")
        requestDevice(app, source, serial, hop = false)
        if (connectedTo(source, serial)) return null
        val (kind, text, pending) = synchronized(lock) { Triple(failureKind, status, requests.pending) }
        val reason = "usb: RTL-SDR serial $serial is not connected: $text"
        return when {
            pending || kind == "permission" -> UsbSessionTake.failed(UsbSessionTake.USB_PERMISSION, reason)
            // The request found no attached dongle with the serial (notFoundText()).
            kind == "detached" ->
                UsbSessionTake.failed(UsbSessionTake.USB_SERIAL_MISSING, reason, message = missingSerialText(serial))
            else -> UsbSessionTake.failed(UsbSessionTake.USB_OPEN_FAILED, reason)
        }
    }

    /**
     * Why a start naming RTL-SDR [serial] could not take a dongle that [count] readable dongles carry, and the fix: the
     * failure card leads with it. rtl_eeprom runs on a computer; Android has no tool to write a dongle's serial.
     */
    private fun duplicateSerialText(count: Int, serial: String) =
        "$count RTL-SDRs have serial $serial, so the app cannot tell which one to open. Unplug the extra one, or give " +
            "each its own serial with rtl_eeprom -s on a computer."

    /** Why a start naming RTL-SDR [serial] found no dongle that carries it, and the fix. */
    private fun missingSerialText(serial: String) =
        "No RTL-SDR with serial $serial is plugged in. Plug it in, or change the serial in the source's settings."

    /** Whether the ready connection is to a receiver of kind [source] carrying [serial], compared as the kind's own. */
    private fun connectedTo(source: String, serial: String): Boolean = synchronized(lock) {
        connection != null && connectedSource == source && UsbReceiverKind.sameSerial(source, connectedSerial, serial)
    }

    /**
     * Body of [takeForSession] for a connection a session already took: close it, open the device again, publish.
     * The UI's poll reads the record from before it meanwhile ([reopening]), never the gap between the old
     * connection's close and the new one's publish as a receiver that is not ready; a failed reopen then publishes its
     * own record.
     */
    private fun reopen(context: Context, source: String, held: Held, forSession: Boolean): UsbSessionTake {
        synchronized(lock) { reopening = recordLocked() }
        try {
            return reopenHeld(context, source, held, forSession)
        } finally {
            synchronized(lock) { reopening = null }
        }
    }

    /**
     * Body of [reopen]. [forSession]: a start's take, which the new connection is then taken by; otherwise a retired
     * connection's replacement after its session ([replaceRetired]), which no session has taken yet.
     */
    private fun reopenHeld(context: Context, source: String, held: Held, forSession: Boolean): UsbSessionTake {
        val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        // Binder calls, all before the state changes below and none under the lock.
        val listed = manager.deviceList[held.name]?.takeIf { isKnown(it) && sourceOf(it) == source }
        val permitted = listed != null && manager.hasPermission(listed)
        // The serial, readable only with permission, tells a device that took over the name since from this one.
        val device = listed?.takeIf { !permitted || held.serial.isEmpty() || matchesSerial(it, held.serial) }
        // The old connection goes first whatever comes next: the engine is idle (checked above), so nothing holds it.
        // closeRecorded() arms the diagnostics' window before its close (#963), so the close's records are synced.
        detachConnection()?.let(::closeRecorded)
        if (device == null) {
            setStatus("Device detached: ${held.label}", "detached")
            return UsbSessionTake.failed(UsbSessionTake.USB_GONE, "usb: ${held.label} is no longer attached; not reopened")
        }
        if (!permitted) {
            setStatus("No permission for ${describe(device)}", "permission")
            return UsbSessionTake.failed(UsbSessionTake.USB_PERMISSION, "usb: no permission to reopen ${held.label}")
        }
        val label = String.format("%s %04x:%04x", describe(device), device.vendorId, device.productId)
        DsdNative.nativeArmStartupDiagnostics()
        DsdNative.nativeHostDiagnostic("usb: reopening $label for the new session")
        val opened = try {
            manager.openDevice(device)
        } catch (_: SecurityException) {
            null
        }
        if (opened == null) return reopenFailed(manager, device, label)
        val reset = installReopened(source, held, device, opened, forSession)
        if (reset == null) {
            opened.close()
            setStatus("No descriptor for ${describe(device)} (open_failed)", "open_failed")
            return UsbSessionTake.failed(UsbSessionTake.USB_OPEN_FAILED, "usb: no usable descriptor for $label")
        }
        val id = synchronized(lock) { connectionId }
        noteResetCheck(reset, held.label)
        DsdNative.nativeHostDiagnostic(
            if (forSession) "usb: the session takes $label (connection $id, reopened)" else "usb: $label reopened (connection $id)"
        )
        return UsbSessionTake(device = device.deviceName, epoch = held.epoch, connection = id)
    }

    /** Why Android would not reopen [device]. As openClaimed() rechecks: a detach or a revocation can race the open. */
    private fun reopenFailed(manager: UsbManager, device: UsbDevice, label: String): UsbSessionTake = when {
        !manager.deviceList.containsKey(device.deviceName) -> {
            setStatus("Device detached: ${describe(device)}", "detached")
            UsbSessionTake.failed(UsbSessionTake.USB_GONE, "usb: $label went away while it was reopened")
        }
        !manager.hasPermission(device) -> {
            setStatus("No permission for ${describe(device)}", "permission")
            UsbSessionTake.failed(UsbSessionTake.USB_PERMISSION, "usb: no permission to reopen $label")
        }
        else -> {
            setStatus("Android could not open ${describe(device)} (open_failed).", "open_failed")
            UsbSessionTake.failed(UsbSessionTake.USB_OPEN_FAILED, "usb: Android could not reopen $label")
        }
    }

    /**
     * Publishes the reopened connection's descriptor and makes it the connection, in one locked step; returns what
     * its attachment owed, or null when the engine has no usable descriptor from it.
     */
    private fun installReopened(
        source: String,
        held: Held,
        device: UsbDevice,
        opened: UsbDeviceConnection,
        forSession: Boolean,
    ): ResetCheck? {
        val fd = opened.fileDescriptor
        applyResetObligations()
        if (fd < 0) return null
        return synchronized(lock) {
            // The obligation the session just ended left travels to the new descriptor (#782).
            val reset = owesReset(device, held.serial)
            if (publish(source, fd, reset.owes) != DsdNative.STATUS_OK) {
                null
            } else {
                connection = opened
                attachedName = device.deviceName
                connectedSource = source
                connectedSerial = held.serial
                connectedVendorId = device.vendorId
                connectedProductId = device.productId
                connectedLabel = held.label
                connections += 1
                connectionId = connections
                connectedEpoch = held.epoch
                sessionsTaken = if (forSession) 1 else 0
                connectedResetKnown = resetObligationsLoaded || reset.owes
                reset
            }
        }
    }

    private fun ensureReceiver(context: Context) {
        synchronized(receiverLock) {
            if (receiverRegistered) {
                return
            }
            val filter = IntentFilter().apply {
                addAction(ACTION_USB_PERMISSION)
                addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
                addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
            }
            try {
                // Not exported on every API level: below 33, where the platform has no such flag, ContextCompat asks
                // each sender for a permission only this app holds. The system's own broadcasts pass either way.
                ContextCompat.registerReceiver(context, receiver, filter, ContextCompat.RECEIVER_NOT_EXPORTED)
            } catch (e: RuntimeException) {
                // Marking it registered anyway would be permanent: every later
                // requestAccess would skip registration, so no permission result and no
                // detach would ever be delivered again and the UI would sit on
                // "Requesting permission…" for the rest of the process's life.
                Log.e(TAG, "could not register the USB receiver; will retry", e)
                return
            }
            receiverRegistered = true
        }
    }

    /** [device]'s serial as its kind is matched ([UsbReceiverKind.serialOf]), or "" without permission to read it. */
    private fun serialOf(device: UsbDevice): String = try {
        UsbReceiverKind.serialOf(sourceOf(device), device.serialNumber)
    } catch (_: SecurityException) { "" }

    private fun matchesSerial(device: UsbDevice, serial: String): Boolean =
        UsbReceiverKind.sameSerial(sourceOf(device), serialOf(device), serial)

    /** What a request for [serial] on a receiver of kind [source] says when no such receiver is attached. */
    private fun notFoundText(source: String, serial: String): String = when {
        serial.isNotEmpty() && source == UsbReceiverKind.AIRSPY -> "Requested Airspy serial not found"
        serial.isNotEmpty() -> "Requested RTL-SDR serial not found"
        source == UsbReceiverKind.AIRSPY -> "No Airspy attached"
        else -> "No RTL-SDR attached"
    }

    /**
     * Refuses a request for the RTL-SDR with [serial] when two or more attached dongles this app may read carry it
     * (rtl_eeprom writes any serial, and many dongles ship with 00000001): the engine could not tell which one it was
     * handed. A dongle without permission reads no serial, so it never counts. True when refused.
     */
    private fun refusedTwins(manager: UsbManager, source: String, serial: String): Boolean {
        if (source != UsbReceiverKind.RTL || serial.isEmpty()) return false
        val twins = twinCount(manager, source, serial)
        if (twins < 2) return false
        setStatus(twinsText(twins, serial), UsbRequestState.REFUSED)
        return true
    }

    /** How many attached receivers of kind [source] this app may read carry [serial]. */
    private fun twinCount(manager: UsbManager, source: String, serial: String): Int =
        manager.deviceList.values.count {
            isKnown(it) && sourceOf(it) == source && manager.hasPermission(it) && matchesSerial(it, serial)
        }

    private fun twinsText(count: Int, serial: String) =
        "$count RTL-SDRs carry serial $serial; give each its own with rtl_eeprom -s"

    private fun sourceOf(device: UsbDevice): String = UsbReceiverKind.sourceOf(device.vendorId, device.productId)

    // See UsbReceiverKind.isKnown: id-only, so hubs and other accessories never count.
    private fun isKnown(device: UsbDevice): Boolean = UsbReceiverKind.isKnown(device.vendorId, device.productId)

    private fun describe(device: UsbDevice): String =
        device.productName ?: String.format("%04x:%04x", device.vendorId, device.productId)

    private fun setStatus(text: String, kind: String = "") {
        synchronized(lock) {
            status = text
            failureKind = kind
        }
        logStatus(text)
    }

    private fun logStatus(text: String) {
        Log.i(TAG, "usb: $text")
        DsdNative.nativeHostDiagnostic("usb: $text")
    }

    // Any app can start the exported activity with a USB_DEVICE_ATTACHED intent; the receiver is not exported, and
    // ATTACHED and DETACHED are protected broadcasts. An extra that cannot be unparcelled throws here, on API 33+ past
    // IntentExtras' probe, since values unparcel one at a time there; that is no device, never a crash of the running
    // decoder (#831 B9).
    @Suppress("DEPRECATION")
    private fun usbDeviceExtra(intent: Intent): UsbDevice? = try {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
        } else {
            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
        }
    } catch (e: RuntimeException) {
        null
    }
}
