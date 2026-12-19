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

/* The read-back of the burst the frame sync just accepted, @p lookback dibits (DSD_X2TDMA_VOICE_READBACK or
   DSD_X2TDMA_DATA_READBACK) ending with its sync word: the sync word from dibit_buf, as the hunt read it, and the
   dibits before it from the accept's re-read (dsd_state_x2tdma_reread()). How many of the oldest are not the stream's,
   for a decoder before it reads any symbol: what the re-read could not rebuild, or what the accept noted
   (dsd_state_sync_readback_invalid()), the larger; all of them when there is no re-read of this accept. */
unsigned int dsd_x2tdma_readback_invalid(const dsd_state* state, int lookback);

/* Read-back dibit @p pos (0 the oldest of @p lookback) at the polarity received, and its soft metric in @p soft (may
   be NULL): the re-read's for the dibits before the sync word, a hard decision's for the sync word's. A dibit the
   re-read did not write reads as 0 with no confidence. */
int dsd_x2tdma_readback_dibit(const dsd_state* state, int lookback, int pos, dsd_dibit_soft_t* soft);

#endif /* DSD_NEO_SRC_PROTOCOL_X2TDMA_X2TDMA_FRAME_H_ */
