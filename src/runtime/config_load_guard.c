// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <stdint.h>

/* 64-bit counters never wrap in a session: a ticket a second for longer than the universe has existed. */
static dsd_atomic_u64 g_taken;
static dsd_atomic_u64 g_settled;

uint64_t
dsd_config_load_guard_begin(void) {
    return dsd_atomic_u64_fetch_add_release(&g_taken, 1U) + 1U;
}

uint64_t
dsd_config_load_guard_last(void) {
    return dsd_atomic_u64_load_acquire(&g_taken);
}

void
dsd_config_load_guard_settle(uint64_t ticket) {
    if (ticket == 0U) {
        return;
    }
    uint64_t seen = dsd_atomic_u64_load_relaxed(&g_settled);
    while (seen < ticket) {
        if (dsd_atomic_u64_compare_exchange_relaxed(&g_settled, &seen, ticket)) {
            return;
        }
    }
}

int
dsd_config_load_guard_held(void) {
    const uint64_t settled = dsd_atomic_u64_load_acquire(&g_settled);
    return dsd_atomic_u64_load_acquire(&g_taken) > settled;
}

void
dsd_config_load_guard_reset(void) {
    dsd_atomic_u64_store_release(&g_settled, 0U);
    dsd_atomic_u64_store_release(&g_taken, 0U);
}
