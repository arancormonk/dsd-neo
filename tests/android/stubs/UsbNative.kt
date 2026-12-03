// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

// The engine as the USB broker sees it: descriptor slots, whether a session uses the local receiver, which
// descriptors it holds, and stops.
object DsdNative {
    const val STATUS_OK = 0
    const val STATUS_ERROR = -1
    @Volatile var running = false
    @Volatile var sessionUsesLocalReceiver = false
    @Volatile var fdInUse = false
    @Volatile var usbFd = -1
    @Volatile var airspyFd = -1
    @Volatile var resetFirst = false
    /** What nativeUsbResetOwed() answers: as the engine binds it, the last publish's, then whatever a test sets. */
    @Volatile var resetOwed = -1
    /** The reset request of every RTL-SDR publish, in order. */
    val publishedResetFirst = CopyOnWriteArrayList<Boolean>()
    /** What nativeHeldUsbFds() answers: { RTL-SDR, Airspy }, -1 for none. */
    @Volatile var held = intArrayOf(-1, -1)
    /** When set, nativeHeldUsbFds() fails (null), as a failed JNI call does. */
    @Volatile var heldQueryFails = false
    /**
     * What nativeRetiredUsbFds() answers, { RTL-SDR, Airspy }, -1 for none: as the engine binds a retirement to the
     * publish it was taken at, every publish to a slot clears that slot's entry; a test retires one by setting it.
     */
    @Volatile var retired = intArrayOf(-1, -1)
    /** When set, nativeRetiredUsbFds() fails (null), as a failed JNI call does. */
    @Volatile var retiredQueryFails = false
    /** How many times nativeHeldUsbFds() was asked: a test waits for the deferred close to ask again, not for time. */
    val heldQueries = AtomicInteger()
    /** Every descriptor published to a slot, in order (clears included). */
    val published = CopyOnWriteArrayList<Int>()
    val stopCauses = CopyOnWriteArrayList<String>()
    val diagnostics = CopyOnWriteArrayList<String>()
    /**
     * Diagnostics records ("record <text>"), startup-window arms ("arm") and connection closes ("close <fd>", from the
     * connection stub), in the order they happened, on whichever thread.
     */
    val events = CopyOnWriteArrayList<String>()
    fun nativeSetUsbFd(fd: Int, reset: Boolean): Int {
        usbFd = fd
        resetFirst = reset
        resetOwed = if (reset && fd >= 0) fd else -1
        retired = intArrayOf(-1, retired[1])
        published += fd
        if (fd >= 0) publishedResetFirst += reset
        return STATUS_OK
    }
    fun nativeSetAirspyUsbFd(fd: Int): Int {
        airspyFd = fd
        retired = intArrayOf(retired[0], -1)
        published += fd
        return STATUS_OK
    }
    fun nativeRetiredUsbFds(): IntArray? = if (retiredQueryFails) null else retired.copyOf()
    fun nativeUsbResetOwed() = resetOwed
    fun nativeHeldUsbFds(): IntArray? {
        heldQueries.incrementAndGet()
        return if (heldQueryFails) null else held.copyOf()
    }
    fun nativeIsRunning() = running
    fun nativeIsUsbFdInUse() = fdInUse
    fun nativeSessionUsesLocalReceiver() = sessionUsesLocalReceiver
    fun nativeStop(userRequested: Boolean, cause: String): Int { stopCauses += cause; return STATUS_OK }
    fun nativeHostDiagnostic(line: String) {
        diagnostics += line
        events += "record $line"
    }
    fun nativeArmStartupDiagnostics() { events += "arm" }
}
