// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_PROTOCOL_X2TDMA_X2TDMA_FRAME_H_
#define DSD_NEO_SRC_PROTOCOL_X2TDMA_X2TDMA_FRAME_H_

#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdbool.h>

enum {
    DSD_X2TDMA_MI_BITS = 72,
    DSD_X2TDMA_MI_TEXT_LEN = DSD_X2TDMA_MI_BITS + 1,
    DSD_X2TDMA_SYNC_DIBITS = 24,
    /* The dibits a burst is decoded back from at its sync: a voice burst's first slot (the other timeslot's half, the
       CACH, a frame and a half, the sync word), a data burst's CACH, payload half, slot type and sync word. */
    DSD_X2TDMA_VOICE_READBACK = 144,
    DSD_X2TDMA_DATA_READBACK = 90,
};

bool dsd_x2tdma_sync_is_data(const char* sync);
bool dsd_x2tdma_sync_is_voice(const char* sync);
void dsd_x2tdma_init_mi_placeholder(char mi[DSD_X2TDMA_MI_TEXT_LEN]);

/* Read-back dibit @p pos (0 the oldest of @p lookback, DSD_X2TDMA_VOICE_READBACK or DSD_X2TDMA_DATA_READBACK, ending
   with the sync word) of the burst the frame sync just accepted, at the polarity received, and its soft metric in
   @p soft (may be NULL): the accept's re-read for the dibits before the sync word the call read itself and the hunt
   stored as signs (dsd_state_x2tdma_reread()), with their symbols' confidences; every other dibit from dibit_buf, as
   the reader before or the hunt wrote it (a CQPSK hunt's four-level decisions among them), at a hard decision's
   255. */
int dsd_x2tdma_readback_dibit(const dsd_state* state, int lookback, int pos, dsd_dibit_soft_t* soft);

#endif /* DSD_NEO_SRC_PROTOCOL_X2TDMA_X2TDMA_FRAME_H_ */
