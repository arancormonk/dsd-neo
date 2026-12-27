// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Focused coverage for the cached DMR data-sync path.
 */

#include "dsd-neo/core/safe_api.h"

#include <assert.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_confidence.h"
#include "dmr_slot_run.h"

static int g_hamming_ok;
static int g_golay_ok;
static uint8_t g_decoded_slot;
static uint8_t g_decoded_color;
static uint8_t g_decoded_burst;
static int g_handler_calls;
static int g_sm_calls;
static int g_sm_last_slot;
static int g_reset_calls;
static int g_skip_calls;
static int g_handler_slot;
static int g_handler_mono_slot;
static int g_handler_moves_carrier;
/* What the handler moves while it runs (a grant or a return the burst's CSBK makes): 1 the reception (rx_tune_seq, an
   accepted trunking retune), 2 the stream timeline (symbol_clock_epoch, a rigctl retune), 0 nothing. */
static int g_handler_moves_receiver;
static int g_handler_writes_fix;
/* The handler observes the lane-0 call as a voice LC header the single-slot output folds there does (issue #637):
   0 none, 1 a new epoch for g_handler_target, 2 that epoch again (a repeated header). */
static int g_handler_observes;
static uint32_t g_handler_target;
static int g_live_dibit_index;
static int g_live_dibits[64];
static uint8_t g_live_reliability[64];
static int g_cach_calls;
static int g_debug_format_calls;
static uint8_t g_handler_burst;
/* The origin the handler was given, -1 before it runs. */
static int g_handler_origin;
static uint8_t g_handler_info[196];
static uint8_t g_handler_reliab[98];
/* The received identity as a snapshot published while the burst is dispatched would carry it. */
static dsd_received_identity g_handler_rxid;
static dmr_confidence_result g_confidence_result;
/* The live read that adopts a retune its capture recorded, where the carrier boundary moves the carrier count
   (dsd_engine_carrier_boundary(), issue #575); -1 for none. */
static int g_boundary_at;
/* The live read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the interruption there
   and stands erasures in for every symbol after it; -1 for none. */
static int g_interrupt_at;
static int g_confidence_calls;
static int g_control_confidence_calls;
/* The colour code the gate's lock moves to on a burst it takes (another system's fourth burst in a row); -1 for none. */
static int g_relock_to = -1;
/* Whether the Hamming stub hands back other bits than it was given, as a correction does; the slot is g_decoded_slot either
   way. The slot the burst was on when the gate noted its colour code. */
static int g_hamming_corrects = 1;
static int g_confidence_slot;

/* The ends of DMR's voice that the decoder reported (dsd_mbe_end_voice()), and the last one's slot. */
static int g_voice_ends;
static int g_voice_end_slot = -1;

void
dsd_mbe_end_voice(dsd_state* state, int slot, dsd_voice_protocol owner) {
    (void)state;
    assert(owner == DSD_VOICE_PROTOCOL_DMR);
    g_voice_ends++;
    g_voice_end_slot = slot;
}

static void
reset_fixture(void) {
    g_voice_ends = 0;
    g_voice_end_slot = -1;
    g_interrupt_at = -1;
    g_relock_to = -1;
    g_hamming_corrects = 1;
    g_confidence_slot = -1;
    g_confidence_calls = 0;
    g_control_confidence_calls = 0;
    g_hamming_ok = 1;
    g_golay_ok = 1;
    g_decoded_slot = 1;
    g_decoded_color = 5;
    g_decoded_burst = 7;
    g_handler_calls = 0;
    g_sm_calls = 0;
    g_sm_last_slot = -1;
    g_reset_calls = 0;
    g_skip_calls = 0;
    g_handler_slot = -1;
    g_live_dibit_index = 0;
    g_cach_calls = 0;
    g_debug_format_calls = 0;
    g_handler_burst = 0;
    g_handler_origin = -1;
    g_confidence_result = DMR_CONFIDENCE_LOCKED;
    g_boundary_at = -1;
    for (size_t i = 0; i < 64U; i++) {
        g_live_dibits[i] = 0;
        g_live_reliability[i] = 0;
    }
    DSD_MEMSET(g_handler_info, 0, sizeof(g_handler_info));
    DSD_MEMSET(g_handler_reliab, 0, sizeof(g_handler_reliab));
}

bool
// NOLINTNEXTLINE(misc-use-internal-linkage)
Hamming_7_4_decode(unsigned char* rx_bits) {
    if (g_hamming_ok == 0) {
        return false;
    }
    if (!g_hamming_corrects) {
        assert(rx_bits[1] == g_decoded_slot); /* the fixture's own CACH, read whole, names it */
        return true;
    }
    DSD_MEMSET(rx_bits, 0, 7U);
    rx_bits[1] = g_decoded_slot;
    return true;
}

bool
// NOLINTNEXTLINE(misc-use-internal-linkage)
Golay_20_8_decode(unsigned char* rx_bits) {
    if (g_golay_ok == 0) {
        return false;
    }
    DSD_MEMSET(rx_bits, 0, 20U);
    rx_bits[0] = (unsigned char)((g_decoded_color >> 3U) & 1U);
    rx_bits[1] = (unsigned char)((g_decoded_color >> 2U) & 1U);
    rx_bits[2] = (unsigned char)((g_decoded_color >> 1U) & 1U);
    rx_bits[3] = (unsigned char)(g_decoded_color & 1U);
    rx_bits[4] = (unsigned char)((g_decoded_burst >> 3U) & 1U);
    rx_bits[5] = (unsigned char)((g_decoded_burst >> 2U) & 1U);
    rx_bits[6] = (unsigned char)((g_decoded_burst >> 1U) & 1U);
    rx_bits[7] = (unsigned char)(g_decoded_burst & 1U);
    return true;
}

