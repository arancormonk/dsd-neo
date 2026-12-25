// SPDX-License-Identifier: GPL-3.0-or-later
package androidx.core.content

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter

object ContextCompat {
    const val RECEIVER_EXPORTED = 2
    const val RECEIVER_NOT_EXPORTED = 4

    fun registerReceiver(context: Context, receiver: BroadcastReceiver, filter: IntentFilter, flags: Int): Intent? =
        context.registerReceiver(receiver, filter, flags)
}
