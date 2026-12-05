// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The app teardown's wait for the session to give up its USB receiver (issue #979).
 *
 * The engine closes its receiver on its own thread, and that close is what powers the dongle down. QtActivity ends
 * the process as soon as main() has returned, so main() waits here, for a bounded time, while a session still owns a
 * local receiver: an exit that came first left the tuner and the demodulator running until the dongle was unplugged.
 *
 * No JNI and no Qt, so host tests build it: the ownership test and the clock reach the wait as hooks.
 */

#ifndef DSD_NEO_ANDROID_TEARDOWN_RECEIVER_H_
#define DSD_NEO_ANDROID_TEARDOWN_RECEIVER_H_

#include <cstdint>
#include <string>

namespace dsd_android {

struct RunStatus;

/** How long the teardown waits at most for the session to give up its receiver. An exit policy, not a promise: a
 * normal stop closes the receiver in a few hundred milliseconds, and one that has not after this long (a dongle that
 * needs its whole drain, a control that never completes) is left as it is, with a record saying so. */
constexpr uint64_t kReceiverReleaseWaitMs = 2000;
/** How often the wait looks. */
constexpr unsigned int kReceiverReleasePollMs = 10;

/**
 * @brief Whether the engine holds a local receiver's descriptor, the RTL-SDR's or the Airspy's.
 *
 * From before the descriptor is wrapped until the receiver is closed (rtl_device_preopened_fd_in_use(),
 * rtl_device_airspy_preopened_fd_in_use()). Always false in a build without the radio pipeline.
 */
bool receiver_descriptor_held();

/** Who owns a local USB receiver, as one look finds it. */
enum class ReceiverOwner {
    None,    /**< nobody: no descriptor is held and no session with a local receiver is pending */
    Session, /**< no descriptor is held, but a session with a local receiver has not ended */
    Open,    /**< a descriptor is held */
};

/**
 * @brief Who owns a local USB receiver: a held descriptor first, else whether @p status says a session with a local
 * receiver has not ended (RunStatus::uses_local_receiver(), from the configure's end to the run's result).
 *
 * The record covers a start whose receiver is not open yet, and stays pending until the engine's whole cleanup has
 * ended, so Session says nothing about the receiver itself: it has not been opened yet, was never going to be (a mode
 * that opens none), or was closed while the cleanup goes on (uploads still queued). This is the test the USB broker
 * makes before it touches a connection.
 */
ReceiverOwner local_receiver_owner(const RunStatus& status);

/** What the wait reads. */
struct ReceiverWaitHooks {
    ReceiverOwner (*look)();           /**< who owns a local receiver now, from one consistent look */
    uint64_t (*now_ms)();              /**< a monotonic millisecond clock */
    void (*sleep_ms)(unsigned int ms); /**< sleeps about @p ms */
};

/** How a wait ended. */
enum class ReceiverWait {
    NotOwned,          /**< nobody owned a local receiver: nothing was waited for */
    Released,          /**< the receiver was given up within the bound */
    StillOpen,         /**< the bound ran out with a descriptor still held */
    EngineNotFinished, /**< the bound ran out with no descriptor held and the session's run still pending */
};

struct ReceiverWaitResult {
    ReceiverWait outcome;
    uint64_t waited_ms; /**< the time that had passed, on the hooks' clock: when the last look began for a release,
                         * after it ended for a timeout */
};

/**
 * @brief Waits while @p hooks says somebody owns a local receiver, for at most @p bound_ms.
 *
 * Each round reads the clock and then looks once; that look alone decides the round. A deadline that has been read
 * is therefore always followed by a fresh look, so a release just before it is never reported as a timeout, and a
 * timeout's outcome is what that same look found. Between rounds it reads the clock again, since a look can take
 * time, and sleeps @p poll_ms or what is left of the bound, whichever is less, so no sleep is asked past the deadline;
 * when the look used up the bound, the last round follows without a sleep.
 */
ReceiverWaitResult wait_for_receiver(const ReceiverWaitHooks& hooks, uint64_t bound_ms, unsigned int poll_ms);

/** The teardown record of a wait whose bound ran out, without its newline; empty for any other outcome. */
std::string receiver_wait_record(const ReceiverWaitResult& result);

} // namespace dsd_android

#endif /* DSD_NEO_ANDROID_TEARDOWN_RECEIVER_H_ */