/* Slot 2's light when the burst's first live dibit, the rest of its slot type, is read. */
static char g_slot2light_at_live[8];

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    if (g_boundary_at >= 0 && g_live_dibit_index == g_boundary_at && state != NULL) {
        state->carrier_seq++;
    }
    if (g_live_dibit_index == g_interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    if (g_live_dibit_index == 0 && state != NULL) {
        DSD_SNPRINTF(g_slot2light_at_live, sizeof(g_slot2light_at_live), "%s", state->slot2light);
    }
    int index = g_live_dibit_index;
    if (index >= (int)(sizeof(g_live_dibits) / sizeof(g_live_dibits[0]))) {
        index = (int)(sizeof(g_live_dibits) / sizeof(g_live_dibits[0])) - 1;
    }
    if (out_soft != NULL) {
        out_soft->reliability = g_live_reliability[index];
        out_soft->llr[0] = (int16_t)g_live_reliability[index];
        out_soft->llr[1] = (int16_t)g_live_reliability[index];
    }
    g_live_dibit_index++;
    return g_live_dibits[index] & 3;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
skipDibit(dsd_opts* opts, dsd_state* state, int count) {
    (void)opts;
    (void)state;
    g_skip_calls += count;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_data_burst_handler_origin(dsd_opts* opts, dsd_state* state, uint8_t info[196], uint8_t databurst,
                              const uint8_t* reliab98, dmr_burst_origin origin) {
    (void)opts;
    g_handler_calls++;
    g_handler_origin = (int)origin;
    g_handler_slot = state->currentslot;
    g_handler_mono_slot = state->dmr_mono_rx_slot;
    if (g_handler_moves_carrier) {
        state->carrier_seq++;
    }
    if (g_handler_moves_receiver == 1) {
        state->rx_tune_seq++;
    } else if (g_handler_moves_receiver == 2) {
        state->symbol_clock_epoch++;
    }
    g_handler_burst = databurst;
    g_handler_rxid = state->rx_id;
    if (g_handler_observes) {
        const dsd_call_observation observation = {
            .protocol = DSD_SYNC_DMR_BS_DATA_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = g_handler_target,
            .policy_target_id = g_handler_target,
            .ota_source_id = 1001U,
        };
        (void)dsd_call_state_observe(state, &observation,
                                     g_handler_observes == 1 ? DSD_CALL_BOUNDARY_BEGIN : DSD_CALL_BOUNDARY_CONTINUE);
        /* The header's crypto publication, which moves the revision again as the real one does. */
        const dsd_call_crypto_update crypto = {.classification = DSD_CALL_CRYPTO_CLEAR, .audio_permitted = 1};
        (void)dsd_call_state_update_crypto(state, 0U, DSD_SYNC_DMR_BS_DATA_POS, &crypto);
    }
    if (g_handler_writes_fix) {
        DSD_SNPRINTF(state->dmr_lrrp_gps[state->currentslot & 1], sizeof state->dmr_lrrp_gps[0], "%s", "lrrp-fix");
    }
    DSD_MEMCPY(g_handler_info, info, sizeof(g_handler_info));
    DSD_MEMCPY(g_handler_reliab, reliab98, sizeof(g_handler_reliab));
}

uint8_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_cach(dsd_opts* opts, dsd_state* state, uint8_t cach_bits[25]) {
    (void)opts;
    (void)state;
    (void)cach_bits;
    g_cach_calls++;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_note_burst_lane(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_note_unread_burst(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_reset_blocks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_reset_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sm_emit_data_sync(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    g_sm_calls++;
    g_sm_last_slot = slot;
}

size_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_debug_format_burst(char* out, size_t out_size, const dsd_state* state, uint8_t slot_index, uint8_t burst_type) {
    (void)state;
    (void)slot_index;
    g_debug_format_calls++;
    if (out_size == 0U) {
        return 0U;
    }
    return DSD_SNPRINTF(out, out_size, "debug-burst-%u", burst_type);
}

void
dmr_enc_class_hold_slot(dsd_state* state, uint8_t slot) {
    state->dmr_enc_class_held[slot & 1U] = 1U;
}

dmr_confidence_result
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_confidence_note_data_burst(const dsd_opts* opts, dsd_state* state, unsigned int color_code) {
    (void)opts;
    (void)color_code;
    g_confidence_slot = state->currentslot;
    if (g_relock_to >= 0) {
        state->dmr_confidence_color_code = (uint8_t)g_relock_to;
    }
    g_confidence_calls++;
    return g_confidence_result;
}

/* A control burst's note (a CSBK, MBC header or continuation), counted apart from the data bursts'. */
dmr_confidence_result
dmr_confidence_note_control_burst(const dsd_opts* opts, dsd_state* state, unsigned int color_code) {
    (void)opts;
    (void)state;
    (void)color_code;
    g_confidence_calls++;
    g_control_confidence_calls++;
    return g_confidence_result;
}

static int
sync_char_to_dibit(char c) {
    return c == '3' ? 2 : 0;
}

static void
fill_sync_payload(int payload[90], const char* sync) {
    for (size_t i = 0; i < 24U; i++) {
        payload[66U + i] = sync_char_to_dibit(sync[i]);
    }
}

static void
prepare_state(dsd_state* state, int payload[90], dsd_dibit_soft_t soft[90]) {
    DSD_MEMSET(state, 0, sizeof(*state));
    for (size_t i = 0; i < 90U; i++) {
        payload[i] = (int)(i & 3U);
        soft[i].reliability = (uint8_t)(40U + i);
    }
    fill_sync_payload(payload, DMR_BS_DATA_SYNC);

    state->dmr_payload_p = payload + 90;
    state->dmr_soft_buf = soft;
    state->dmr_soft_p = soft + 90;
    state->dmr_stereo = 1;
    for (size_t i = 0; i < 144U; i++) {
        state->dmr_stereo_payload[i] = (int)((i + 1U) & 3U);
        state->dmr_stereo_reliab[i] = (uint8_t)(200U - (i % 64U));
    }
    for (size_t i = 0; i < 90U; i++) {
        state->dmr_stereo_payload[i] = payload[i];
    }
}

static void
prepare_live_symbols(uint8_t reliability, int dibit) {
    for (size_t i = 0; i < 64U; i++) {
        g_live_dibits[i] = dibit;
        g_live_reliability[i] = reliability;
    }
}

static void
test_data_sync_dispatches_burst_and_reliability(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 1);
    assert(g_handler_slot == 1);
    assert(g_handler_burst == 7U);
    assert(g_sm_calls == 1);
    assert(g_sm_last_slot == 1);
    assert(g_reset_calls == 0);
    assert(g_skip_calls == 0);
    assert(state.currentslot == 1);
    assert(state.color_code == 5);
    assert(state.dmrburstR == 7U);
    assert(strcmp(state.slot1light, " slot1 ") == 0);
    assert(strcmp(state.slot2light, "[slot2]") == 0);
    assert(g_handler_reliab[0] == state.dmr_stereo_reliab[12]);
    assert(g_handler_reliab[48] == state.dmr_stereo_reliab[60]);
    assert(g_handler_reliab[49] == state.dmr_stereo_reliab[95]);
    assert(g_handler_reliab[97] == state.dmr_stereo_reliab[143]);
    assert(g_cach_calls == 1);
}

/* An MS data burst is dispatched while the colour-code gate has no lock, and its colour code counts toward the gate's
   lock, but only a lock publishes it (issue #834): one data sync that noise passed, whose slot type Golay(20,8) decoded
   to a random code, must neither name the carrier nor change its received identity. One whose code conflicts with the
   locked one (REJECT) is dropped, as on BS. */
static void
test_ms_data_sync_skips_cach_and_drops_a_conflicting_code(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    static const dmr_confidence_result verdicts[3] = {DMR_CONFIDENCE_REJECT, DMR_CONFIDENCE_PENDING,
                                                      DMR_CONFIDENCE_LOCKED};
    DSD_MEMSET(&opts, 0, sizeof(opts));
    for (size_t v = 0; v < 3U; v++) {
        prepare_state(&state, payload, reliab);
        reset_fixture();

        opts.dmr_mono = 1;
        state.dmr_ms_mode = 1;
        state.dmr_color_code = 16;
        g_confidence_result = verdicts[v];
        dmr_data_sync(&opts, &state);

        const int dispatched = verdicts[v] != DMR_CONFIDENCE_REJECT;
        assert(g_handler_calls == dispatched);
        assert(g_reset_calls == !dispatched);
        assert(g_cach_calls == 0);
        assert(g_confidence_calls == 1);
        if (verdicts[v] == DMR_CONFIDENCE_LOCKED) {
            /* The slot type's checked colour code, once locked, is the carrier's before the burst it heads is
               dispatched. */
            assert(state.dmr_color_code == 5);
            assert(g_handler_rxid.family == (uint8_t)DSD_RXID_FAMILY_DMR && g_handler_rxid.valid == DSD_RXID_ACCESS);
            assert(g_handler_rxid.access == 5U);
        } else {
            assert(state.dmr_color_code == 16);
            assert((g_handler_rxid.valid & DSD_RXID_ACCESS) == 0U && (state.rx_id.valid & DSD_RXID_ACCESS) == 0U);
        }
    }

    /* A slot type that failed its Golay(20,8) names nothing. */
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_ms_mode = 1;
    g_golay_ok = 0;
    dmr_data_sync(&opts, &state);
    assert(state.rx_id.valid == 0U);
}

/* A direct mode call on another colour code right behind a locked one, with no carrier drop between them (issue #834):
   until the gate relocks on the new code, its data bursts (the voice LC header naming its talkgroup) are dropped, so
   nothing of the new call is published under the old code; the burst that relocks it is dispatched under the new one. */
static void
test_ms_back_to_back_colour_codes(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_ms_mode = 1;
    g_decoded_color = 2;
    dmr_data_sync(&opts, &state); /* the locked call's header */
    assert(g_handler_calls == 1 && state.dmr_color_code == 2 && g_handler_rxid.access == 2U);

    g_decoded_color = 7;
    g_decoded_burst = 1; /* voice LC header */
    g_confidence_result = DMR_CONFIDENCE_REJECT;
    for (int burst = 0; burst < 3; burst++) {
        g_live_dibit_index = 0;
        dmr_data_sync(&opts, &state);
        assert(g_handler_calls == 1);
        assert(state.dmr_color_code == 2 && state.rx_id.access == 2U);
    }
    assert(g_reset_calls == 3);

    g_confidence_result = DMR_CONFIDENCE_LOCKED; /* the gate relocked on 7 */
    g_live_dibit_index = 0;
    dmr_data_sync(&opts, &state);
    assert(g_handler_calls == 2 && g_handler_burst == 1U);
    assert(state.dmr_color_code == 7 && g_handler_rxid.access == 7U);
}

/* A repeater's voice LC or PI header dropped while the colour code is pending holds the voice of its lane where a DMR call is still on, or
   open to be regained after a sync loss: that call's clear voice says nothing of the next one's. None, another protocol's, a finally
   ended one or another burst holds nothing. On the single-slot decoder slot 2's calls are on lane 0. */
static void
test_bs_header_unread_under_a_call_holds_its_voice(void) {
    enum {
        VOICE_HEADER = 0,
        PI_HEADER,
        FADED_CALL,
        FOLDED,
        CSBK_BURST,
        NO_CALL,
        ENDED_CALL,
        OTHER_PROTOCOL,
        OTHER_SLOT,
        CASES
    };

    for (int which = VOICE_HEADER; which < CASES; which++) {
        static int payload[90];
        static dsd_dibit_soft_t reliab[90];
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        prepare_state(state, payload, reliab);
        reset_fixture();
        g_decoded_slot = 1;
        opts->dmr_mono = which == FOLDED ? 1 : 0;
        state->dmr_stereo = which == FOLDED ? 0 : 1;
        state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
        state->dmr_color_code = 16;
        g_decoded_burst = which == PI_HEADER ? 0 : (which == CSBK_BURST ? 3 : 1);
        g_decoded_color = 7;
        g_confidence_result = DMR_CONFIDENCE_PENDING;
        const uint8_t lane = which == FOLDED ? 0U : 1U;
        const uint8_t on = which == OTHER_SLOT ? 0U : lane;
        const dsd_call_observation call = {
            .protocol = which == OTHER_PROTOCOL ? DSD_SYNC_YSF_POS : DSD_SYNC_DMR_BS_VOICE_POS,
            .slot = on,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 100U,
        };
        assert(which == NO_CALL || dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) > 0);
        assert(which != ENDED_CALL || dsd_call_state_end(state, on, 0.0) > 0);
        assert(which != FADED_CALL || dsd_call_state_end_ex(state, on, 0.0, DSD_CALL_END_SYNC_LOSS) > 0);

        dmr_data_sync(opts, state);

        const uint8_t held = which <= FOLDED ? 1U : 0U;
        assert(g_handler_calls == 0 && state->currentslot == 1);
        assert(state->dmr_enc_class_held[lane] == held && state->dmr_lane_voice_held == held);
        assert(state->dmr_enc_class_held[lane ^ 1U] == 0U);
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
    }
}

/* With the gate unlocked, an MS header of another colour code than the carrier's last checked one waits for the lock, so it takes
   nothing of the system heard before it. One of the same code, or on a carrier that went quiet since (the identity stale), is
   dispatched as any MS data burst is. */
static void
test_ms_header_of_another_system_waits_for_the_lock(void) {
    enum { OTHER_CODE = 0, OTHER_PUBLISHED, OTHER_CODE_LOCKED, SAME_CODE, STALE, CASES };

    for (int which = OTHER_CODE; which < CASES; which++) {
        static int payload[90];
        static dsd_dibit_soft_t reliab[90];
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        prepare_state(state, payload, reliab);
        reset_fixture();
        state->dmr_ms_mode = 1;
        state->dmr_color_code = 16;
        g_decoded_burst = 1; /* voice LC header */
        g_decoded_color = 7;
        g_confidence_result = which == OTHER_CODE_LOCKED ? DMR_CONFIDENCE_LOCKED : DMR_CONFIDENCE_PENDING;
        dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE,
                             which == SAME_CODE ? 7U : 2U);
        dsd_rxid_note_dmr_xpt_free_lcn(state, 1U);
        if (which == OTHER_PUBLISHED) { /* a sync of another protocol took the identity, not the published code */
            DSD_MEMSET(&state->rx_id, 0, sizeof(state->rx_id));
            state->dmr_color_code = 2;
        }
        if (which == STALE) {
            dsd_rxid_mark_stale(state);
        }

        dmr_data_sync(opts, state);

        assert(g_handler_calls == ((which == OTHER_CODE || which == OTHER_PUBLISHED) ? 0 : 1));
        assert(state->dmr_lane_voice_held == ((which == OTHER_CODE || which == OTHER_PUBLISHED) ? 1U : 0U));
        assert(g_reset_calls == 0);
        if (which == OTHER_CODE_LOCKED) {
            assert(g_handler_rxid.access == 7U && (g_handler_rxid.fresh & DSD_RXID_DMR_XPT_FREE_LCN) == 0U);
        }
        free(state);
        free(opts);
    }
}

/* MS/direct mode's slot type colour code, once the gate locked on it, is the carrier's: another one than a decoded one
   is another system sharing the carrier, whose RAS the last system's signature bursts prove nothing about
   (dmr_ras_reset()). The same code, or the carrier's first, keeps the evidence. */
static void
test_ms_colour_change_resets_ras(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));

    /* The carrier's first code (16, not decoded) and the same code keep a partial and a confirmed RAS. */
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_ms_mode = 1;
    state.dmr_color_code = 16;
    dmr_ras_note_signature(&state);
    dmr_data_sync(&opts, &state);
    assert(state.dmr_color_code == 5 && state.dmr_ras_signatures == 1U);
    dmr_ras_note_signature(&state);
    assert(dmr_ras_confirmed(&state) && (state.rx_id.valid & DSD_RXID_DMR_RAS) != 0U);
    prepare_live_symbols(0, 0);
    g_live_dibit_index = 0;
    dmr_data_sync(&opts, &state);
    assert(dmr_ras_confirmed(&state) && (state.rx_id.valid & DSD_RXID_DMR_RAS) != 0U);

    /* Another code drops the confirmation and the part. */
    g_decoded_color = 6;
    g_live_dibit_index = 0;
    dmr_data_sync(&opts, &state);
    assert(state.dmr_color_code == 6);
    assert(!dmr_ras_confirmed(&state) && (state.rx_id.valid & DSD_RXID_DMR_RAS) == 0U);

    /* One signature, another code, one signature: not confirmed. */
    dmr_ras_note_signature(&state);
    g_decoded_color = 7;
    g_live_dibit_index = 0;
    dmr_data_sync(&opts, &state);
    dmr_ras_note_signature(&state);
    assert(!dmr_ras_confirmed(&state) && (state.rx_id.valid & DSD_RXID_DMR_RAS) == 0U);
}

