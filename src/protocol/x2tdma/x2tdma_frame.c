// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "x2tdma_frame.h"
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/sync_patterns.h>
#include <stdint.h>
#include <string.h>
#include "dsd-neo/core/dibit.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

bool
dsd_x2tdma_sync_is_data(const char* sync) {
    return sync != NULL && (strcmp(sync, X2TDMA_BS_DATA_SYNC) == 0 || strcmp(sync, X2TDMA_MS_DATA_SYNC) == 0);
}

bool
dsd_x2tdma_sync_is_voice(const char* sync) {
    return sync != NULL && (strcmp(sync, X2TDMA_BS_VOICE_SYNC) == 0 || strcmp(sync, X2TDMA_MS_VOICE_SYNC) == 0);
}

void
dsd_x2tdma_init_mi_placeholder(char mi[DSD_X2TDMA_MI_TEXT_LEN]) {
    if (mi == NULL) {
        return;
    }
    DSD_MEMSET(mi, '_', DSD_X2TDMA_MI_BITS);
    mi[DSD_X2TDMA_MI_BITS] = '\0';
}

unsigned int
dsd_x2tdma_readback_invalid(const dsd_state* state, int lookback) {
    if (state == NULL || lookback <= DSD_X2TDMA_SYNC_DIBITS) {
        return lookback > 0 ? (unsigned int)lookback : 0U;
    }
    const int span = lookback - DSD_X2TDMA_SYNC_DIBITS;
    const dsd_x2tdma_reread* reread = dsd_state_x2tdma_reread(state, span);
    if (reread == NULL) {
        return (unsigned int)lookback;
    }
    const unsigned int missing = (unsigned int)(span - (int)reread->count);
    const unsigned int noted = dsd_state_sync_readback_invalid(state);
    return noted > missing ? noted : missing;
}

static void
x2tdma_soft_none(dsd_dibit_soft_t* soft) {
    if (soft != NULL) {
        soft->reliability = 0U;
        soft->llr[0] = 0;
        soft->llr[1] = 0;
    }
}

int
dsd_x2tdma_readback_dibit(const dsd_state* state, int lookback, int pos, dsd_dibit_soft_t* soft) {
    x2tdma_soft_none(soft);
    if (state == NULL || lookback <= DSD_X2TDMA_SYNC_DIBITS || pos < 0 || pos >= lookback) {
        return 0;
    }
    const int span = lookback - DSD_X2TDMA_SYNC_DIBITS;
    if (pos >= span) {
        if (state->dibit_buf_p == NULL) {
            return 0;
        }
        const int dibit = state->dibit_buf_p[pos - lookback] & 3;
        if (soft != NULL) {
            soft->reliability = 255U;
            soft->llr[0] = (int16_t)((dibit & 2) ? 255 : -255);
            soft->llr[1] = (int16_t)((dibit & 1) ? 255 : -255);
        }
        return dibit;
    }
    const dsd_x2tdma_reread* reread = dsd_state_x2tdma_reread(state, span);
    if (reread == NULL || pos < span - (int)reread->count) {
        return 0;
    }
    if (soft != NULL) {
        *soft = reread->soft[pos];
    }
    return reread->dibit[pos] & 3;
}
