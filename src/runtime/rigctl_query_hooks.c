// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <stdint.h>

#include "dsd-neo/core/opts_fwd.h"

static dsd_rigctl_query_hooks g_rigctl_query_hooks = {0};

void
dsd_rigctl_query_hooks_set(dsd_rigctl_query_hooks hooks) {
    g_rigctl_query_hooks = hooks;
}

long int
dsd_rigctl_query_hook_get_current_freq_hz(const dsd_opts* opts) {
    if (g_rigctl_query_hooks.get_current_freq_hz) {
        return g_rigctl_query_hooks.get_current_freq_hz(opts);
    }
    return 0;
}

int
dsd_rigctl_query_hook_sent_freq_unconfirmed(const dsd_opts* opts) {
    if (g_rigctl_query_hooks.sent_freq_unconfirmed) {
        const int unconfirmed = g_rigctl_query_hooks.sent_freq_unconfirmed(opts);
        return unconfirmed == DSD_RIGCTL_CONFIRMATION_BUSY ? DSD_RIGCTL_CONFIRMATION_BUSY : (unconfirmed ? 1 : 0);
    }
    return 0;
}

int32_t
dsd_rigctl_query_hook_get_passband_hz(const dsd_opts* opts) {
    if (g_rigctl_query_hooks.get_passband_hz) {
        return g_rigctl_query_hooks.get_passband_hz(opts);
    }
    return 0;
}
