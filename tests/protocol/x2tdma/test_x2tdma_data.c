// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Focused coverage for the cached X2-TDMA data slot decoder.
 */

#include "dsd-neo/core/safe_api.h"

#include <assert.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/protocol/x2tdma/x2tdma.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_skip_calls;
static int g_skip_total;

static void
reset_fixture(dsd_opts* opts, dsd_state* state, int dibits[90]) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(dibits, 0, 90U * sizeof(dibits[0]));
    state->dibit_buf_p = dibits + 90;
    g_skip_calls = 0;
    g_skip_total = 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
skipDibit(dsd_opts* opts, dsd_state* state, int count) {
    (void)opts;
    (void)state;
    g_skip_calls++;
    g_skip_total += count;
}

static int
dibit_for_sync_char(char ch, int inverted) {
    const int decoded = (ch == '3') ? 2 : 0;
    return inverted ? (decoded ^ 2) : decoded;
}

static void
set_sync(int dibits[90], const char sync[25], int inverted) {
    for (int i = 0; i < 24; i++) {
        dibits[66 + i] = dibit_for_sync_char(sync[i], inverted);
    }
}

static void
set_slot_from_cach(int dibits[90], int slot, int inverted) {
    int decoded = (slot == 0) ? 0 : 2;
    dibits[2] = inverted ? (decoded ^ 2) : decoded;
}

static void
set_bursttype(int dibits[90], const char bursttype[5], int inverted) {
    int first = ((bursttype[0] - '0') << 1) | (bursttype[1] - '0');
    int second = ((bursttype[2] - '0') << 1) | (bursttype[3] - '0');
    dibits[63] = inverted ? (first ^ 2) : first;
    dibits[64] = inverted ? (second ^ 2) : second;
}

/* The frame sync accepted the data sync with the 90 dibits of @p dibits read back: the 66 before the sync word as its
   re-read gives them (dsd_state::x2tdma_reread, each a hard decision), the sync word in dibit_buf. dibit_buf's 66
   before the sync word hold what the hunt wrote there, the sign of each symbol only (1 or 3): what @p dibits says
   with its low bit set. */
static void
use_readback(dsd_state* state, int dibits[90]) {
    dsd_x2tdma_reread* rr = &state->x2tdma_reread;
    DSD_MEMSET(rr, 0, sizeof(*rr));
    rr->span = 66U;
    rr->count = 66U;
    rr->clock = state->symbol_clock;
    rr->epoch = state->symbol_clock_epoch;
    for (int i = 0; i < 66; i++) {
        rr->dibit[i] = (uint8_t)(dibits[i] & 3);
        rr->soft[i].reliability = 255U;
        rr->soft[i].llr[0] = (int16_t)((dibits[i] & 2) ? 255 : -255);
        rr->soft[i].llr[1] = (int16_t)((dibits[i] & 1) ? 255 : -255);
        dibits[i] |= 1;
    }
    state->dibit_buf_p = dibits + 90;
}

static void
assert_common_skip(void) {
    assert(g_skip_calls == 1);
    assert(g_skip_total == 120);
}

static void
test_data_sync_marks_slot_and_maps_bursttype(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[90];

    reset_fixture(&opts, &state, dibits);
    opts.errorbars = 0;
    set_slot_from_cach(dibits, 0, opts.inverted_x2tdma);
    set_bursttype(dibits, "0110", opts.inverted_x2tdma);
    set_sync(dibits, X2TDMA_BS_DATA_SYNC, opts.inverted_x2tdma);

    use_readback(&state, dibits);
    assert(processX2TDMAdata(&opts, &state) == 1);

    assert(state.currentslot == 0);
    assert(strcmp(state.slot0light, "[slot0]") == 0);
    assert(strcmp(state.fsubtype, " DATA Header  ") == 0);
    assert_common_skip();
}

