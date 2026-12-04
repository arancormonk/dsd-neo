// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief In-process view of the JNI lifecycle layer, for the Qt host.
 *
 * The service drives the engine over JNI; the Qt host lives in the same library and
 * reads the state back directly instead of paying for a JNI round trip.
 */

#ifndef DSD_NEO_ANDROID_DSDNEO_JNI_H_
#define DSD_NEO_ANDROID_DSDNEO_JNI_H_

#include "teardown_receiver.h"

namespace dsd_android {

/** @brief Whether the engine loop is currently turning. */
bool engine_is_running(void);

/**
 * @brief The app's teardown asks the engine to stop (issue #979): main() calls it once its event loop has returned.
 *
 * What DsdNative.nativeStop(false, "lifecycle") does, from the Qt thread and with no JNI call, so the engine unwinds
 * while Qt's teardown runs, also when the loop ended before the Activity's own teardown asked (a window close the
 * background move refused). From here on nativeRun admits no run: a start still being configured is given up when it
 * reaches it. Safe before an engine exists, and more than once.
 */
void request_teardown_stop(void);

/**
 * @brief Who owns a local USB receiver now: teardown_receiver.h's local_receiver_owner() over the live run record,
 * read under the short lifecycle lock.
 */
ReceiverOwner session_receiver_owner(void);

} // namespace dsd_android

#endif /* DSD_NEO_ANDROID_DSDNEO_JNI_H_ */