/* Issue #637: a standalone data burst is judged by its own CACH slot, not by the slot the single-slot decoder proved
   for its voice lane, which is back for the voice that follows; a data burst the single-slot decoder reads with no
   slot evidence (an MS-sourced one) stays Checking rather than being taken for TS1. */
static void
test_data_burst_receive_slot(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
    dmr_data_sync(&opts, &state);
    assert(g_handler_calls == 1 && g_handler_mono_slot == DSD_DMR_MONO_RX_NONE);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS1);

    /* A carrier boundary during the burst forgets the proof for good: it is not put back onto the next carrier. */
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
    g_handler_moves_carrier = 1; /* A replay retune while the burst dispatches. */
    dmr_data_sync(&opts, &state);
    g_handler_moves_carrier = 0;
    assert(g_handler_calls == 1 && state.carrier_seq == 1U);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_NONE);

    /* A standalone TS2 burst the receive policy rejects leaves no position in its lane's cache, though the voice
       lane's proven TS1 (admitted) comes back after it: the terminal judges the lane by that proof. */
    prepare_state(&state, payload, reliab);
    reset_fixture();
    opts.receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
    opts.receive.filters[DSD_RECEIVE_SLOT].block.bits[0] = UINT64_C(1) << 2; /* --slot-block 2 */
    state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
    g_decoded_slot = 1;
    g_handler_writes_fix = 1;
    dmr_data_sync(&opts, &state);
    assert(g_handler_calls == 1 && state.dmr_lrrp_gps[1][0] == '\0');
    g_decoded_slot = 0;
    reset_fixture();
    prepare_state(&state, payload, reliab);
    state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
    g_decoded_slot = 0;
    dmr_data_sync(&opts, &state);
    assert(strcmp(state.dmr_lrrp_gps[0], "lrrp-fix") == 0); /* An admitted TS1 fix stays. */
    g_handler_writes_fix = 0;
    DSD_MEMSET(&opts.receive, 0, sizeof opts.receive);

    /* The single-slot output (-nm) folds a standalone burst onto lane 0 (dmr_flco_ctx_init()): it is judged by its own
       CACH slot while it dispatches, never as the voice lane's proven TS1, and the proof is put back after. */
    prepare_state(&state, payload, reliab);
    reset_fixture();
    opts.dmr_mono = 1;
    state.dmr_stereo = 0;
    state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
    g_decoded_slot = 1;
    dmr_data_sync(&opts, &state);
    assert(g_handler_calls == 1 && g_handler_mono_slot == DSD_DMR_MONO_RX_TS2);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS1);
    opts.dmr_mono = 0;

    /* A voice LC header folded onto the lane opens the call the lane carries next, on the header's slot: when the call
       took it, naming the other slot sends the lane back to Checking, with that slot the candidate the next burst
       proves, so the proof the previous call left does not end the call. One naming the proven slot keeps it proven. A
       PI header, a header the call did not take (its LC refused), idle and terminator bursts put the proof back. */
    static const struct {
        uint8_t burst;
        uint8_t lane;
        uint8_t slot;
        int observes;
        uint8_t proof;
        uint8_t candidate;
    } headers[] = {
        {1U, DSD_DMR_MONO_RX_TS1, 1U, 1, DSD_DMR_MONO_RX_PENDING, DSD_DMR_MONO_RX_TS2},
        {1U, DSD_DMR_MONO_RX_TS2, 0U, 1, DSD_DMR_MONO_RX_PENDING, DSD_DMR_MONO_RX_TS1},
        {1U, DSD_DMR_MONO_RX_TS1, 0U, 1, DSD_DMR_MONO_RX_TS1, DSD_DMR_MONO_RX_TS1},
        {1U, DSD_DMR_MONO_RX_NONE, 1U, 1, DSD_DMR_MONO_RX_PENDING, DSD_DMR_MONO_RX_TS2},
        {1U, DSD_DMR_MONO_RX_TS1, 1U, 0, DSD_DMR_MONO_RX_TS1, DSD_DMR_MONO_RX_NONE}, /* LC refused */
        {0U, DSD_DMR_MONO_RX_TS1, 1U, 0, DSD_DMR_MONO_RX_TS1, DSD_DMR_MONO_RX_NONE}, /* PI */
        {9U, DSD_DMR_MONO_RX_TS1, 1U, 0, DSD_DMR_MONO_RX_TS1, DSD_DMR_MONO_RX_NONE}, /* idle */
        {2U, DSD_DMR_MONO_RX_TS1, 1U, 0, DSD_DMR_MONO_RX_TS1, DSD_DMR_MONO_RX_NONE}, /* terminator */
    };

    for (size_t i = 0; i < sizeof(headers) / sizeof(headers[0]); i++) {
        prepare_state(&state, payload, reliab);
        reset_fixture();
        opts.dmr_mono = 1;
        state.dmr_stereo = 0;
        state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
        state.dmr_mono_rx_slot = headers[i].lane;
        state.dmr_mono_rx_candidate = DSD_DMR_MONO_RX_NONE;
        g_decoded_slot = headers[i].slot;
        g_decoded_burst = headers[i].burst;
        g_handler_observes = headers[i].observes;
        g_handler_target = 100U + (uint32_t)i;
        dmr_data_sync(&opts, &state);
        assert(g_handler_calls == 1 && g_handler_burst == headers[i].burst);
        assert(state.dmr_mono_rx_slot == headers[i].proof);
        assert(state.dmr_mono_rx_candidate == headers[i].candidate);
        dsd_state_ext_free_all(&state);
    }
    /* The call a header took is recognised by its epoch as well as its revision: a new epoch starts from a zeroed
       snapshot, so a header-only call can end on the very revision the call before it ended on. And a repeated header
       continues the epoch it opened. */
    for (int round = 0; round < 3; round++) {
        prepare_state(&state, payload, reliab);
        reset_fixture();
        opts.dmr_mono = 1;
        state.dmr_stereo = 0;
        state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
        g_handler_target = 501U;
        if (round > 0) {
            /* An earlier TS2 header-only call with the same revision a new epoch reaches, or the epoch to continue. */
            state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS2;
            g_decoded_slot = 1;
            g_decoded_burst = 1;
            g_handler_observes = 1;
            dmr_data_sync(&opts, &state);
            reset_fixture();
        }
        state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
        state.dmr_mono_rx_candidate = DSD_DMR_MONO_RX_NONE;
        g_decoded_slot = 1;
        g_decoded_burst = 1;
        g_handler_target = 501U;
        g_handler_observes = round == 2 ? 2 : 1;
        dmr_data_sync(&opts, &state);
        assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_PENDING && state.dmr_mono_rx_candidate == DSD_DMR_MONO_RX_TS2);
        dsd_state_ext_free_all(&state);
    }
    g_handler_observes = 0;
    /* A header that never reaches its handler (the confidence gate rejects it) or whose TACT fails proves nothing. */
    for (int failure = 0; failure < 2; failure++) {
        prepare_state(&state, payload, reliab);
        reset_fixture();
        opts.dmr_mono = 1;
        state.dmr_stereo = 0;
        state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
        state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
        g_decoded_slot = 1;
        g_decoded_burst = 1;
        if (failure == 0) {
            g_confidence_result = DMR_CONFIDENCE_REJECT;
        } else {
            g_hamming_ok = 0;
        }
        dmr_data_sync(&opts, &state);
        assert(g_handler_calls == 0);
        assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS1);
    }
    /* The two-slot output judges every burst by its own slot: no lane to send back to Checking. */
    prepare_state(&state, payload, reliab);
    reset_fixture();
    opts.dmr_mono = 0;
    state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
    g_decoded_slot = 1;
    g_decoded_burst = 1;
    dmr_data_sync(&opts, &state);
    assert(g_handler_calls == 1 && state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS1);
    g_decoded_slot = 0;
    opts.dmr_mono = 0;

    prepare_state(&state, payload, reliab);
    reset_fixture();
    opts.dmr_mono = 1;
    state.dmr_ms_mode = 1;
    state.synctype = DSD_SYNC_DMR_MS_DATA;
    dmr_data_sync(&opts, &state);
    assert(g_handler_calls == 1 && g_handler_mono_slot == DSD_DMR_MONO_RX_PENDING);
    opts.dmr_mono = 0;
}

