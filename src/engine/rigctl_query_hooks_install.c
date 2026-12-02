// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/io/rigctl_client.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <stdint.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/platform/sockets.h"
#include "engine_hooks_install.h"

static long int
dsd_engine_rigctl_get_current_freq_hz(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    if (opts->use_rigctl != 1) {
        return 0;
    }
    if (opts->rigctl_sockfd == DSD_INVALID_SOCKET) {
        return 0;
    }
    return GetCurrentFreq(opts->rigctl_sockfd);
}

/* The peer record CachedModulation() reads is shared with the P25 watchdog's retunes, so it is read under the tick
   guard (read as is where this thread holds it already: a tick, frame dispatch, a cold-start tick); when another
   thread's tick holds it, the passband cannot be read just now (DSD_RIGCTL_PASSBAND_BUSY: the PCM noise squelch
   keeps the one it read last). A passband the record does not know (a lost reply) reads DSD_RIGCTL_PASSBAND_UNKNOWN. */
static int32_t
dsd_engine_rigctl_get_passband_hz(const dsd_opts* opts) {
    if (!opts || opts->use_rigctl != 1 || opts->rigctl_sockfd == DSD_INVALID_SOCKET) {
        return 0;
    }
    if (p25_sm_in_tick() || p25_sm_tick_guard_held_by_caller()) {
        return (int32_t)CachedModulation(opts->rigctl_sockfd).bandwidth;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        return DSD_RIGCTL_PASSBAND_BUSY;
    }
    const int bandwidth = CachedModulation(opts->rigctl_sockfd).bandwidth;
    p25_sm_tick_guard_leave();
    return (int32_t)bandwidth;
}

/* The client's confirmation is shared with the P25 watchdog's retunes as the passband record is, so it is read the same
   way; when a tick holds it, it cannot be read just now and the frequency last sent counts as unconfirmed. */
static int
dsd_engine_rigctl_sent_freq_unconfirmed(const dsd_opts* opts) {
    if (!opts || opts->use_rigctl != 1 || opts->rigctl_sockfd == DSD_INVALID_SOCKET
        || opts->rigctl_sent_freq_hz == 0U) {
        return 0;
    }
    /* A tick, frame dispatch or a cold-start tick on this thread already holds the guard: read as is. */
    if (p25_sm_in_tick() || p25_sm_tick_guard_held_by_caller()) {
        return RigctlConfirmedFreq(opts->rigctl_sockfd) != opts->rigctl_sent_freq_hz;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        return DSD_RIGCTL_CONFIRMATION_BUSY;
    }
    const int unconfirmed = RigctlConfirmedFreq(opts->rigctl_sockfd) != opts->rigctl_sent_freq_hz;
    p25_sm_tick_guard_leave();
    return unconfirmed;
}

void
dsd_engine_rigctl_query_hooks_install(void) {
    dsd_rigctl_query_hooks hooks = {0};
    hooks.get_current_freq_hz = dsd_engine_rigctl_get_current_freq_hz;
    hooks.get_passband_hz = dsd_engine_rigctl_get_passband_hz;
    hooks.sent_freq_unconfirmed = dsd_engine_rigctl_sent_freq_unconfirmed;
    dsd_rigctl_query_hooks_set(hooks);
}
