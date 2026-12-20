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

/* The frame sync accepted the data sync after its call read the newest @p own of the 66 dibits before the sync word
   (and the sync word): those as its re-read gives them (dsd_state::x2tdma_reread, @p dibits' values, each a hard
   decision), while dibit_buf holds what the hunt wrote there, the sign of each symbol only (1 or 3): what @p dibits
   says with its low bit set, or with @p offset, a receiver's that reads the levels at half gain about +0.8, where only
   -3 reads below zero (the rest read 1). The older ones are dibit_buf's as @p dibits has them. */
static void
use_reread(dsd_state* state, int dibits[90], int own, int offset) {
    dsd_x2tdma_reread* rr = &state->x2tdma_reread;
    DSD_MEMSET(rr, 0, sizeof(*rr));
    rr->count = (uint16_t)own;
    rr->clock = state->symbol_clock;
    rr->epoch = state->symbol_clock_epoch;
    for (int i = 0; i < own; i++) {
        const int pos = 66 - own + i;
        rr->dibit[i] = (uint8_t)(dibits[pos] & 3);
        rr->soft[i].reliability = 255U;
        rr->soft[i].llr[0] = (int16_t)((dibits[pos] & 2) ? 255 : -255);
        rr->soft[i].llr[1] = (int16_t)((dibits[pos] & 1) ? 255 : -255);
        dibits[pos] = offset ? (dibits[pos] == 3 ? 3 : 1) : (dibits[pos] | 1);
    }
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

    assert(processX2TDMAdata(&opts, &state) == 1);

    assert(state.currentslot == 0);
    assert(state.slot0light[0] == '[');
    assert(state.slot0light[6] == ']');
    assert(strcmp(state.fsubtype, "              ") == 0);
    assert_common_skip();
}

/* The frame sync accepted the burst with the 60 oldest of its 90 dibits read back not the stream's (noCarrier() cleared
   dibit_buf fewer than 90 dibits before: dsd_state_sync_readback_invalid()). Its CACH, which names the slot, and its
   slot type are among them: nothing of the burst decodes, no slot is named, and the rest of it is read past as a
   decoded burst's is. */
static void
test_burst_not_read_back_whole_decodes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[90];

    reset_fixture(&opts, &state, dibits);
    set_slot_from_cach(dibits, 0, 0);
    set_bursttype(dibits, "0110", 0);
    set_sync(dibits, X2TDMA_BS_DATA_SYNC, 0);
    state.currentslot = 1;
    DSD_SNPRINTF(state.slot0light, sizeof state.slot0light, "%s", " slot0 ");
    DSD_SNPRINTF(state.fsubtype, sizeof state.fsubtype, "%s", "    unchanged ");
    dsd_state_note_sync_readback(&state, 60);

    assert(processX2TDMAdata(&opts, &state) == 0);

    assert(state.currentslot == 1);
    assert(strcmp(state.slot0light, " slot0 ") == 0);
    assert(strcmp(state.fsubtype, "    unchanged ") == 0);
    assert_common_skip();
}

/* B2: the burst type is read from the re-read of the dibits the hunt read, not from its sign-only dibits in dibit_buf,
   where a PI header (0000) reads as 0101 (MBC); the slot from the re-read CACH too, the sync word from dibit_buf. When
   the call read only the slot type's last dibits and the sync word, the older dibits (the CACH, the slot type's
   colour code) are dibit_buf's, as the reader before wrote them, and only the newest are re-read. A re-read another
   accept made (a symbol was read since) is not read: the burst type is then dibit_buf's sign-only 0101. On an offset
   receiver the CACH's slot bit is the re-read's too: dibit_buf's sign reads that -1 symbol as 1, slot 0. */
static void
test_burst_type_comes_from_the_reread(void) {
    static const struct {
        int own;
        int stale;
        int offset;
        int slot;
        const char* fsubtype;
    } cases[] = {
        {66, 0, 0, 1, " PI Header    "},
        {3, 0, 0, 1, " PI Header    "},
        {66, 1, 0, 1, " MBC          "},
        {66, 0, 1, 1, " PI Header    "},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        static int dibits[90];

        reset_fixture(opts, state, dibits);
        set_slot_from_cach(dibits, 1, 0);
        set_bursttype(dibits, "0000", 0);
        set_sync(dibits, X2TDMA_BS_DATA_SYNC, 0);
        use_reread(state, dibits, cases[c].own, cases[c].offset);
        assert(dibits[63] == 1 && dibits[64] == 1);
        assert(cases[c].own == 66 ? dibits[2] == (cases[c].offset ? 1 : 3) : dibits[2] == 2);
        if (cases[c].stale) {
            state->symbol_clock = state->x2tdma_reread.clock + 1U;
        }

        assert(processX2TDMAdata(opts, state) == 1);

        assert(state->currentslot == cases[c].slot);
        assert(strcmp(state->slot1light, "[slot1]") == 0);
        assert(strcmp(state->fsubtype, cases[c].fsubtype) == 0);
        assert_common_skip();
        free(state);
        free(opts);
    }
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