static void
test_mono_option_keeps_bs_confidence_and_cach(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();

    opts.dmr_mono = 1;
    g_confidence_result = DMR_CONFIDENCE_REJECT;
    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 0);
    assert(g_reset_calls == 1);
    assert(g_cach_calls == 0);

    prepare_state(&state, payload, reliab);
    reset_fixture();
    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 1);
    assert(g_reset_calls == 0);
    assert(g_cach_calls == 1);
}

/* A burst's CACH is handed over after its dispatch: a dispatch that moved the receiver (a retune, another carrier)
   leaves a CACH of the carrier left, which is dropped with the short LC fragments gathered before it. One that moved
   nothing hands it to dmr_cach() and keeps them, and so does one that moved only the stream timeline (a stream flush):
   the assembler drops the first CACH handed to it on a new timeline itself (dmr_cach()). */
static void
test_cach_dropped_when_the_dispatch_moved_the_receiver(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    /* {moves the carrier, moves the receiver (g_handler_moves_receiver), CACH dropped} */
    static const int cases[4][3] = {{1, 0, 1}, {0, 1, 1}, {0, 2, 0}, {0, 0, 0}};
    for (size_t c = 0; c < 4U; c++) {
        prepare_state(state, payload, reliab);
        reset_fixture();
        state->dmr_cach_counter = 2; /* a first fragment and a continuation held */
        state->dmr_cach_fragment[0][0] = 0;
        g_handler_moves_carrier = cases[c][0];
        g_handler_moves_receiver = cases[c][1];
        dmr_data_sync(opts, state);
        g_handler_moves_carrier = 0;
        g_handler_moves_receiver = 0;
        assert(g_handler_calls == 1);
        if (cases[c][2]) {
            assert(g_cach_calls == 0);
            assert(state->dmr_cach_counter == 0 && state->dmr_cach_fragment[0][0] == 1);
        } else {
            assert(g_cach_calls == 1);
            assert(state->dmr_cach_counter == 2 && state->dmr_cach_fragment[0][0] == 0);
        }
    }
    free(state);
    free(opts);
}

