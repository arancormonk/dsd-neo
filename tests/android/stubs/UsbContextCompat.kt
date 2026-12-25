// SPDX-License-Identifier: GPL-3.0-or-later
package androidx.core.content

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter

object ContextCompat {
    const val RECEIVER_EXPORTED = 2
    const val RECEIVER_NOT_EXPORTED = 4

    /** The flags of each registration made through here. Below API 33 only this class acts on them, not the platform. */
    val compatRegistrations = mutableListOf<Int>()

    fun registerReceiver(context: Context, receiver: BroadcastReceiver, filter: IntentFilter, flags: Int): Intent? =
        context.registerReceiver(receiver, filter, flags).also { compatRegistrations += flags }
}
