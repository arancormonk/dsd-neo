// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "teardown_receiver.h"

#include "run_status.h"

#ifdef USE_RADIO
#include <dsd-neo/io/rtl_device.h>
#endif

namespace dsd_android {

bool
receiver_descriptor_held() {
#ifdef USE_RADIO
    return rtl_device_preopened_fd_in_use() != 0 || rtl_device_airspy_preopened_fd_in_use() != 0;
#else
    /* No radio pipeline, so nothing can have taken a descriptor. */
    return false;
#endif
}

ReceiverOwner
local_receiver_owner(const RunStatus& status) {
    /* A held descriptor first, whatever the record says. Without the radio pipeline none can be held, and only the
     * record counts. */
#ifdef USE_RADIO
    if (receiver_descriptor_held()) {
        return ReceiverOwner::Open;
    }
#endif
    return status.uses_local_receiver() ? ReceiverOwner::Session : ReceiverOwner::None;
}

ReceiverWaitResult
wait_for_receiver(const ReceiverWaitHooks& hooks, uint64_t bound_ms, unsigned int poll_ms) {
    const uint64_t start = hooks.now_ms();
    const auto since_start = [&hooks, start]() {
        const uint64_t now = hooks.now_ms();
        return now >= start ? now - start : 0;
    };
    bool waited = false;
    for (;;) {
        /* The clock, then the look. */
        const uint64_t elapsed = since_start();
        const ReceiverOwner owner = hooks.look();
        if (owner == ReceiverOwner::None) {
            return {waited ? ReceiverWait::Released : ReceiverWait::NotOwned, elapsed};
        }
        if (elapsed >= bound_ms) {
            /* The time reported is read after this last look, which takes the lifecycle lock and can take time. */
            return {owner == ReceiverOwner::Open ? ReceiverWait::StillOpen : ReceiverWait::EngineNotFinished,
                    since_start()};
        }
        waited = true;
        /* The look takes the lifecycle lock and can take time: the sleep is sized from the clock read after it, and
         * when the look used up the bound the last look follows at once. */
        const uint64_t after_look = since_start();
        if (after_look < bound_ms) {
            const uint64_t left = bound_ms - after_look;
            hooks.sleep_ms(left < poll_ms ? static_cast<unsigned int>(left) : poll_ms);
        }
    }
}

std::string
receiver_wait_record(const ReceiverWaitResult& result) {
    const std::string after = " after " + std::to_string(result.waited_ms) + " ms; exiting";
    switch (result.outcome) {
        case ReceiverWait::StillOpen: return "teardown: the USB receiver is still open" + after;
        case ReceiverWait::EngineNotFinished: return "teardown: the session's engine has not finished" + after;
        case ReceiverWait::NotOwned:
        case ReceiverWait::Released: break;
    }
    return {};
}

} // namespace dsd_android