static void
test_cach_failure_resets_without_dispatch(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    g_hamming_ok = 0;

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 0);
    assert(g_sm_calls == 0);
    assert(g_reset_calls == 1);
    assert(g_skip_calls == 0);
}

/* The frame sync accepted the burst with the 60 oldest of its 90 dibits read back not the stream's (a cold start or an
   acquisition reset: dsd_state_sync_readback_invalid()). They hold its CACH and the first halves of its payload and
   slot type, which the clear's zeros decode as codewords: nothing of the burst decodes or publishes, neither the slot
   nor the colour code nor the payload, and its live half is read past as a decoded burst's is. */
static void
test_burst_not_read_back_whole_decodes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_stereo = 0;
    state.currentslot = 0;
    state.color_code = 9;
    dsd_state_note_sync_readback(&state, 60);

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 0);
    assert(g_sm_calls == 0);
    assert(g_cach_calls == 0);
    assert(g_reset_calls == 0);
    assert(g_confidence_calls == 0);
    assert(state.currentslot == 0);
    assert(state.color_code == 9);
    assert(state.color_code_ok == 0);
    assert(g_live_dibit_index == 0);
    assert(g_skip_calls == 54 + 66);

    /* A symbol read since the accept: the next burst, read whole, decodes. */
    reset_fixture();
    state.symbol_clock++;
    state.dmr_stereo = 1;
    dmr_data_sync(&opts, &state);
    assert(g_handler_calls == 1);
    assert(state.color_code == 5);
}

static void
test_golay_failure_resets_and_skips_live_tail(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    g_golay_ok = 0;
    state.dmr_stereo = 0;
    state.min = 0;
    state.lmid = 10;
    state.center = 20;
    state.umid = 30;
    state.max = 40;
    prepare_live_symbols(40U, 3);

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 0);
    assert(g_sm_calls == 0);
    assert(g_reset_calls == 1);
    assert(g_skip_calls == 66);
    assert(g_live_dibit_index == 5);
}

static void
test_live_second_half_reliability_and_debug_output(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_stereo = 0;
    state.min = 0;
    state.lmid = 10;
    state.center = 20;
    state.umid = 30;
    state.max = 40;
    opts.dmr_debug_burst = 1;
    prepare_live_symbols(173U, 3);

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 1);
    assert(g_handler_burst == 7U);
    assert(g_handler_reliab[49] == 173U);
    assert(g_handler_reliab[97] == 173U);
    assert(state.dmr_stereo_reliab[90] == 173U);
    assert(state.dmr_stereo_reliab[95] == 173U);
    assert(state.dmr_stereo_reliab[143] == 173U);
    assert(g_skip_calls == 66);
    assert(g_live_dibit_index == 54);
    assert(g_debug_format_calls == 1);
    assert(g_cach_calls == 1);
}

/* The read-back half, read from the payload buffer: every cached position takes the confidence of its own dibit, the
   last slot-type dibit (65) and the sync's (66..89) included, not the one before it. */
static void
test_read_back_confidences_stay_with_their_dibits(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(opts, 0, sizeof(*opts));
    prepare_state(state, payload, reliab);
    reset_fixture();
    state->dmr_stereo = 0;
    state->min = 0;
    state->lmid = 10;
    state->center = 20;
    state->umid = 30;
    state->max = 40;
    prepare_live_symbols(173U, 3);

    dmr_data_sync(opts, state);

    assert(g_handler_calls == 1);
    for (size_t i = 0; i < 90U; i++) {
        if (state->dmr_stereo_reliab[i] != reliab[i].reliability) {
            DSD_FPRINTF(stderr, "read-back position %zu cached confidence %u, its own entry %u\n", i,
                        state->dmr_stereo_reliab[i], reliab[i].reliability);
        }
        assert(state->dmr_stereo_reliab[i] == reliab[i].reliability);
    }
    assert(state->dmr_stereo_reliab[65] == 105U);
    assert(state->dmr_stereo_reliab[66] == 106U);
    assert(state->dmr_stereo_reliab[89] == 129U);
    free(state);
    free(opts);
}

/* Issue #575: the carrier boundary moved the carrier count while the burst's live half was read (a replay read adopting
   a recorded retune). The CACH read before it may complete a short LC of the carrier left, which would then decode
   after the boundary ended that carrier's calls: nothing in the burst dispatches, the blocks and CACH fragments gathered
   go, and no decode error is reported. */
