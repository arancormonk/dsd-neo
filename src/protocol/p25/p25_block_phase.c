// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/*
 * The phase of the checked P25 control block being dispatched (<dsd-neo/protocol/p25/p25_block_phase.h>): per thread,
 * so it lives with the dispatch that names it and nothing else reads it (the P25 watchdog's ticks see none).
 */

#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>

#if defined(_MSC_VER)
#define DSD_P25_BLOCK_PHASE_THREAD_LOCAL __declspec(thread)
#else
#define DSD_P25_BLOCK_PHASE_THREAD_LOCAL _Thread_local
#endif

static DSD_P25_BLOCK_PHASE_THREAD_LOCAL int s_p25_block_phase = DSD_P25_CC_PHASE_NONE;

int
p25_block_phase(void) {
    return s_p25_block_phase;
}

int
p25_block_phase_enter(int phase) {
    const int outer = s_p25_block_phase;
    s_p25_block_phase =
        (phase == DSD_P25_CC_PHASE_FDMA || phase == DSD_P25_CC_PHASE_TDMA) ? phase : DSD_P25_CC_PHASE_NONE;
    return outer;
}

void
p25_block_phase_leave(int outer) {
    s_p25_block_phase = outer;
}
