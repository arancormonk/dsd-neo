// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

/** Android-free attach dedupe. The manager serializes access with its USB lock. */
internal object UsbAttachmentTracker {
    data class Identity(val deviceName: String, val vendorId: Int, val productId: Int)
    private val seen = mutableSetOf<Identity>()
    private var pending: Identity? = null
    /** The pending edge's serial, "" when it could not be read; never part of the edge's identity (#924). */
    private var pendingSerial = ""

    fun reconcile(current: Set<Identity>) {
        seen.retainAll(current)
        if (pending !in current) clearPending()
    }

    /**
     * An attach edge for [device], with the [serial] read at it ("" without permission to read it). A repeat of the
     * pending edge (the broadcast, then the launch intent once the system's dialog granted permission) is no new edge,
     * but adds a serial it could read and the first could not.
     */
    fun report(device: Identity, current: Set<Identity>, serial: String = ""): Boolean {
        reconcile(current)
        if (device !in current) return false
        if (!seen.add(device)) {
            if (device == pending && serial.isNotEmpty()) pendingSerial = serial
            return false
        }
        // One pending attachment: the newest validated device wins, with its own serial or none.
        pending = device
        pendingSerial = serial
        return true
    }

    fun detach(device: Identity) {
        seen.remove(device)
        if (pending == device) clearPending()
    }

    /**
     * The pending attachment as "<kind>:<device name>" (kind "usb" or "airspy"), or empty; taken once. The kind lets
     * auto-start resume only a target of the receiver that was just plugged in (#647 D3). A serial read at the edge
     * follows as ":<serial>" (#924); a device name holds no ':', so everything after the second ':' is the serial.
     */
    fun take(current: Set<Identity>): String {
        reconcile(current)
        val device = pending ?: return ""
        val serial = pendingSerial
        clearPending()
        val edge = "${UsbReceiverKind.sourceOf(device.vendorId, device.productId)}:${device.deviceName}"
        return if (serial.isEmpty()) edge else "$edge:$serial"
    }

    private fun clearPending() {
        pending = null
        pendingSerial = ""
    }
}