static void
test_live_half_split_by_a_carrier_boundary_is_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_stereo = 0;
    state.min = 0;
    state.lmid = 10;
    state.center = 20;
    state.umid = 30;
    state.max = 40;
    prepare_live_symbols(173U, 3);
    g_boundary_at = 20;

    dmr_data_sync(&opts, &state);

    assert(state.carrier_seq == 1U);
    assert(g_live_dibit_index == 54);
    assert(g_handler_calls == 0);
    assert(g_sm_calls == 0);
    assert(g_cach_calls == 0);
    assert(g_reset_calls == 1);
    assert(g_skip_calls == 66);
}

/* A carrier boundary while the slot type's live dibits are read (a replay read adopting a recorded retune): the slot
   type straddles two carriers, so its colour code is neither the carrier's received identity nor confidence evidence,
   in either mode, and the burst dispatches nothing. */
static void
test_slot_type_split_by_a_carrier_boundary_notes_nothing(void) {
    for (int ms = 0; ms < 2; ms++) {
        static dsd_opts opts;
        static dsd_state state;
        static int payload[90];
        static dsd_dibit_soft_t reliab[90];
        DSD_MEMSET(&opts, 0, sizeof(opts));
        prepare_state(&state, payload, reliab);
        reset_fixture();
        state.dmr_stereo = 0;
        state.dmr_ms_mode = ms;
        state.color_code = 9;
        state.dmr_color_code = 9;
        state.min = 0;
        state.lmid = 10;
        state.center = 20;
        state.umid = 30;
        state.max = 40;
        prepare_live_symbols(173U, 3);
        g_boundary_at = 2;

        dmr_data_sync(&opts, &state);

        assert(state.carrier_seq == 1U);
        assert(state.rx_id.valid == 0U);
        assert(g_confidence_calls == 0);
        assert(state.color_code == 9 && state.dmr_color_code == 9);
        assert(g_handler_calls == 0);
        assert(g_reset_calls == 1);
    }
}

/* A Signal search that leaves the burst (its visit ended, or a command came), or a live read that gives up on a stalled
   input, cuts its live half: from the cut every symbol is an erasure getSymbol() stood in. The slot type decodes as
   soon as its five live dibits are read, so one the cut reached would set the colour code and feed the confidence that
   reports DMR to the search; a cut burst does neither, dispatches nothing, and is no FEC error. A cut in the second
   half leaves the slot type, read whole before it, as it was. */
static void
test_live_half_cut_by_an_input_interruption_is_dropped(void) {
    static const int cuts[3] = {0, 4, 20};
    static const int confidence_notes[3] = {0, 0, 1};
    for (int c = 0; c < 3; c++) {
        static dsd_opts opts;
        static dsd_state state;
        static int payload[90];
        static dsd_dibit_soft_t reliab[90];
        DSD_MEMSET(&opts, 0, sizeof(opts));
        prepare_state(&state, payload, reliab);
        reset_fixture();
        state.dmr_stereo = 0;
        state.color_code = 9;
        state.dmrburstL = 13;
        state.dmrburstR = 13;
        state.min = 0;
        state.lmid = 10;
        state.center = 20;
        state.umid = 30;
        state.max = 40;
        prepare_live_symbols(173U, 3);
        g_interrupt_at = cuts[c];

        dmr_data_sync(&opts, &state);

        assert(state.input_interrupted == 1);
        assert(state.carrier_seq == 0U);
        assert(g_live_dibit_index == 54);
        assert(g_confidence_calls == confidence_notes[c]);
        assert(state.color_code == (confidence_notes[c] != 0 ? 5 : 9));
        assert(g_handler_calls == 0);
        assert(g_sm_calls == 0);
        assert(g_cach_calls == 0);
        assert(g_reset_calls == 1);
        assert(g_skip_calls == 66);
    }
}

static uint8_t
run_live_reliability(uint8_t reliability) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_stereo = 0;
    state.min = 0;
    state.lmid = 10;
    state.center = 20;
    state.umid = 30;
    state.max = 40;
    prepare_live_symbols(reliability, 3);

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 1);
    assert(g_live_dibit_index == 54);
    return g_handler_reliab[49];
}

static void
test_live_reliability_is_forwarded_unscaled(void) {
    assert(run_live_reliability(25U) == 25U);
    assert(run_live_reliability(128U) == 128U);
    assert(run_live_reliability(241U) == 241U);
}

static void
test_direct_mode_sync_overrides_cach_slot(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    fill_sync_payload(payload, DMR_DIRECT_MODE_TS1_DATA_SYNC);
    for (size_t i = 0; i < 24U; i++) {
        state.dmr_stereo_payload[66U + i] = payload[66U + i];
    }
    g_decoded_slot = 1;

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 1);
    assert(g_handler_slot == 0);
    assert(g_sm_calls == 1);
    assert(g_sm_last_slot == 0);
    assert(state.currentslot == 0);
    assert(strcmp(state.slot1light, "[sLoT1]") == 0);
    assert(strcmp(state.slot2light, "[DMODE]") == 0);
}

static void
test_confidence_pending_and_reject_gate_dispatch(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();
    state.dmr_stereo = 0;
    state.min = 0;
    state.lmid = 10;
    state.center = 20;
    state.umid = 30;
    state.max = 40;
    prepare_live_symbols(40U, 3);
    g_confidence_result = DMR_CONFIDENCE_PENDING;

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 0);
    assert(g_sm_calls == 0);
    assert(g_cach_calls == 0);
    assert(g_reset_calls == 0);
    assert(state.dmrburstR == 7U);

    prepare_state(&state, payload, reliab);
    reset_fixture();
    g_confidence_result = DMR_CONFIDENCE_REJECT;

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 0);
    assert(g_sm_calls == 0);
    assert(g_reset_calls == 1);
    assert(state.dmrburstR == 7U);
}

/* A control burst (CSBK, MBC header, MBC continuation) notes its colour code through the control note, whose
   evidence waits for the PDU's acceptance; every other data burst through the data note (discussion #900). */
static void
test_control_bursts_use_the_control_note(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];

    static const struct {
        uint8_t burst;
        int control;
    } cases[] = {{3U, 1}, {4U, 1}, {5U, 1}, {6U, 0}, {7U, 0}, {9U, 0}};

    DSD_MEMSET(&opts, 0, sizeof(opts));
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        prepare_state(&state, payload, reliab);
        reset_fixture();
        g_decoded_burst = cases[i].burst;
        dmr_data_sync(&opts, &state);
        assert(g_confidence_calls == 1);
        assert(g_control_confidence_calls == cases[i].control);
        assert(g_handler_calls == 1 && g_handler_burst == cases[i].burst);
    }
}

static void
test_connect_plus_idle_bursts_clear_tuned_sync_times(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload, reliab);
    reset_fixture();

    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    state.is_con_plus = 1;
    state.dmrburstL = 9;
    state.last_cc_sync_time = 10;
    state.last_vc_sync_time = 20;
    state.last_cc_sync_time_m = 30.0;
    state.last_vc_sync_time_m = 40.0;
    g_decoded_slot = 1;
    g_decoded_burst = 9;

    dmr_data_sync(&opts, &state);

    assert(g_handler_calls == 1);
    assert(state.dmrburstL == 9);
    assert(state.dmrburstR == 9);
    assert(state.last_cc_sync_time == 0);
    assert(state.last_vc_sync_time == 0);
    assert(state.last_cc_sync_time_m == 0.0);
    assert(state.last_vc_sync_time_m == 0.0);
}

