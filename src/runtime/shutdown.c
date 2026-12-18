// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/shutdown.h>
#include <stdint.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

void
dsd_request_shutdown(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    dsd_exitflag_store(1);
}

/* The host's stop for the session it is starting (dsd_host_stop_latch()); static storage starts it clear. */
static atomic_int g_host_stop_latched;

/* The exit flag's sequentially consistent store: with the latch's seq_cst accesses it orders a run's reset against a
 * host's stop (shutdown.h). dsd_exitflag_store() is a release store, which a later load may pass. */
static void
exitflag_store_seq_cst(uint8_t value) {
#if defined(__GNUC__) || defined(__clang__)
    __atomic_store_n(&exitflag, value, __ATOMIC_SEQ_CST);
#elif defined(_MSC_VER)
    /* A locked exchange is a full barrier. */
    (void)_InterlockedExchange8((volatile char*)&exitflag, (char)value);
#else
    exitflag = value;
#endif
}

void
dsd_host_stop_latch(void) {
    atomic_store(&g_host_stop_latched, 1);
    exitflag_store_seq_cst(1);
}

void
dsd_host_stop_clear(void) {
    atomic_store(&g_host_stop_latched, 0);
}

int
dsd_exitflag_reset_for_run(void) {
    exitflag_store_seq_cst(0);
    if (atomic_load(&g_host_stop_latched) != 0) {
        exitflag_store_seq_cst(1);
        return 1;
    }
    return 0;
}
