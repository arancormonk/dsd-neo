// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Dibit-capture and soft-metric stubs for frame-sync tests that do not source-list src/core/frames/dsd_dibit.c. */

#include <dsd-neo/core/dibit.h>
#include <stddef.h>
#include <stdint.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_dibit_stubs.h"

frame_sync_capture_stub_log g_frame_sync_capture_stub;

void
write_symbol_capture_record(dsd_opts* opts, dsd_state* state, int dibit, float symbol, const dsd_dibit_soft_t* soft) {
    (void)opts;
    (void)state;
    (void)soft;
    g_frame_sync_capture_stub.calls++;
    g_frame_sync_capture_stub.dibit = dibit;
    g_frame_sync_capture_stub.symbol = symbol;
}

uint8_t
dmr_compute_reliability(const dsd_state* st, float sym, dsd_dibit_slicer slicer) {
    (void)st;
    (void)sym;
    (void)slicer;
    return 255;
}

/* A hard decision's full weight, the LLR signs those of the dibit's two bits. */
static void
stub_full_weight(int dibit, dsd_dibit_soft_t* out) {
    if (out == NULL) {
        return;
    }
    out->reliability = 255;
    out->llr[0] = (int16_t)((dibit & 2) ? 255 : -255);
    out->llr[1] = (int16_t)((dibit & 1) ? 255 : -255);
}

void
dsd_dibit_soft_from_symbol(const dsd_state* state, float symbol, int dibit, dsd_dibit_slicer slicer,
                           dsd_dibit_soft_t* out) {
    (void)state;
    (void)symbol;
    (void)slicer;
    stub_full_weight(dibit, out);
}