/* The burst's own sync word names its sender (spec 2.13, TS 102 361-1 Table 9.2): the BS- and MS-sourced data syncs,
   each direct-mode slot's, or none. Read at the received polarity's correction, so an inverted carrier's sync names
   the same sender; read from the single-slot path's corrected payload (MS mode) and from the two-slot path's cached
   dibits alike. */
static void
test_burst_origin_from_sync(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];

    static const struct {
        const char* sync;
        dmr_burst_origin origin;
    } cases[] = {
        {DMR_BS_DATA_SYNC, DMR_BURST_ORIGIN_BS},
        {DMR_MS_DATA_SYNC, DMR_BURST_ORIGIN_MS},
        {DMR_DIRECT_MODE_TS1_DATA_SYNC, DMR_BURST_ORIGIN_DIRECT_TS1},
        {DMR_DIRECT_MODE_TS2_DATA_SYNC, DMR_BURST_ORIGIN_DIRECT_TS2},
        {DMR_MS_VOICE_SYNC, DMR_BURST_ORIGIN_UNKNOWN},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (int path = 0; path < 3; path++) {
            /* 0: the single-slot path's corrected payload; 1, 2: the cached dibits at normal and inverted polarity. */
            DSD_MEMSET(&opts, 0, sizeof(opts));
            prepare_state(&state, payload, reliab);
            reset_fixture();
            fill_sync_payload(payload, cases[i].sync);
            if (path == 0) {
                state.dmr_ms_mode = 1;
                for (size_t k = 0; k < 24U; k++) {
                    state.dmr_stereo_payload[66U + k] = payload[66U + k];
                }
            } else {
                state.dmr_stereo = 0;
                opts.inverted_dmr = path == 2;
                for (size_t k = 0; k < 24U && path == 2; k++) {
                    payload[66U + k] ^= 2;
                }
            }
            dmr_data_sync(&opts, &state);
            assert(g_handler_calls == 1);
            assert(g_handler_origin == (int)cases[i].origin);
        }
    }
}

/* A standalone burst on the single-slot decoder copies no call unless it is a voice LC header: a PI header, a data
   header or an idle burst costs no call copy, and a header reads its lane's call once, after its dispatch (its mark
   before it is the lane's epoch and revision alone). */
static void
test_mono_burst_copies_no_call_but_a_headers(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    static dsd_dibit_soft_t reliab[90];
    static const uint8_t bursts[] = {0U, 6U, 9U, 1U};
    for (size_t i = 0; i < sizeof bursts; i++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        prepare_state(&state, payload, reliab);
        reset_fixture();
        opts.dmr_mono = 1;
        state.dmr_stereo = 0;
        state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
        state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1;
        g_decoded_slot = 1;
        g_decoded_burst = bursts[i];
        g_handler_observes = bursts[i] == 1U;
        g_handler_target = 700U;
        assert(dsd_call_state_ensure(&state) == 1); /* A live decoder's state always has its call store. */
        const long before = dsd_call_state_test_snapshot_copies();
        dmr_data_sync(&opts, &state);
        const long copies = dsd_call_state_test_snapshot_copies() - before;
        assert(g_handler_calls == 1 && g_handler_burst == bursts[i]);
        assert(copies == (bursts[i] == 1U ? 1L : 0L));
        dsd_state_ext_free_all(&state);
    }
    g_handler_observes = 0;
}

/* A fixture on the heap, its payload and confidences with it. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int payload[90];
    dsd_dibit_soft_t reliab[90];
} data_fixture;

static data_fixture*
new_data_fixture(void) {
    data_fixture* f = calloc(1, sizeof(*f));
    assert(f != NULL);
    f->opts = calloc(1, sizeof(*f->opts));
    f->state = calloc(1, sizeof(*f->state));
    assert(f->opts != NULL && f->state != NULL);
    return f;
}

static void
free_data_fixture(data_fixture* f) {
    free(f->state);
    free(f->opts);
    free(f);
}

/* The burst loop's slot goes over a TACT that needed a correction, for the burst's lights, its slot fields, its evidence and
   its dispatch. A TACT received whole keeps its slot, whatever the loop counted, and so does a burst of another colour code
   than the locked one, before the gate notes it (the one that moves the lock is search evidence for its slot). */
static void
test_loop_slot_goes_over_a_corrected_tact(void) {
    enum { CORRECTED, WHOLE, OTHER_SYSTEM, CASES };

    data_fixture* f = new_data_fixture();
    for (int c = 0; c < CASES; c++) {
        DSD_MEMSET(f->opts, 0, sizeof(*f->opts));
        prepare_state(f->state, f->payload, f->reliab);
        reset_fixture();
        f->state->dmr_confidence_locked = 1U;
        f->state->dmr_confidence_color_code = c == OTHER_SYSTEM ? 2U : 5U;
        g_decoded_slot = 1;
        g_relock_to = c == OTHER_SYSTEM ? 5 : -1;
        g_hamming_corrects = c != WHOLE;
        const int slot = c == CORRECTED ? 0 : 1;

        dmr_data_sync_loop_slot(f->opts, f->state, 0U);

        assert(g_handler_calls == 1 && g_cach_calls == 1);
        assert(g_confidence_slot == slot && g_handler_slot == slot && f->state->currentslot == slot);
        /* A TACT that names the other slot, corrected or whole, leaves both slots' voice as it is, and so does another
           system's burst (test_voice_ends_only_where_the_slot_is_certain()). */
        assert(g_voice_ends == 0);
        assert(strcmp(f->state->slot1light, slot ? " slot1 " : "[slot1]") == 0);
        assert(strcmp(f->state->slot2light, slot ? "[slot2]" : " slot2 ") == 0);
        assert(f->state->dmrburstL == (slot ? 0U : 7U) && f->state->dmrburstR == (slot ? 7U : 0U));
    }
    free_data_fixture(f);
}

/* One hunt data burst on @p slot, its read-back ending at @p clock. Its slot lights are set with its sync, before the live
   rest of its slot type is waited for. */
static void
hunt_burst(dsd_opts* opts, dsd_state* state, int payload[90], dsd_dibit_soft_t reliab[90], uint8_t slot,
           uint64_t clock) {
    state->dmr_stereo = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->dmr_payload_p = payload + 90;
    state->dmr_soft_p = reliab + 90;
    state->symbol_clock = clock;
    g_live_dibit_index = 0;
    g_decoded_slot = slot;
    g_slot2light_at_live[0] = '\0';
    dmr_data_sync(opts, state);
    assert(strcmp(g_slot2light_at_live, slot ? "[slot2]" : " slot2 ") == 0);
}

/* The slot the run gives a burst at @p clock whose TACT names @p tact. */
static uint8_t
slot_by_run(const dsd_opts* opts, dsd_state* state, uint64_t clock, uint8_t tact) {
    state->symbol_clock = clock;
    const dmr_slot_run_place at = dmr_slot_run_here(opts, state);
    return dmr_slot_run_next(state, &at, tact);
}

/* The hunt's data bursts make a run while each is the next one, on the other slot, of one reception: two of them give the
   burst right after them its slot, 144 symbols on within the grid's slips, and any burst further on none. */
