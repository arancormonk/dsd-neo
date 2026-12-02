// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#ifndef DSD_NEO_SRC_PROTOCOL_P25_P25_CC_SELECTION_H_
#define DSD_NEO_SRC_PROTOCOL_P25_P25_CC_SELECTION_H_

#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>
#include <stdint.h>

/* One control-channel frequency at which a rate-bearing tune timed out without a decoded control block: bit0 the FDMA
   rate (4800 sym/s) failed there, bit1 the TDMA rate (6000 sym/s). A frequency with neither bit has no row. */
typedef struct {
    long freq_hz;
    uint8_t failed;
} p25_cc_rate_row;

/* Session policy, deliberately outside the acquisition/no-carrier reset state. */
typedef struct {
    int require_site_cache;
    /* The control-channel rate failure rows (p25_cc_rate_note_failure()): grown on demand, the oldest dropped only past
       what a whole walk of the channel map can tune. They never write dsd_state::p25_cc_is_tdma; p25_cc_rate_pick() reads them. */
    p25_cc_rate_row* rate_rows;
    size_t rate_row_count;
    size_t rate_row_cap;
    /* Counts every failure bit set (p25_cc_rate_failure_generation()): a cache of phases cleared is good only while it
       stands, since any context sharing these rows (a trunk-scan target's own) may set a bit again. */
    uint64_t rate_failure_generation;
} p25_cc_selection;

/* The session's selection object, allocated on first use (p25_cc_rate.c); NULL when memory runs out. */
p25_cc_selection* p25_cc_selection_prepare(dsd_state* state);

#endif