static void
test_inverted_mobile_data_marks_slot_one(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[90];

    reset_fixture(&opts, &state, dibits);
    opts.inverted_x2tdma = 1;
    set_slot_from_cach(dibits, 1, opts.inverted_x2tdma);
    set_bursttype(dibits, "1001", opts.inverted_x2tdma);
    set_sync(dibits, X2TDMA_MS_DATA_SYNC, opts.inverted_x2tdma);

    use_readback(&state, dibits);
    assert(processX2TDMAdata(&opts, &state) == 1);

    assert(state.currentslot == 1);
    assert(strcmp(state.slot1light, "[slot1]") == 0);
    assert(strcmp(state.fsubtype, " Slot idle    ") == 0);
    assert_common_skip();
}

static void
test_unknown_burst_without_data_sync_uses_blank_subtype(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[90];

    reset_fixture(&opts, &state, dibits);
    set_slot_from_cach(dibits, 0, opts.inverted_x2tdma);
    set_bursttype(dibits, "1111", opts.inverted_x2tdma);
    set_sync(dibits, X2TDMA_BS_VOICE_SYNC, opts.inverted_x2tdma);

    use_readback(&state, dibits);
    assert(processX2TDMAdata(&opts, &state) == 1);

    assert(state.currentslot == 0);
    assert(state.slot0light[0] == '[');
    assert(state.slot0light[6] == ']');
    assert(strcmp(state.fsubtype, "              ") == 0);
    assert_common_skip();
}

/* The frame sync accepted the burst with the 60 oldest of its 90 dibits read back not the stream's (as the accept
   noted it, dsd_state_sync_readback_invalid(); or its re-read rebuilt only the newest 6 of the 66 before the sync word;
   or the re-read is another accept's: a voice sync's 120, or one a symbol was read since). Its CACH, which names the
   slot, and its slot type are among them: nothing of the burst decodes, no slot is named, and the rest of it is read
   past as a decoded burst's is. */
static void
test_burst_not_read_back_whole_decodes_nothing(void) {
    for (int c = 0; c < 4; c++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        static int dibits[90];

        reset_fixture(opts, state, dibits);
        set_slot_from_cach(dibits, 0, 0);
        set_bursttype(dibits, "0110", 0);
        set_sync(dibits, X2TDMA_BS_DATA_SYNC, 0);
        state->currentslot = 1;
        DSD_SNPRINTF(state->slot0light, sizeof state->slot0light, "%s", " slot0 ");
        DSD_SNPRINTF(state->fsubtype, sizeof state->fsubtype, "%s", "    unchanged ");
        use_readback(state, dibits);
        if (c == 0) {
            dsd_state_note_sync_readback(state, 60);
        } else if (c == 1) {
            state->x2tdma_reread.count = 6U;
        } else if (c == 2) {
            state->x2tdma_reread.span = 120U;
        } else {
            state->symbol_clock = state->x2tdma_reread.clock + 1U;
        }

        assert(processX2TDMAdata(opts, state) == 0);

        assert(state->currentslot == 1);
        assert(strcmp(state->slot0light, " slot0 ") == 0);
        assert(strcmp(state->fsubtype, "    unchanged ") == 0);
        assert_common_skip();
        free(state);
        free(opts);
    }
}

/* B2: the burst type is read from the re-read, not from the hunt's sign-only dibits in dibit_buf, where a PI header
   (0000) reads as 0101 (MBC); the slot from the re-read CACH too, the sync word from dibit_buf. */
static void
test_burst_type_comes_from_the_reread(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[90];

    reset_fixture(&opts, &state, dibits);
    set_slot_from_cach(dibits, 1, 0);
    set_bursttype(dibits, "0000", 0);
    set_sync(dibits, X2TDMA_BS_DATA_SYNC, 0);
    use_readback(&state, dibits);
    assert(dibits[63] == 1 && dibits[64] == 1);

    assert(processX2TDMAdata(&opts, &state) == 1);

    assert(state.currentslot == 1);
    assert(strcmp(state.slot1light, "[slot1]") == 0);
    assert(strcmp(state.fsubtype, " PI Header    ") == 0);
    assert_common_skip();
}

int
main(void) {
    test_data_sync_marks_slot_and_maps_bursttype();
    test_inverted_mobile_data_marks_slot_one();
    test_unknown_burst_without_data_sync_uses_blank_subtype();
    test_burst_not_read_back_whole_decodes_nothing();
    test_burst_type_comes_from_the_reread();
    printf("X2TDMA_DATA: OK\n");
    return 0;
}