static void
test_hunt_bursts_run_names_the_next_slot(void) {
    data_fixture* f = new_data_fixture();
    DSD_MEMSET(f->opts, 0, sizeof(*f->opts));
    prepare_state(f->state, f->payload, f->reliab);
    reset_fixture();

    hunt_burst(f->opts, f->state, f->payload, f->reliab, 1U, 1000U);
    assert(slot_by_run(f->opts, f->state, 1144U, 1U) == 1U); /* one burst says nothing yet */
    hunt_burst(f->opts, f->state, f->payload, f->reliab, 0U, 1144U);
    assert(f->state->dmr_slot_run_len == 2U);
    assert(slot_by_run(f->opts, f->state, 1288U, 0U) == 1U && slot_by_run(f->opts, f->state, 1288U, 1U) == 1U);
    assert(slot_by_run(f->opts, f->state, 1288U - 12U, 0U) == 1U
           && slot_by_run(f->opts, f->state, 1288U + 12U, 0U) == 1U);
    assert(slot_by_run(f->opts, f->state, 1288U - 13U, 0U) == 0U
           && slot_by_run(f->opts, f->state, 1288U + 13U, 0U) == 0U);
    assert(slot_by_run(f->opts, f->state, 1144U + 288U, 0U) == 0U
           && slot_by_run(f->opts, f->state, 1144U + 432U, 0U) == 0U);
    assert(slot_by_run(f->opts, f->state, 1000U, 0U) == 0U); /* a clock behind the run's */

    /* Another reception or polarity: the run says nothing. */
    f->state->symbol_clock_epoch++;
    assert(slot_by_run(f->opts, f->state, 1288U, 0U) == 0U);
    f->state->symbol_clock_epoch--;
    f->state->carrier_seq++;
    assert(slot_by_run(f->opts, f->state, 1288U, 0U) == 0U);
    f->state->carrier_seq--;
    f->state->rx_tune_seq++;
    assert(slot_by_run(f->opts, f->state, 1288U, 0U) == 0U);
    f->state->rx_tune_seq--;
    f->opts->inverted_dmr = 1;
    assert(slot_by_run(f->opts, f->state, 1288U, 0U) == 0U);
    f->opts->inverted_dmr = 0;
    assert(slot_by_run(f->opts, f->state, 1288U, 0U) == 1U);
    free_data_fixture(f);
}

/* What starts a run over, and what ends it. */
static void
test_hunt_bursts_that_break_the_run(void) {
    data_fixture* f = new_data_fixture();

    enum { SAME_SLOT, GAP, OTHER_CODE, REJECTED, PENDING, BAD_SLOT_TYPE, CUT, RETUNES, IN_THE_LOOP, CASES };

    static const uint8_t want_len[CASES] = {1U, 1U, 1U, 0U, 0U, 0U, 0U, 3U, 2U};
    for (int c = 0; c < CASES; c++) {
        DSD_MEMSET(f->opts, 0, sizeof(*f->opts));
        prepare_state(f->state, f->payload, f->reliab);
        reset_fixture();
        g_decoded_burst = 9; /* idle: pending ones are dispatched, and still count for nothing */
        hunt_burst(f->opts, f->state, f->payload, f->reliab, 1U, 1000U);
        hunt_burst(f->opts, f->state, f->payload, f->reliab, 0U, 1144U);
        assert(f->state->dmr_slot_run_len == 2U);

        uint8_t slot = 1U;
        uint64_t clock = 1288U;
        switch (c) {
            case SAME_SLOT: slot = 0U; break;
            case GAP: clock = 1144U + 288U; break;
            case OTHER_CODE: g_decoded_color = 6; break;
            case REJECTED: g_confidence_result = DMR_CONFIDENCE_REJECT; break;
            case PENDING: g_confidence_result = DMR_CONFIDENCE_PENDING; break;
            case BAD_SLOT_TYPE: g_golay_ok = 0; break;
            case CUT: g_interrupt_at = 20; break;
            case RETUNES: g_handler_moves_receiver = 1; break;
            default: break;
        }
        if (c == IN_THE_LOOP) {
            f->state->dmr_stereo = 1;
            dmr_data_sync(f->opts, f->state);
        } else {
            hunt_burst(f->opts, f->state, f->payload, f->reliab, slot, clock);
        }
        g_handler_moves_receiver = 0;
        assert(f->state->dmr_slot_run_len == want_len[c]);
        if (c == RETUNES) {
            /* the run stays with the reception it was heard on */
            assert(slot_by_run(f->opts, f->state, clock + 144U, 1U) == 1U);
        }
    }
    free_data_fixture(f);
}

/* A data burst bounds its slot's voice only in the burst loop, whose order proves the slot, and only once the colour-code
   gate took it: one the hunt read alone may carry a misread TACT, and one of another colour code is another system's. */
static void
test_voice_ends_only_where_the_slot_is_certain(void) {
    enum { LOOP, HUNT, REJECTED, OTHER_SYSTEM, CASES };

    data_fixture* f = new_data_fixture();
    for (int c = 0; c < CASES; c++) {
        for (uint8_t slot = 0; slot < 2U; slot++) {
            DSD_MEMSET(f->opts, 0, sizeof(*f->opts));
            prepare_state(f->state, f->payload, f->reliab);
            reset_fixture();
            f->state->dmr_confidence_locked = 1U;
            /* Another system's burst on the loop's slot, which moves the lock to its colour code: its slots are its own. */
            f->state->dmr_confidence_color_code = c == OTHER_SYSTEM ? 2U : 5U;
            g_relock_to = c == OTHER_SYSTEM ? 5 : -1;
            g_decoded_slot = slot;
            if (c == REJECTED) {
                g_confidence_result = DMR_CONFIDENCE_REJECT;
            }
            if (c == HUNT) {
                dmr_data_sync(f->opts, f->state);
            } else {
                dmr_data_sync_loop_slot(f->opts, f->state, slot);
            }
            assert(g_voice_ends == (c == LOOP) && g_voice_end_slot == (c == LOOP ? slot : -1));
        }
    }
    free_data_fixture(f);
}

int
main(void) {
    test_data_sync_dispatches_burst_and_reliability();
    test_ms_data_sync_skips_cach_and_drops_a_conflicting_code();
    test_ms_back_to_back_colour_codes();
    test_ms_header_of_another_system_waits_for_the_lock();
    test_bs_header_unread_under_a_call_holds_its_voice();
    test_ms_colour_change_resets_ras();
    test_data_burst_receive_slot();
    test_mono_burst_copies_no_call_but_a_headers();
    test_mono_option_keeps_bs_confidence_and_cach();
    test_cach_dropped_when_the_dispatch_moved_the_receiver();
    test_cach_failure_resets_without_dispatch();
    test_golay_failure_resets_and_skips_live_tail();
    test_voice_ends_only_where_the_slot_is_certain();
    test_burst_not_read_back_whole_decodes_nothing();
    test_live_second_half_reliability_and_debug_output();
    test_read_back_confidences_stay_with_their_dibits();
    test_live_half_split_by_a_carrier_boundary_is_dropped();
    test_live_half_cut_by_an_input_interruption_is_dropped();
    test_slot_type_split_by_a_carrier_boundary_notes_nothing();
    test_live_reliability_is_forwarded_unscaled();
    test_direct_mode_sync_overrides_cach_slot();
    test_burst_origin_from_sync();
    test_confidence_pending_and_reject_gate_dispatch();
    test_control_bursts_use_the_control_note();
    test_connect_plus_idle_bursts_clear_tuned_sync_times();
    test_loop_slot_goes_over_a_corrected_tact();
    test_hunt_bursts_run_names_the_next_slot();
    test_hunt_bursts_that_break_the_run();
    DSD_FPRINTF(stdout, "DMR_DATA_SYNC: OK\n");
    return 0;
}
