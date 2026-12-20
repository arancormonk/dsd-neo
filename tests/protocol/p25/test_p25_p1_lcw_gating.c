// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 P1 LCW gating tests: verify Packet (0x10) and Encrypted (0x40)
 * service options block tuning via the trunk SM when tuning policies are
 * disabled.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../test_support/radio_policy_test.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

// Strong stub to capture VC tuning attempts from the SM path
static int g_tunes = 0;
static int g_returns = 0;

dsd_trunk_tune_result
// NOLINTNEXTLINE(misc-use-internal-linkage)
trunk_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)request_id;
    (void)ted_sps;
    g_tunes++;
    opts->trunk_is_tuned = 1;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = freq;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

// No-op stubs to satisfy link of LCW path helpers

dsd_trunk_tune_result
// NOLINTNEXTLINE(misc-use-internal-linkage)
return_to_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)request_id;
    g_returns++;
    opts->trunk_is_tuned = 0;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static void
install_trunk_tuning_hooks(void) {
    dsd_trunk_tuning_hooks hooks = {0};
    hooks.tune_to_freq_request = trunk_tune_to_freq;
    hooks.return_to_cc_request = return_to_cc;
    dsd_trunk_tuning_hooks_set(hooks);
}

// No-op alias/GPS helpers for LCW
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_header_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
l3h_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
tait_iso7_embedded_alias_decode(dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len, uint8_t* input) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)len;
    (void)input;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_gps(const dsd_opts* opts, dsd_state* state, const uint8_t lc_bits[], const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)lc_bits;
    (void)ctx;
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_harris(const dsd_opts* opts, dsd_state* state, const uint8_t* body, const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)body;
    (void)ctx;
    return 0;
}

static void
set_bits_msb(uint8_t* bits, int start, int width, unsigned value) {
    for (int i = 0; i < width; i++) {
        int bit = (value >> (width - 1 - i)) & 1;
        bits[start + i] = (uint8_t)bit;
    }
}

static int
expect_eq_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

/* The epoch of the call slot 0 holds: the call a TDULC that ended it speaks for (processTDULC()). */
static uint64_t
slot0_call_epoch(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 ? call.epoch : 0U;
}

static int
init_retained_p1_call(dsd_opts* opts, dsd_state* state, int tg, int src) {
    const long freq = 851125000;
    dsd_state_ext_free_all(state);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->trunk_hangtime = 2.0F;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 851000000;
    state->p25_iden_fdma[1].base_freq = 851000000 / 5;
    state->p25_iden_fdma[1].chan_type = 0;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].trust = 2;
    state->p25_iden_fdma[1].populated = 1;
    state->p25_chan_tdma_explicit[1] = 1;
    g_tunes = 0;
    g_returns = 0;

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_init_ctx(sm, opts, state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x100A, freq, tg, src, 0);
    p25_sm_event(sm, opts, state, &ev);
    if (sm->state != P25_SM_TUNED || g_tunes != 1) {
        return 0;
    }
    if (!p25_sm_emit_active_call(opts, state, 0, tg, 0, src, 1, 0)) {
        return 0;
    }
    if (!p25_sm_emit_end_call_at(opts, state, 0, tg, src, dsd_decode_now_mono_s())) {
        return 0;
    }
    return sm->state == P25_SM_TUNED && sm->slots[0].grant_active && !sm->slots[0].voice_active;
}

static int
test_mfid90_regroup_reassigns_retained_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    int rc = 0;

    rc |= expect_eq_int("MFID90 retained fixture", init_retained_p1_call(&opts, &state, 0x1234, 0x010203), 1);
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    set_bits_msb(lcw, 0, 8, 0x00);
    set_bits_msb(lcw, 8, 8, 0x90);
    set_bits_msb(lcw, 32, 16, 0x3456);
    set_bits_msb(lcw, 48, 24, 0x040506);

    p25_lcw(&opts, &state, lcw, 0);

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("MFID90 regroup remains tuned", sm->state, P25_SM_TUNED);
    rc |= expect_eq_int("MFID90 regroup no retune", g_tunes, 1);
    rc |= expect_eq_int("MFID90 regroup no release", g_returns, 0);
    rc |= expect_eq_int("MFID90 regroup SM target", sm->slots[0].ota_tg, 0x3456);
    rc |= expect_eq_int("MFID90 regroup SM source", sm->slots[0].src, 0x040506);
    rc |= expect_eq_int("MFID90 regroup voice active", sm->slots[0].voice_active, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_extended_private_resolves_retained_identity(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    const int target = 0x034567;
    const int source = 0x040506;
    const int svc = 0x81;
    int rc = 0;

    rc |= expect_eq_int("extended private retained fixture", init_retained_p1_call(&opts, &state, 0x1234, 0x010203), 1);
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    set_bits_msb(lcw, 0, 8, 0x4A);
    /* TIA-102.AABF-D §7.3.29 (issue #1062): octet 1 is Reserved and S (always 1), octet 2 the service options. */
    set_bits_msb(lcw, 8, 8, 0x01);
    set_bits_msb(lcw, 16, 8, (unsigned)svc);
    set_bits_msb(lcw, 24, 24, (unsigned)target);
    set_bits_msb(lcw, 48, 24, (unsigned)source);

    p25_lcw(&opts, &state, lcw, 0);

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("extended private remains tuned", sm->state, P25_SM_TUNED);
    rc |= expect_eq_int("extended private no retune", g_tunes, 1);
    rc |= expect_eq_int("extended private no release", g_returns, 0);
    rc |= expect_eq_int("extended private identity accepted", state.p25_p1_identity_pending, 0);
    rc |= expect_eq_int("extended private SM target", sm->slots[0].dst, target);
    rc |= expect_eq_int("extended private SM source", sm->slots[0].src, source);
    rc |= expect_eq_int("extended private SM call kind", sm->slots[0].is_group, 0);
    rc |= expect_eq_int("extended private service options", state.dmr_so, svc);
    rc |= expect_eq_int("extended private SM service options", sm->slots[0].svc_bits, svc);
    dsd_call_snapshot call;
    rc |= expect_eq_int("extended private canonical", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq_int("extended private canonical target", (int)call.ota_target_id, target);
    rc |= expect_eq_int("extended private canonical source", (int)call.ota_source_id, source);
    rc |= expect_eq_int("extended private canonical kind", call.kind, DSD_CALL_KIND_PRIVATE_VOICE);
    rc |= expect_eq_int("extended private emergency classification", call.emergency, 1);
    rc |= expect_eq_int("extended private canonical service options", call.service_options, svc);
    rc |= expect_eq_int("extended private voice active", sm->slots[0].voice_active, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_extended_private_encrypted_service_lockout(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    const int target = 0x034567;
    const int source = 0x040506;
    int rc = 0;

    rc |=
        expect_eq_int("extended private encrypted fixture", init_retained_p1_call(&opts, &state, 0x1234, 0x010203), 1);
    opts.trunk_tune_enc_calls = 0;
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    set_bits_msb(lcw, 0, 8, 0x4A);
    /* Octet 2 carries the service options (TIA-102.AABF-D §7.3.29); octet 1's Reserved and S never read as them. */
    set_bits_msb(lcw, 8, 8, 0x01);
    set_bits_msb(lcw, 16, 8, 0x40);
    set_bits_msb(lcw, 24, 24, (unsigned)target);
    set_bits_msb(lcw, 48, 24, (unsigned)source);

    p25_lcw(&opts, &state, lcw, 0);

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("extended private encrypted remains tuned", sm->state, P25_SM_TUNED);
    rc |= expect_eq_int("extended private encrypted no release", g_returns, 0);
    rc |= expect_eq_int("extended private encrypted no follow-up retune", g_tunes, 1);
    rc |= expect_eq_int("extended private encrypted service options", state.dmr_so, 0x40);
    rc |= expect_eq_int("extended private encrypted SM service options", sm->slots[0].svc_bits, 0x40);
    rc |= expect_eq_int("extended private encrypted classification", state.p25_crypto_state[0],
                        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_eq_int("extended private encrypted audio gate", state.p25_p2_audio_allowed[0], 0);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_telephone_resolves_retained_identity(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    const int target = 0x034567;
    const int timer = 125;
    int rc = 0;

    rc |= expect_eq_int("telephone retained fixture", init_retained_p1_call(&opts, &state, 0x1234, 0x010203), 1);
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    set_bits_msb(lcw, 0, 8, 0x46);
    set_bits_msb(lcw, 16, 8, 0x00);
    set_bits_msb(lcw, 32, 16, (unsigned)timer);
    set_bits_msb(lcw, 48, 24, (unsigned)target);

    p25_lcw(&opts, &state, lcw, 0);

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("telephone remains tuned", sm->state, P25_SM_TUNED);
    rc |= expect_eq_int("telephone no retune", g_tunes, 1);
    rc |= expect_eq_int("telephone no release", g_returns, 0);
    rc |= expect_eq_int("telephone identity accepted", state.p25_p1_identity_pending, 0);
    rc |= expect_eq_int("telephone SM target", sm->slots[0].dst, target);
    rc |= expect_eq_int("telephone SM source unknown", sm->slots[0].src, 0);
    rc |= expect_eq_int("telephone SM call kind", sm->slots[0].is_group, 0);
    rc |= expect_eq_int("telephone voice active", sm->slots[0].voice_active, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_telephone_after_missed_boundary_drops_old_source(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    const int old_tg = 0x1234;
    const int old_source = 0x010203;
    const int target = 0x034567;
    int rc = 0;

    rc |=
        expect_eq_int("telephone missed-boundary fixture", init_retained_p1_call(&opts, &state, old_tg, old_source), 1);
    rc |= expect_eq_int("telephone prior epoch reopened",
                        p25_sm_emit_active_call(&opts, &state, 0, old_tg, 0, old_source, 1, 0), 1);

    DSD_MEMSET(lcw, 0, sizeof(lcw));
    set_bits_msb(lcw, 0, 8, 0x46);
    set_bits_msb(lcw, 16, 8, 0x00);
    set_bits_msb(lcw, 32, 16, 125);
    set_bits_msb(lcw, 48, 24, (unsigned)target);
    p25_lcw(&opts, &state, lcw, 0);

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("telephone missed-boundary remains tuned", sm->state, P25_SM_TUNED);
    rc |= expect_eq_int("telephone missed-boundary no retune", g_tunes, 1);
    rc |= expect_eq_int("telephone missed-boundary no release", g_returns, 0);
    rc |= expect_eq_int("telephone missed-boundary target", sm->slots[0].dst, target);
    rc |= expect_eq_int("telephone missed-boundary source unknown", sm->slots[0].src, 0);
    dsd_call_snapshot call;
    rc |= expect_eq_int("telephone missed-boundary canonical", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq_int("telephone missed-boundary canonical source cleared", (int)call.ota_source_id, 0);
    rc |= expect_eq_int("telephone missed-boundary call kind", sm->slots[0].is_group, 0);
    rc |= expect_eq_int("telephone missed-boundary voice active", sm->slots[0].voice_active, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_rejected_lcw_stops_post_processing(int format, int mfid) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    const int old_tg = 0x1234;
    int rc = 0;

    rc |= expect_eq_int("rejected LCW retained fixture", init_retained_p1_call(&opts, &state, old_tg, 0x010203), 1);
    if (format == 0x00) {
        state.tg_hold = old_tg;
    } else {
        opts.trunk_tune_private_calls = 0;
    }
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;

    DSD_MEMSET(lcw, 0, sizeof(lcw));
    set_bits_msb(lcw, 0, 8, (unsigned)format);
    set_bits_msb(lcw, 8, 8, (unsigned)mfid);
    set_bits_msb(lcw, 16, 8, 0x40);
    if (format == 0x00) {
        set_bits_msb(lcw, 32, 16, 0x3456);
    } else {
        set_bits_msb(lcw, 24, 24, 0x034567);
    }
    set_bits_msb(lcw, 48, 24, 0x040506);

    p25_lcw(&opts, &state, lcw, 0);

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("rejected LCW returned to CC", sm->state, P25_SM_ON_CC);
    rc |= expect_eq_int("rejected LCW released once", g_returns, 1);
    rc |= expect_eq_int("rejected LCW crypto remains reset", state.p25_crypto_state[0], DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_eq_int("rejected LCW crypto timer remains reset", sm->slots[0].crypto_attempt_m > 0.0, 0);
    dsd_call_snapshot call;
    rc |= expect_eq_int("rejected LCW canonical retained", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq_int("rejected LCW canonical remains ended", call.phase, DSD_CALL_PHASE_ENDED);
    dsd_state_ext_free_all(&state);
    return rc;
}

#define LCGRGR_SG  1400
#define LCGRGR_SRC 0x040506

/* Group Voice Channel User (LCO 0x00): standard (MFID 00) or Motorola LCGRGR (MFID 90), whose group is the patch
   supergroup. */
static void
build_group_voice_user_lcw(uint8_t lcw[72], int mfid, int svc, int group, int source) {
    DSD_MEMSET(lcw, 0, 72);
    set_bits_msb(lcw, 0, 8, 0x00);
    set_bits_msb(lcw, 8, 8, (unsigned)mfid);
    set_bits_msb(lcw, 16, 8, (unsigned)svc);
    set_bits_msb(lcw, 32, 16, (unsigned)group);
    set_bits_msb(lcw, 48, 24, (unsigned)source);
}

static int
ga_recorded(const dsd_state* state, uint32_t rid, uint16_t tg) {
    for (size_t i = 0; i < sizeof(state->p25_ga_rid) / sizeof(state->p25_ga_rid[0]); i++) {
        if (state->p25_ga_rid[i] == rid && state->p25_ga_tg[i] == tg) {
            return 1;
        }
    }
    return 0;
}

/* A clear call on the supergroup, followed, with audio open. Its HDU's definitive ALGID 0x80 classified it CLEAR, so
   a voice user of the same identity keeps that classification (p25_voice_start_should_preserve_p1_crypto()): only the
   LC's encrypted service option can close the gate. */
static int
init_established_clear_call(dsd_opts* opts, dsd_state* state) {
    if (!init_retained_p1_call(opts, state, LCGRGR_SG, LCGRGR_SRC)) {
        return 0;
    }
    if (!p25_sm_emit_active_call(opts, state, 0, LCGRGR_SG, 0, LCGRGR_SRC, 1, 0)) {
        return 0;
    }
    state->payload_algid = 0x80;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state->p25_p2_audio_allowed[0] = 1;
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "OLD ALIAS");
    return 1;
}

/* An encrypted voice user on the established clear call closes the gate until the crypto is classified again. The
   standard LCO 0x00 already does (preservation); LCGRGR must do the same for a patched call. */
static int
test_group_voice_user_parity(int mfid) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    char tag[96];
    int rc = 0;

    DSD_SNPRINTF(tag, sizeof tag, "mfid %02X established clear fixture", mfid);
    rc |= expect_eq_int(tag, init_established_clear_call(&opts, &state), 1);
    build_group_voice_user_lcw(lcw, mfid, 0x40, LCGRGR_SG, LCGRGR_SRC);
    p25_lcw(&opts, &state, lcw, 0);

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    DSD_SNPRINTF(tag, sizeof tag, "mfid %02X call kept", mfid);
    rc |= expect_eq_int(tag, sm->state == P25_SM_TUNED && sm->slots[0].ota_tg == LCGRGR_SG, 1);
    DSD_SNPRINTF(tag, sizeof tag, "mfid %02X encrypted revokes clear state", mfid);
    rc |= expect_eq_int(tag, state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    DSD_SNPRINTF(tag, sizeof tag, "mfid %02X encrypted closes audio gate", mfid);
    rc |= expect_eq_int(tag, state.p25_p2_audio_allowed[0], 0);
    DSD_SNPRINTF(tag, sizeof tag, "mfid %02X service options", mfid);
    rc |= expect_eq_int(tag, state.dmr_so, 0x40);
    DSD_SNPRINTF(tag, sizeof tag, "mfid %02X talker alias cleared", mfid);
    rc |= expect_eq_int(tag, state.generic_talker_alias[0][0], '\0');
    DSD_SNPRINTF(tag, sizeof tag, "mfid %02X group affiliation", mfid);
    rc |= expect_eq_int(tag, ga_recorded(&state, LCGRGR_SRC, LCGRGR_SG), 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Tags slot 0's live alias "OLD ALIAS" as published for call @p epoch under the reception now. */
static void
tag_alias(dsd_state* state, uint64_t epoch) {
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "OLD ALIAS");
    state->generic_talker_alias_epoch[0] = epoch;
    state->generic_talker_alias_rx_gen[0] = dsd_state_reception_generation(state);
}

/* A talker alias belongs to its call, and the voice user repeats in every LDU1 while the alias arrives in pieces after
   it: a voice user that goes on with the call the alias was published for keeps it. Dropping it at every LDU1 made a
   Phase 1 alias flash on and off in the terminal UI. A new talker, an alias left from another call and a TDULC drop
   it. */
static int
test_voice_user_keeps_its_calls_alias(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    uint8_t lcw[72];
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }

    rc |= expect_eq_int("alias keep fixture", init_established_clear_call(opts, state), 1);
    const uint64_t epoch = slot0_call_epoch(state);
    /* Published as the decoder publishes it: alias enrichment, under a reception generation that is not zero. */
    Event_History_I* history = (Event_History_I*)calloc(2U, sizeof(Event_History_I));
    if (!history) {
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
        return 1;
    }
    init_event_history(&history[0], 0, 255);
    init_event_history(&history[1], 0, 255);
    state->event_history_s = history;
    state->rx_id.epoch = 7U;
    state->generic_talker_alias[0][0] = '\0';
    rc |= expect_eq_int("alias published",
                        dsd_event_enrich_alias(state, 0U, DSD_SYNC_P25P1_POS, epoch, "OLD ALIAS") >= 0, 1);
    rc |= expect_eq_int("alias shown", strcmp(state->generic_talker_alias[0], "OLD ALIAS") == 0, 1);
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC);
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("repeated voice user keeps the call", slot0_call_epoch(state) == epoch, 1);
    rc |= expect_eq_int("repeated voice user keeps the call's alias",
                        strcmp(state->generic_talker_alias[0], "OLD ALIAS") == 0, 1);

    /* Another system named on the carrier (a new reception generation): the alias was not published under it. */
    state->rx_id.epoch++;
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("another reception drops the alias", state->generic_talker_alias[0][0], '\0');

    tag_alias(state, slot0_call_epoch(state));
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC + 1);
    const uint64_t before_talker = slot0_call_epoch(state);
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("new talker begins a call", slot0_call_epoch(state) != before_talker, 1);
    rc |= expect_eq_int("new talker drops the old talker's alias", state->generic_talker_alias[0][0], '\0');

    /* An alias published for an earlier call, on a call that is open now, is not this call's. */
    tag_alias(state, before_talker);
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("earlier call's alias dropped", state->generic_talker_alias[0][0], '\0');

    /* The same unit number needing a Source ID Extension (S set) is another system's radio: not the alias's talker. */
    tag_alias(state, slot0_call_epoch(state));
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC + 1);
    lcw[31] = 1U;
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("extension-required source drops the alias", state->generic_talker_alias[0][0], '\0');

    /* A Source ID Extension no voice user asked for (issue #1062) names nobody on the call: the call keeps its talker,
       its epoch and its alias. */
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC + 1);
    p25_lcw(opts, state, lcw, 0);
    const uint64_t before_ext = slot0_call_epoch(state);
    tag_alias(state, before_ext);
    uint8_t ext[72];
    DSD_MEMSET(ext, 0, sizeof ext);
    set_bits_msb(ext, 0, 8, 0x49);
    set_bits_msb(ext, 16, 20, 0xABCDEU);
    set_bits_msb(ext, 36, 12, 0x2A7U);
    set_bits_msb(ext, 48, 24, (unsigned)(LCGRGR_SRC + 7));
    p25_lcw(opts, state, ext, 0);
    rc |= expect_eq_int("unrequested extension keeps the call", slot0_call_epoch(state) == before_ext, 1);
    dsd_call_snapshot kept;
    rc |=
        expect_eq_int("unrequested extension keeps the talker",
                      dsd_call_state_get(state, 0U, &kept) > 0 && kept.ota_source_id == (uint64_t)(LCGRGR_SRC + 1), 1);
    rc |= expect_eq_int("unrequested extension keeps the alias",
                        strcmp(state->generic_talker_alias[0], "OLD ALIAS") == 0, 1);

    /* A foreign radio (Source ID Extension required) keeps its alias across its own repeats; a local radio with the
       same number on the same call (no end decoded) is another radio and drops it. */
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC + 5);
    lcw[31] = 1U;
    p25_lcw(opts, state, lcw, 0);
    tag_alias(state, slot0_call_epoch(state));
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("foreign radio's repeat keeps its alias",
                        strcmp(state->generic_talker_alias[0], "OLD ALIAS") == 0, 1);
    lcw[31] = 0U;
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("local radio with the same number drops the foreign alias", state->generic_talker_alias[0][0],
                        '\0');

    /* A voice user naming a special address (a dispatcher) on the same call names no radio: not the alias's talker. */
    tag_alias(state, slot0_call_epoch(state));
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, 0xFFFFFD);
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("special source drops the alias", state->generic_talker_alias[0][0], '\0');

    /* Text a decoder set outside call enrichment (epoch 0) is no P25 call's either, even on a repeat of the call's own
       local voice user. */
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC + 3);
    p25_lcw(opts, state, lcw, 0);
    tag_alias(state, slot0_call_epoch(state));
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("own talker's repeat keeps the tagged alias",
                        strcmp(state->generic_talker_alias[0], "OLD ALIAS") == 0, 1);
    tag_alias(state, 0U);
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("unbound alias dropped", state->generic_talker_alias[0][0], '\0');
    state->event_history_s = NULL;
    dsd_state_ext_free_all(state);
    free(history);
    free(state);
    free(opts);
    return rc;
}

/* A full SUID naming another system's home for the number a local voice user checked (a Source ID Extension no voice
   user asked for, or Tait's Subscriber FQ-SUID) withdraws the verdict: no alias is learned for it
   (dsd_call_state_source_learnable()). The transmission's talker is then in doubt, and stays unchecked until a header
   begins another transmission (issue #1062). In hangtime, a claim naming another source takes the verdict mirrored on the retained call away; a
   claim naming the call's own source leaves it. */
static int
test_foreign_suid_withdraws_learning(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    uint8_t lcw[72];
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    rc |= expect_eq_int("suid fixture", init_retained_p1_call(opts, state, LCGRGR_SG, LCGRGR_SRC), 1);
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC);
    p25_lcw(opts, state, lcw, 0);
    dsd_call_snapshot call;
    rc |= expect_eq_int("hard voice user learnable",
                        dsd_call_state_get(state, 0U, &call) > 0 && dsd_call_state_source_learnable(state, &call), 1);
    uint8_t ext[72];
    DSD_MEMSET(ext, 0, sizeof ext);
    set_bits_msb(ext, 0, 8, 0x49);
    set_bits_msb(ext, 16, 20, 0xABCDEU);
    set_bits_msb(ext, 36, 12, 0x2A7U);
    set_bits_msb(ext, 48, 24, (unsigned)LCGRGR_SRC);
    p25_lcw(opts, state, ext, 0);
    rc |= expect_eq_int("foreign extension for the same number withdraws learning",
                        dsd_call_state_get(state, 0U, &call) > 0 && dsd_call_state_source_learnable(state, &call), 0);
    rc |= expect_eq_int("foreign extension keeps the talker", (int)call.ota_source_id, LCGRGR_SRC);
    set_bits_msb(ext, 0, 8, 0x01);
    set_bits_msb(ext, 8, 8, 0xD8);
    p25_lcw(opts, state, ext, 0);
    rc |= expect_eq_int("foreign Tait FQ-SUID for the same number keeps learning withdrawn",
                        dsd_call_state_get(state, 0U, &call) > 0 && dsd_call_state_source_learnable(state, &call), 0);
    rc |= expect_eq_int("foreign Tait FQ-SUID keeps the talker", (int)call.ota_source_id, LCGRGR_SRC);

    /* The call is in doubt for its epoch (issue #1062): a later local voice user's checked verdict is mirrored again,
       but the call's learning mark (dsd_call_snapshot::source_doubted) keeps it unlearnable, also after a header that
       continues it. */
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int(
        "doubted call: a local voice user's verdict is mirrored, the call stays marked",
        dsd_call_state_get(state, 0U, &call) > 0 && call.source_checked == 1U && call.source_doubted == 1U, 1);
    rc |= expect_eq_int("doubted call: not learnable", dsd_call_state_source_learnable(state, &call), 0);
    dsd_state_p25p1_forget_talker_marks(state); /* what processHDU() does at a header (p25p1_hdu.c) */
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("doubted call continued by a header: still not learnable",
                        dsd_call_state_get(state, 0U, &call) > 0 && dsd_call_state_source_learnable(state, &call), 0);
    /* A fresh call of the same radio is learnable again. */
    dsd_state_ext_free_all(state);
    rc |= expect_eq_int("fresh fixture", init_retained_p1_call(opts, state, LCGRGR_SG, LCGRGR_SRC), 1);
    p25_lcw(opts, state, lcw, 0);
    rc |= expect_eq_int("learnable on a fresh call",
                        dsd_call_state_get(state, 0U, &call) > 0 && dsd_call_state_source_learnable(state, &call), 1);
    rc |= expect_eq_int(
        "call ends", p25_sm_emit_end_call_at(opts, state, 0, LCGRGR_SG, LCGRGR_SRC, dsd_decode_now_mono_s()) != 0, 1);
    p25_sm_note_call_identity(state, 0, LCGRGR_SRC, LCGRGR_SG, 1, P25_SM_IDENTITY_CHECKED_ALL, 0U);
    rc |= expect_eq_int("hangtime claim of the same source keeps learning",
                        dsd_call_state_get(state, 0U, &call) > 0 && dsd_call_state_source_learnable(state, &call), 1);
    p25_sm_note_call_identity(state, 0, LCGRGR_SRC + 9, LCGRGR_SG, 1, P25_SM_IDENTITY_CHECKED_ALL, 0U);
    rc |= expect_eq_int("hangtime claim of another source takes learning away",
                        dsd_call_state_get(state, 0U, &call) > 0 && dsd_call_state_source_learnable(state, &call), 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* The identity a voice-user link control names reaches the trunk state machine as checked only when the link control was
   hard-decoded (spec 2.20); one a soft-erasure RS retry recovered leaves it unchecked. */
static int
test_voice_user_identity_checked_follows_hard_decode(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    int rc = 0;

    for (int soft = 0; soft < 2; soft++) {
        rc |= expect_eq_int("identity fixture", init_retained_p1_call(&opts, &state, LCGRGR_SG, LCGRGR_SRC), 1);
        build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, LCGRGR_SRC + 1);
        state.p25_p1_lcw_soft = (uint8_t)soft;
        p25_lcw(&opts, &state, lcw, 0);
        state.p25_p1_lcw_soft = 0U;
        rc |= expect_eq_int(soft ? "soft LC leaves the identity unchecked" : "hard LC checks the identity",
                            p25_sm_get_ctx()->slots[0].published.checked, soft ? 0 : P25_SM_IDENTITY_CHECKED_ALL);
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

/* Whether the patch table holds supergroup @p sg. */
static int
patch_recorded(const dsd_state* state, int sg) {
    for (int i = 0; i < state->p25_patch_count && i < DSD_P25_PATCH_MAX; i++) {
        if (state->p25_patch_sgid[i] == (uint16_t)sg) {
            return 1;
        }
    }
    return 0;
}

/* One group voice user (@p mfid 0x00 standard, 0x90 LCGRGR naming the supergroup), @p soft as the soft-erasure RS retry
   recovers it, from a new talker on the group: on a followed assignment (@p trunked, the retained-call fixture), or on a
   conventional channel. Records whether its voice started with that talker, and whether it learned the talker's group
   affiliation and the supergroup. */
typedef struct {
    int voice_started;
    int affiliation;
    int supergroup;
} soft_voice_user_result;

static int
run_voice_user_decode(int trunked, int mfid, int soft, soft_voice_user_result* out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    int rc = 0;
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    const uint32_t talker = LCGRGR_SRC + 1U;
    if (trunked) {
        rc |=
            expect_eq_int("voice user retained fixture", init_retained_p1_call(opts, state, LCGRGR_SG, LCGRGR_SRC), 1);
    } else {
        state->lastsynctype = DSD_SYNC_P25P1_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
    }
    uint8_t lcw[72];
    build_group_voice_user_lcw(lcw, mfid, 0x00, LCGRGR_SG, (int)talker);
    state->p25_p1_lcw_soft = (uint8_t)soft;
    p25_lcw(opts, state, lcw, 0);
    state->p25_p1_lcw_soft = 0U;

    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    const int open = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
    const p25_sm_slot_ctx_t* slot = &p25_sm_get_ctx()->slots[0];
    out->voice_started = trunked ? (slot->voice_active && slot->src == (int)talker)
                                 : (open && call.ota_source_id == talker && call.ota_target_id == LCGRGR_SG);
    out->affiliation = ga_recorded(state, talker, LCGRGR_SG);
    out->supergroup = patch_recorded(state, LCGRGR_SG);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A group voice user that only the soft-erasure RS retry recovered still starts its voice (a soft voice start is kept on
   purpose), but its talker and group are unchecked, so it learns no group affiliation: neither the link control's own
   write nor the trunk state machine's recheck of the voice start it makes on a followed assignment, which judges it as
   a grant and used to record the pair as an accepted grant does. Nor does a soft LCGRGR add or refresh its supergroup in
   the patch table. A hard decode learns both. */
static int
test_soft_voice_user_learns_no_affiliation(void) {
    int rc = 0;
    for (int trunked = 0; trunked < 2; trunked++) {
        for (int m = 0; m < 2; m++) {
            const int mfid = m ? 0x90 : 0x00;
            for (int soft = 0; soft < 2; soft++) {
                soft_voice_user_result r;
                char tag[128];
                rc |= run_voice_user_decode(trunked, mfid, soft, &r);
                const char* where = trunked ? "followed" : "conventional";
                const char* how = soft ? "soft" : "hard";
                DSD_SNPRINTF(tag, sizeof tag, "%s %s voice user MFID %02X starts its voice", where, how, mfid);
                rc |= expect_eq_int(tag, r.voice_started, 1);
                DSD_SNPRINTF(tag, sizeof tag, "%s %s voice user MFID %02X group affiliation", where, how, mfid);
                rc |= expect_eq_int(tag, r.affiliation, soft ? 0 : 1);
                if (mfid == 0x90) {
                    DSD_SNPRINTF(tag, sizeof tag, "%s %s LCGRGR supergroup in the patch table", where, how);
                    rc |= expect_eq_int(tag, r.supergroup, soft ? 0 : 1);
                }
            }
        }
    }
    return rc;
}

/* When the affiliation of @p rid to @p tg was last noted, or -1 for none. */
static long
ga_last_seen(const dsd_state* state, uint32_t rid, uint16_t tg) {
    for (size_t i = 0; i < sizeof(state->p25_ga_rid) / sizeof(state->p25_ga_rid[0]); i++) {
        if (state->p25_ga_rid[i] == rid && state->p25_ga_tg[i] == tg) {
            return (long)state->p25_ga_last_seen[i];
        }
    }
    return -1L;
}

/* A voice user that names no talker of its own (source 0, or a special address) on a followed call whose talker was
   checked inherits that talker for the call, with the talker's verdict. Recovered only by the soft-erasure RS retry, its
   own decode proves nothing, so it does not refresh the talker's affiliation: before, the trunk state machine judged
   the inherited, checked talker and noted the affiliation again. A hard one still does. The call goes on either way.
   On the test decode clock: the checked voice user at 100 s, the next one, with other service options so the voice
   start is judged again, at 101 s. */
static int
test_soft_sourceless_voice_user_refreshes_no_affiliation(void) {
    static const struct {
        int mfid;
        uint32_t source;
    } forms[] = {{0x00, 0U}, {0x90, 0xFFFFFDU}};

    int rc = 0;
    for (size_t f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        for (int soft = 0; soft < 2; soft++) {
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            char tag[128];
            dsd_decode_clock_use_test(UINT64_C(100000000000));
            rc |= expect_eq_int("sourceless fixture", init_retained_p1_call(opts, state, LCGRGR_SG, LCGRGR_SRC), 1);
            uint8_t lcw[72];
            build_group_voice_user_lcw(lcw, forms[f].mfid, 0x00, LCGRGR_SG, LCGRGR_SRC);
            p25_lcw(opts, state, lcw, 0);
            dsd_decode_clock_test_set_ns(UINT64_C(101000000000));
            build_group_voice_user_lcw(lcw, forms[f].mfid, 0x01, LCGRGR_SG, (int)forms[f].source);
            state->p25_p1_lcw_soft = (uint8_t)soft;
            p25_lcw(opts, state, lcw, 0);
            state->p25_p1_lcw_soft = 0U;
            const p25_sm_slot_ctx_t* slot = &p25_sm_get_ctx()->slots[0];
            DSD_SNPRINTF(tag, sizeof tag, "MFID %02X %s source %06X keeps the call", forms[f].mfid,
                         soft ? "soft" : "hard", forms[f].source);
            rc |= expect_eq_int(tag, slot->voice_active && slot->src == LCGRGR_SRC, 1);
            DSD_SNPRINTF(tag, sizeof tag, "MFID %02X %s source %06X affiliation noted at", forms[f].mfid,
                         soft ? "soft" : "hard", forms[f].source);
            rc |= expect_eq_int(tag, (int)ga_last_seen(state, LCGRGR_SRC, LCGRGR_SG), soft ? 100 : 101);
            dsd_state_ext_free_all(state);
            free(state);
            free(opts);
        }
    }
    dsd_decode_clock_use_system();
    return rc;
}

/* The other way round: a soft voice user puts a talker on the followed call that nothing checked, and notes no
   affiliation. A hard voice user that names no talker of its own then inherits that talker with its unchecked
   verdict: its own decode is checked, but it says nothing about who is talking, so it notes no affiliation for the
   inherited talker either. */
static int
test_hard_sourceless_voice_user_notes_no_unchecked_talker(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    const uint32_t talker = LCGRGR_SRC + 1U;
    rc |= expect_eq_int("unchecked talker fixture", init_retained_p1_call(opts, state, LCGRGR_SG, LCGRGR_SRC), 1);
    uint8_t lcw[72];
    build_group_voice_user_lcw(lcw, 0x00, 0x00, LCGRGR_SG, (int)talker);
    state->p25_p1_lcw_soft = 1U;
    p25_lcw(opts, state, lcw, 0);
    state->p25_p1_lcw_soft = 0U;
    const p25_sm_slot_ctx_t* slot = &p25_sm_get_ctx()->slots[0];
    rc |= expect_eq_int("soft voice user is the call's talker", slot->voice_active && slot->src == (int)talker, 1);
    rc |= expect_eq_int("soft voice user notes no affiliation", ga_recorded(state, talker, LCGRGR_SG), 0);

    build_group_voice_user_lcw(lcw, 0x00, 0x01, LCGRGR_SG, 0);
    p25_lcw(opts, state, lcw, 0);
    rc |=
        expect_eq_int("hard sourceless voice user keeps the talker", slot->voice_active && slot->src == (int)talker, 1);
    rc |=
        expect_eq_int("hard sourceless voice user notes no unchecked talker", ga_recorded(state, talker, LCGRGR_SG), 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A hard voice user whose source needs a Source ID Extension (the S bit) names no local radio: the number is another
   system's unit, so it is no affiliation of a local radio, on a conventional channel or a followed call. */
static int
test_nonlocal_voice_user_notes_no_affiliation(void) {
    int rc = 0;
    const uint32_t talker = LCGRGR_SRC + 2U;
    for (int trunked = 0; trunked < 2; trunked++) {
        for (int m = 0; m < 2; m++) {
            const int mfid = m ? 0x90 : 0x00;
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            char tag[128];
            if (trunked) {
                rc |= expect_eq_int("nonlocal fixture", init_retained_p1_call(opts, state, LCGRGR_SG, LCGRGR_SRC), 1);
            } else {
                state->lastsynctype = DSD_SYNC_P25P1_POS;
                p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
            }
            uint8_t lcw[72];
            build_group_voice_user_lcw(lcw, mfid, 0x00, LCGRGR_SG, (int)talker);
            lcw[31] = 1U; /* Source ID Extension required */
            p25_lcw(opts, state, lcw, 0);
            DSD_SNPRINTF(tag, sizeof tag, "%s nonlocal voice user MFID %02X group affiliation",
                         trunked ? "followed" : "conventional", mfid);
            rc |= expect_eq_int(tag, ga_recorded(state, talker, LCGRGR_SG), 0);
            dsd_state_ext_free_all(state);
            free(state);
            free(opts);
        }
    }
    return rc;
}

/* Preservation: KEY=0 on the active patch is a clear classification, so an encrypted LCGRGR keeps the gate open. */
static int
test_lcgrgr_key0_keeps_clear_gate(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    int rc = 0;

    rc |= expect_eq_int("LCGRGR KEY=0 fixture", init_established_clear_call(&opts, &state), 1);
    p25_patch_update(&state, LCGRGR_SG, 1, 1);
    p25_patch_add_wgid(&state, LCGRGR_SG, LCGRGR_SG + 1);
    p25_patch_set_kas(&state, LCGRGR_SG, 0, 0x80, 1);
    build_group_voice_user_lcw(lcw, 0x90, 0x40, LCGRGR_SG, LCGRGR_SRC);
    p25_lcw(&opts, &state, lcw, 0);

    rc |= expect_eq_int("LCGRGR KEY=0 keeps clear state", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    rc |= expect_eq_int("LCGRGR KEY=0 keeps audio gate", state.p25_p2_audio_allowed[0], 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* A TDULC ends the transmission: its LCGRGR starts no voice and marks no crypto, but still records the user. */
static int
test_lcgrgr_from_tdulc_records_without_voice_start(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lcw[72];
    int rc = 0;

    rc |= expect_eq_int("LCGRGR TDULC fixture", init_retained_p1_call(&opts, &state, 0x1234, 0x010203), 1);
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    DSD_SNPRINTF(state.generic_talker_alias[0], sizeof state.generic_talker_alias[0], "%s", "OLD ALIAS");
    build_group_voice_user_lcw(lcw, 0x90, 0x40, LCGRGR_SG, LCGRGR_SRC);
    p25_lcw_from_tdulc(&opts, &state, lcw, 0, NULL, slot0_call_epoch(&state));

    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("LCGRGR TDULC no voice start", sm->slots[0].voice_active, 0);
    rc |= expect_eq_int("LCGRGR TDULC keeps SM target", sm->slots[0].ota_tg, 0x1234);
    rc |= expect_eq_int("LCGRGR TDULC no crypto mark", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    rc |= expect_eq_int("LCGRGR TDULC service options", state.dmr_so, 0x40);
    rc |= expect_eq_int("LCGRGR TDULC talker alias cleared", state.generic_talker_alias[0][0], '\0');
    rc |= expect_eq_int("LCGRGR TDULC group affiliation", ga_recorded(&state, LCGRGR_SRC, LCGRGR_SG), 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Slot 0 holding a call of @p protocol, still open or already ended, on a reset receiver. */
static int
seed_slot0_call(dsd_opts* opts, dsd_state* state, int protocol, uint64_t target, uint64_t source, int ended) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    state->lastsynctype = DSD_SYNC_P25P1_POS;
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
    const dsd_call_observation observation = {
        .protocol = protocol,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
        .observed_m = 1.0,
    };
    if (dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) <= 0) {
        return 0;
    }
    return !ended || dsd_call_state_end(state, 0U, 0.0) > 0;
}

/* Link control names a radio for the P25 Phase 1 call it belongs to, never for another protocol's call that slot 0
   still holds: before, a source extension rewrote an open DMR call's source. (The Harris GPS halves' call binding is
   covered by P25_P1_HARRIS_GPS.) */
static int
test_lcw_identities_go_only_to_the_p25_call(void) {
    static dsd_opts opts;
    static dsd_state st;
    int rc = 0;

    static const struct {
        const char* name;
        unsigned format;
        unsigned mfid;
    } suids[] = {{"source extension", 0x49U, 0x00U}, {"Tait FQ-SUID", 0x01U, 0xD8U}};

    for (size_t i = 0; i < sizeof(suids) / sizeof(suids[0]); i++) {
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "%s: DMR call seeded", suids[i].name);
        rc |= expect_eq_int(tag, seed_slot0_call(&opts, &st, DSD_SYNC_DMR_BS_VOICE_POS, 0x1111U, 111U, 0), 1);
        uint8_t lcw[72];
        DSD_MEMSET(lcw, 0, sizeof lcw);
        set_bits_msb(lcw, 0, 8, suids[i].format);
        set_bits_msb(lcw, 8, 8, suids[i].mfid);
        set_bits_msb(lcw, 16, 20, 0xABCDEU);
        set_bits_msb(lcw, 36, 12, 0x123U);
        set_bits_msb(lcw, 48, 24, 0x456789U);
        p25_lcw(&opts, &st, lcw, 0);
        dsd_call_snapshot call;
        DSD_MEMSET(&call, 0, sizeof call);
        (void)dsd_call_state_get(&st, 0U, &call);
        DSD_SNPRINTF(tag, sizeof tag, "%s: the DMR call keeps its source", suids[i].name);
        rc |= expect_eq_int(tag, (int)call.ota_source_id, 111);
        DSD_SNPRINTF(tag, sizeof tag, "%s: the DMR call stays DMR's", suids[i].name);
        rc |= expect_eq_int(tag, call.protocol, DSD_SYNC_DMR_BS_VOICE_POS);
    }

    dsd_state_ext_free_all(&st);
    return rc;
}

/* A Motorola talker end names its source, not its talkgroup: it takes the talkgroup of the call it ends. From an LDU1
   that is only the open P25 call, since a new transmission's first LDU1 decodes before its own call opens and slot 0
   still holds the previous transmission's ended call. Before, that call's talkgroup went with the end, and the state
   machine recorded it as the ended talkgroup its stale-regrant guard compares later grants with. From a TDULC, which
   ends its call first, the ended call is the one it ends. */
static int
test_talker_end_takes_its_talkgroup_from_the_call_it_ends(void) {
    static dsd_opts opts;
    static dsd_state st;

    static const struct {
        const char* name;
        int tdulc;
        int slot_tg;
    } cases[] = {
        {"LDU1 after an earlier call", 0, 0x0777},
        {"TDULC of the assigned call", 1, 0x1234},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char tag[96];
        dsd_state_ext_free_all(&st);
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&st, 0, sizeof(st));
        opts.trunk_enable = 1;
        opts.trunk_tune_group_calls = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.trunk_hangtime = 2.0F;
        st.p25_cc_freq = 851000000;
        st.trunk_cc_freq = 851000000;
        st.p25_iden_fdma[1].base_freq = 851000000 / 5;
        st.p25_iden_fdma[1].chan_type = 0;
        st.p25_iden_fdma[1].chan_spac = 100;
        st.p25_iden_fdma[1].trust = 2;
        st.p25_iden_fdma[1].populated = 1;
        st.p25_chan_tdma_explicit[1] = 1;
        p25_sm_ctx_t* sm = p25_sm_get_ctx();
        p25_sm_init_ctx(sm, &opts, &st);
        p25_sm_event_t ev = p25_sm_ev_group_grant(0x100A, 851125000, 0x1234, 0x111, 0);
        p25_sm_event(sm, &opts, &st, &ev);
        DSD_SNPRINTF(tag, sizeof tag, "talker end, %s: voice active", cases[i].name);
        rc |= expect_eq_int(
            tag, p25_sm_emit_active_call(&opts, &st, 0, 0x1234, 0, 0x111, 1, 0) != 0 && sm->slots[0].voice_active, 1);
        /* Slot 0 now holds an ended P25 call of the case's talkgroup. */
        const dsd_call_observation ended = {
            .protocol = DSD_SYNC_P25P1_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = (uint64_t)cases[i].slot_tg,
            .policy_target_id = (uint64_t)cases[i].slot_tg,
            .ota_source_id = 0x222U,
        };
        (void)dsd_call_state_observe(&st, &ended, DSD_CALL_BOUNDARY_BEGIN);
        (void)dsd_call_state_end(&st, 0U, 0.0);
        uint8_t lcw[72];
        DSD_MEMSET(lcw, 0, sizeof lcw);
        set_bits_msb(lcw, 0, 8, 0x0FU);
        set_bits_msb(lcw, 8, 8, 0x90U);
        set_bits_msb(lcw, 48, 24, 0x111U);
        if (cases[i].tdulc) {
            p25_lcw_from_tdulc(&opts, &st, lcw, 0, NULL, slot0_call_epoch(&st));
        } else {
            p25_lcw(&opts, &st, lcw, 0);
        }
        DSD_SNPRINTF(tag, sizeof tag, "talker end, %s: the assigned voice ends", cases[i].name);
        rc |= expect_eq_int(tag, sm->slots[0].voice_active, 0);
        DSD_SNPRINTF(tag, sizeof tag, "talker end, %s: the ended talkgroup is the assigned one", cases[i].name);
        rc |= expect_eq_int(tag, sm->slots[0].last_end_tg, 0x1234);
    }
    dsd_state_ext_free_all(&st);
    return rc;
}

/* A Group Voice Channel Update - Explicit (0x44) under Hold, with explicit retune on: the grant is judged patch-aware, as
   the trunk state machine judges every group grant. A Hold on a current member WG of the patch whose supergroup the
   update names follows it; a Hold on a group the patch does not carry does not. */
static int
test_explicit_update_follows_held_patch_member(void) {
    /* Enumerators: constant expressions for the static table below in every C11 compiler (MSVC included). */
    enum { sg = 0x2345, member = 0x0456 };

    /* lockout: the supergroup carries an encryption lockout and the update announces clear service: the state
       machine plans its clear-grant reprobe for a held member as for a held supergroup, so the prefilter leaves the
       update to it (membership only). */
    static const struct {
        const char* tag;
        uint32_t hold;
        int lockout;
        int tunes;
    } cases[] = {
        {"0x44 held patch member follows its supergroup", (uint32_t)member, 0, 1},
        {"0x44 held supergroup follows", (uint32_t)sg, 0, 1},
        {"0x44 hold on a group outside the patch no tune", 0x0789U, 0, 0},
        {"0x44 held member of a locked-out supergroup reaches the reprobe", (uint32_t)member, 1, 1},
        {"0x44 held locked-out supergroup reaches the reprobe", (uint32_t)sg, 1, 1},
    };

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* st = (dsd_state*)calloc(1, sizeof *st);
    if (!opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state_ext_free_all(st);
        DSD_MEMSET(opts, 0, sizeof *opts);
        DSD_MEMSET(st, 0, sizeof *st);
        opts->trunk_enable = 1;
        opts->p25_lcw_retune = 1;
        opts->trunk_tune_group_calls = 1;
        st->p25_cc_freq = 851000000;
        st->p25_iden_fdma[1].base_freq = 851000000 / 5;
        st->p25_iden_fdma[1].chan_type = 0;
        st->p25_iden_fdma[1].chan_spac = 100;
        st->p25_iden_fdma[1].trust = 2;
        st->p25_iden_fdma[1].populated = 1;
        st->p25_chan_tdma_explicit[1] = 1;
        p25_sm_init_ctx(p25_sm_get_ctx(), opts, st);
        p25_patch_update(st, sg, 1, 1);
        p25_patch_add_wgid(st, sg, member);
        if (cases[i].lockout && dsd_enc_lockout_note(st, (uint32_t)sg, 1, 0x84, 0x1234) != 1) {
            DSD_FPRINTF(stderr, "FAIL: %s: lockout not armed\n", cases[i].tag);
            rc = 1;
        }
        st->tg_hold = cases[i].hold;

        uint8_t lcw[72];
        DSD_MEMSET(lcw, 0, sizeof lcw);
        set_bits_msb(lcw, 0, 8, 0x44);
        set_bits_msb(lcw, 24, 16, (unsigned)sg);
        set_bits_msb(lcw, 40, 16, 0x100AU);
        g_tunes = 0;
        p25_lcw(opts, st, lcw, 0);
        rc |= expect_eq_int(cases[i].tag, g_tunes, cases[i].tunes);
    }
    dsd_state_ext_free_all(st);
    free(opts);
    free(st);
    return rc;
}

/* Issue #1036: the voice users that may mark a conventional call's source as a checked literal 0. */
enum {
    ZERO_TG = 1001,
    ZERO_UNIT = 2002,
    ZERO_RADIO = 4321,
};

typedef struct {
    dsd_opts* opts;
    dsd_state* st;
} zero_fixture;

/* A conventional P25 Phase 1 receiver (trunking off), no call yet. */
static zero_fixture
zero_fixture_open(int trunked) {
    zero_fixture f = {(dsd_opts*)calloc(1, sizeof(dsd_opts)), (dsd_state*)calloc(1, sizeof(dsd_state))};
    Event_History_I* history = (Event_History_I*)calloc(2U, sizeof(Event_History_I));
    if (!f.opts || !f.st || !history) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        exit(2);
    }
    f.st->event_history_s = history;
    init_event_history(&history[0], 0, DSD_EVENT_HISTORY_LEN);
    init_event_history(&history[1], 0, DSD_EVENT_HISTORY_LEN);
    f.st->synctype = DSD_SYNC_P25P1_POS;
    f.st->lastsynctype = DSD_SYNC_P25P1_POS;
    if (trunked) {
        if (!init_retained_p1_call(f.opts, f.st, ZERO_TG, ZERO_RADIO)) {
            DSD_FPRINTF(stderr, "trunked fixture failed\n");
            exit(2);
        }
        f.st->event_history_s = history;
    } else {
        p25_sm_init_ctx(p25_sm_get_ctx(), f.opts, f.st);
    }
    return f;
}

static void
zero_fixture_close(zero_fixture* f) {
    dsd_state_ext_free_all(f->st);
    free(f->st->event_history_s);
    free(f->st);
    free(f->opts);
}

/* A $00 voice user's service options (octet 2) for send_zero_lc(); 0 (clear, no emergency, priority 0) by default. */
static uint8_t g_zero_lc_svcopt;

/* A link control as LDU1 dispatches it: @p format (PF, SF, LCO), @p mfid, the target (group octets 4-5 for $00 and
 * $40, unit octets 3-5 for $03, $43, $4A; octets 6-8 for $46), the S bit of $00, and the source octets 6-8 (the SUID's
 * unit for $49, whose WACN and System ID are fixed). @p soft marks a soft-erasure RS recovery; @p irrecoverable is the
 * caller's uncorrectable verdict. A $00 carries g_zero_lc_svcopt as its service options. */
static void
send_zero_lc(zero_fixture* f, uint8_t format, uint8_t mfid, uint32_t target, uint32_t source, int s_bit, int soft,
             int irrecoverable) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits_msb(lcw, 0, 8, format);
    set_bits_msb(lcw, 8, 8, mfid);
    switch (format & 0x3FU) {
        case 0x00:
            set_bits_msb(lcw, 16, 8, g_zero_lc_svcopt);
            set_bits_msb(lcw, 31, 1, (unsigned)s_bit);
            set_bits_msb(lcw, 32, 16, target);
            break;
        case 0x06: set_bits_msb(lcw, 48, 24, target); break;
        case 0x09:
            set_bits_msb(lcw, 16, 20, 0xBEE00U);
            set_bits_msb(lcw, 36, 12, 0x123U);
            break;
        default: set_bits_msb(lcw, 24, 24, target); break;
    }
    if ((format & 0x3FU) != 0x06) {
        set_bits_msb(lcw, 48, 24, source);
    }
    f->st->p25_p1_lcw_soft = (uint8_t)(soft != 0);
    p25_lcw(f->opts, f->st, lcw, (uint8_t)irrecoverable);
    f->st->p25_p1_lcw_soft = 0U;
}

static dsd_call_snapshot
zero_call(const zero_fixture* f) {
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    (void)dsd_call_state_get(f->st, 0U, &call);
    return call;
}

/* Only $00 with S=0 and $03, explicit MFID $00, hard-decoded, a nonzero target and the source field 0, published by
 * the conventional state machine, mark the call. Every other voice user, protected or vendor form, soft recovery,
 * TDULC or trunked voice start leaves it unmarked. */
static int
test_checked_zero_source_eligibility(void) {
    static const struct {
        const char* tag;
        uint8_t format, mfid;
        uint32_t target;
        int s_bit, soft, irrecoverable, marks;
    } cases[] = {
        {"$00 S=0 hard", 0x00, 0x00, ZERO_TG, 0, 0, 0, 1},
        {"$03 hard", 0x03, 0x00, ZERO_UNIT, 0, 0, 0, 1},
        {"$00 soft RS", 0x00, 0x00, ZERO_TG, 0, 1, 0, 0},
        {"$03 soft RS", 0x03, 0x00, ZERO_UNIT, 0, 1, 0, 0},
        {"$00 uncorrectable", 0x00, 0x00, ZERO_TG, 0, 0, 1, 0},
        {"$00 S=1", 0x00, 0x00, ZERO_TG, 1, 0, 0, 0},
        {"$00 MFID $01", 0x00, 0x01, ZERO_TG, 0, 0, 0, 0},
        {"$03 MFID $01", 0x03, 0x01, ZERO_UNIT, 0, 0, 0, 0},
        {"MFID90 LCGRGR", 0x00, 0x90, ZERO_TG, 0, 0, 0, 0},
        {"$40 implicit MFID", 0x40, 0x00, ZERO_TG, 0, 0, 0, 0},
        {"$43 implicit MFID", 0x43, 0x00, ZERO_UNIT, 0, 0, 0, 0},
        {"$46 telephone", 0x46, 0x00, ZERO_UNIT, 0, 0, 0, 0},
        {"$49 source extension", 0x49, 0x00, 0U, 0, 0, 0, 0},
        {"$4A extended", 0x4A, 0x00, ZERO_UNIT, 0, 0, 0, 0},
        {"$4A extended, target 0", 0x4A, 0x00, 0U, 0, 0, 0, 0},
        {"$00 target 0", 0x00, 0x00, 0U, 0, 0, 0, 0},
        {"$03 target 0", 0x03, 0x00, 0U, 0, 0, 0, 0},
        {"$00 protected", 0x80, 0x00, ZERO_TG, 0, 0, 0, 0},
        {"$03 protected", 0x83, 0x00, ZERO_UNIT, 0, 0, 0, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        zero_fixture f = zero_fixture_open(0);
        send_zero_lc(&f, cases[i].format, cases[i].mfid, cases[i].target, 0U, cases[i].s_bit, cases[i].soft,
                     cases[i].irrecoverable);
        const dsd_call_snapshot call = zero_call(&f);
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "checked zero: %s", cases[i].tag);
        rc |= expect_eq_int(tag, call.source_zero_checked, cases[i].marks);
        if (cases[i].marks) {
            DSD_SNPRINTF(tag, sizeof tag, "checked zero: %s publishes the call", cases[i].tag);
            rc |= expect_eq_int(tag,
                                call.phase == DSD_CALL_PHASE_ACTIVE && call.ota_source_id == 0U
                                    && call.ota_target_id == cases[i].target,
                                1);
        }
        zero_fixture_close(&f);
    }

    /* A TDULC's voice user starts nothing, so it marks nothing. */
    {
        zero_fixture f = zero_fixture_open(0);
        uint8_t lcw[72];
        DSD_MEMSET(lcw, 0, sizeof lcw);
        set_bits_msb(lcw, 32, 16, ZERO_TG);
        p25_lcw_from_tdulc(f.opts, f.st, lcw, 0, NULL, 0U);
        rc |= expect_eq_int("checked zero: TDULC", zero_call(&f).source_zero_checked, 0);
        zero_fixture_close(&f);
    }

    /* Trunked: a source 0 is the roaming form; it never marks. After a fresh grant to the same target and kind the
     * voice start keeps the grant's talker. After the granted transmission ended (and, for $03, with another target and
     * kind than the grant's), no talker is inherited: the call starts with no source, still unmarked. */
    for (int fresh = 0; fresh <= 1; fresh++) {
        for (int private_call = 0; private_call <= 1; private_call++) {
            const uint64_t t0 = UINT64_C(1000000000000);
            dsd_decode_clock_use_test(t0);
            zero_fixture f = zero_fixture_open(1);
            const uint32_t target = private_call ? ZERO_UNIT : ZERO_TG;
            if (fresh) {
                dsd_decode_clock_test_set_ns(t0 + UINT64_C(1000000000));
                p25_sm_event_t grant = private_call
                                           ? p25_sm_ev_indiv_grant(0x100A, 851125000, (int)target, ZERO_RADIO, 0)
                                           : p25_sm_ev_group_grant(0x100A, 851125000, (int)target, ZERO_RADIO, 0);
                p25_sm_event(p25_sm_get_ctx(), f.opts, f.st, &grant);
                dsd_decode_clock_test_set_ns(t0 + UINT64_C(1500000000));
            }
            send_zero_lc(&f, private_call ? 0x03 : 0x00, 0x00, target, 0U, 0, 0, 0);
            const dsd_call_snapshot call = zero_call(&f);
            char tag[96];
            DSD_SNPRINTF(tag, sizeof tag, "checked zero: trunked %s, %s grant", private_call ? "$03" : "$00",
                         fresh ? "fresh" : "stale");
            rc |= expect_eq_int(
                tag,
                call.phase == DSD_CALL_PHASE_ACTIVE && call.ota_target_id == target
                    && call.kind == (private_call ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE)
                    && call.ota_source_id == (fresh ? (uint32_t)ZERO_RADIO : 0U) && call.source_zero_checked == 0U,
                1);
            zero_fixture_close(&f);
            dsd_decode_clock_use_system();
        }
    }

    /* A conventional state machine fed a Phase 2 voice start with the mark (no producer sends one) marks nothing. */
    {
        zero_fixture f = zero_fixture_open(0);
        f.st->synctype = DSD_SYNC_P25P2_POS;
        f.st->lastsynctype = DSD_SYNC_P25P2_POS;
        p25_sm_event_t ev = p25_sm_ev_active_call(0, ZERO_TG, 0, 0, 1, 0);
        ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
        ev.source_zero_checked = 1U;
        rc |=
            expect_eq_int("checked zero: Phase 2 voice start accepted", p25_sm_emit_voice_start(f.opts, f.st, &ev), 1);
        const dsd_call_snapshot call = zero_call(&f);
        rc |= expect_eq_int("checked zero: Phase 2 never marks",
                            DSD_SYNC_IS_P25P2(call.protocol) && call.source_zero_checked == 0U, 1);
        zero_fixture_close(&f);
    }
    return rc;
}

/* Issue #1036: once marked, the checked 0 belongs to the call as a known radio would. A soft or sourceless voice user
 * continues it and keeps the mark; a radio named on it, hard or soft, is another talker (a new epoch, unmarked); a
 * checked 0 after a radio is another talker too; a Phase 2 voice start after a phase change is another call. */
static int
test_checked_zero_source_lifetime(void) {
    int rc = 0;
    zero_fixture f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 0, 0, 0);
    dsd_call_snapshot call = zero_call(&f);
    const uint64_t marked = call.epoch;
    rc |= expect_eq_int("lifetime: marked", call.source_zero_checked, 1);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 0, 1, 0);
    call = zero_call(&f);
    rc |= expect_eq_int("lifetime: soft continuation keeps it", call.epoch == marked && call.source_zero_checked, 1);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 1, 0, 0);
    call = zero_call(&f);
    rc |= expect_eq_int("lifetime: S=1 continuation keeps it", call.epoch == marked && call.source_zero_checked, 1);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, ZERO_RADIO, 0, 1, 0);
    call = zero_call(&f);
    rc |= expect_eq_int("lifetime: a soft radio is another talker",
                        call.epoch != marked && call.ota_source_id == ZERO_RADIO && !call.source_zero_checked, 1);
    const uint64_t radio = call.epoch;
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 0, 0, 0);
    call = zero_call(&f);
    rc |= expect_eq_int("lifetime: a checked 0 after a radio is another talker",
                        call.epoch != radio && call.ota_source_id == 0U && call.source_zero_checked, 1);
    const uint64_t marked_again = call.epoch;
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, ZERO_RADIO, 0, 0, 0);
    call = zero_call(&f);
    rc |= expect_eq_int("lifetime: a hard radio is another talker",
                        call.epoch != marked_again && call.ota_source_id == ZERO_RADIO && !call.source_zero_checked, 1);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 0, 0, 0);
    rc |= expect_eq_int("lifetime: marked a third time", zero_call(&f).source_zero_checked, 1);
    const uint64_t before_end = zero_call(&f).epoch;
    p25_sm_emit_tdu(f.opts, f.st);
    call = zero_call(&f);
    rc |= expect_eq_int("lifetime: the end keeps it",
                        call.epoch == before_end && call.phase == DSD_CALL_PHASE_ENDED && call.source_zero_checked, 1);

    /* A phase change: the Phase 2 voice start of the same talkgroup is another call, which carries no mark. */
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 0, 0, 0);
    const uint64_t p1 = zero_call(&f).epoch;
    f.st->synctype = DSD_SYNC_P25P2_POS;
    f.st->lastsynctype = DSD_SYNC_P25P2_POS;
    rc |= expect_eq_int("lifetime: Phase 2 voice start", p25_sm_emit_ptt_call(f.opts, f.st, 0, ZERO_TG, 0, 0, 1, 0), 1);
    call = zero_call(&f);
    rc |= expect_eq_int("lifetime: a phase change drops it",
                        call.epoch != p1 && DSD_SYNC_IS_P25P2(call.protocol) && !call.source_zero_checked, 1);
    zero_fixture_close(&f);
    return rc;
}

/* Issue #1062: a Source ID Extension ($49) no voice user asked for (here no LDU1 place: it can answer no request) names
 * nobody on the call, whatever unit it names: the call's own radio, a radio after a checked 0 (issue #1036), or radio
 * B on radio A's call. It opens no epoch, marks no crypto inherited and keeps the call's source, service options and
 * received crypto. */
static int
test_unrequested_source_extension_leaves_the_call(void) {
    enum { SUID_SAME = 0, SUID_AFTER_ZERO, SUID_OTHER_RADIO };

    static const char* const names[] = {"suid same radio", "suid after a checked 0", "suid radio A to radio B"};
    static const uint32_t first_source[] = {ZERO_RADIO, 0U, ZERO_UNIT};
    int rc = 0;
    for (int mode = SUID_SAME; mode <= SUID_OTHER_RADIO; mode++) {
        char tag[160];
        zero_fixture f = zero_fixture_open(0);
        g_zero_lc_svcopt = 0x85U; // emergency, clear, priority 5
        send_zero_lc(&f, 0x00, 0x00, ZERO_TG, first_source[mode], mode == SUID_SAME, 0, 0);
        g_zero_lc_svcopt = 0U;
        /* The clear service options make one encrypted tuple a conflict, held back until a second matching tuple
         * corroborates it: after the second, the call has received its ALG ID and key id. */
        for (int repeat = 0; repeat < 2; repeat++) {
            (void)p25_crypto_resolve(f.opts, f.st, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1234, UINT64_C(0x0102030405060708),
                                     ZERO_TG);
        }
        dsd_call_snapshot call = zero_call(&f);
        const uint64_t first = call.epoch;
        DSD_SNPRINTF(tag, sizeof tag, "%s: the first call", names[mode]);
        rc |= expect_eq_int(tag,
                            call.ota_source_id == first_source[mode]
                                && call.source_zero_checked == (uint8_t)(mode == SUID_AFTER_ZERO) && call.algid == 0x84
                                && call.kid == 0x1234,
                            1);
        send_zero_lc(&f, 0x49, 0x00, 0U, ZERO_RADIO, 0, 0, 0);
        call = zero_call(&f);
        DSD_SNPRINTF(tag, sizeof tag, "%s: same call, same talker", names[mode]);
        rc |= expect_eq_int(tag, call.epoch == first && call.ota_source_id == first_source[mode], 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: crypto not inherited", names[mode]);
        rc |= expect_eq_int(tag, p25_crypto_live_is_inherited(f.st, 0), 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: keeps its service options", names[mode]);
        rc |= expect_eq_int(tag,
                            call.has_service_metadata == 1U && call.service_options == 0x85U && call.emergency == 1U
                                && call.priority == 5U,
                            1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: keeps its received crypto", names[mode]);
        rc |= expect_eq_int(tag,
                            call.algid == 0x84 && call.kid == 0x1234
                                && call.crypto_received == (DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID),
                            1);
        zero_fixture_close(&f);
    }
    return rc;
}

/* The conventional activity reports the trunk scan's hold reads (dsd_trunk_scan_hook_p25_conventional_activity()), each
 * judged as the engine judges it: the call's policy decision, restricted by the exact `0` row when the report carries
 * the checked-zero mark. */
typedef struct {
    int count;
    uint32_t source;
    int marked;
    int tune_allowed;
} zero_activity_report;

static zero_activity_report g_zero_reports[4];
static int g_zero_report_count;

static void
observe_zero_activity(const dsd_opts* opts, const dsd_state* state, int protocol, int slot, uint32_t target,
                      uint32_t source, int is_private, int encrypted, int data_call, int source_zero_checked) {
    (void)protocol;
    (void)slot;
    dsd_tg_policy_decision decision;
    const int rc =
        is_private ? dsd_tg_policy_evaluate_private_call(opts, state, source, target, encrypted, data_call, &decision)
                   : dsd_tg_policy_evaluate_group_call(opts, state, target, source, encrypted, data_call, &decision);
    if (rc == 0 && source_zero_checked && source == 0U) {
        (void)dsd_tg_policy_apply_checked_zero_source(state, &decision);
    }
    if (g_zero_report_count < (int)(sizeof g_zero_reports / sizeof g_zero_reports[0])) {
        zero_activity_report* r = &g_zero_reports[g_zero_report_count];
        r->source = source;
        r->marked = source_zero_checked != 0;
        r->tune_allowed = rc == 0 && decision.tune_allowed;
    }
    g_zero_report_count++;
}

/* Issue #1036: the trunk scan's conventional hold sees the mark on the very report the first eligible link control
 * makes, so a call under an exact `0,B` row never earns a hold; the same link control decoded only by a soft-erasure
 * retry, or with S=1, reports an unknown source, which the row does not touch. Through the real LCW dispatch. */
static int
test_checked_zero_source_scan_report(void) {
    static const struct {
        const char* tag;
        uint8_t format;
        uint32_t target;
        int s_bit, soft, marked;
    } cases[] = {
        {"$00 hard", 0x00, ZERO_TG, 0, 0, 1},
        {"$03 hard", 0x03, ZERO_UNIT, 0, 0, 1},
        {"$00 soft RS", 0x00, ZERO_TG, 0, 1, 0},
        {"$00 S=1", 0x00, ZERO_TG, 1, 0, 0},
    };

    int rc = 0;
    dsd_trunk_scan_hooks_set(&(dsd_trunk_scan_hooks){.p25_conventional_activity = observe_zero_activity});
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        zero_fixture f = zero_fixture_open(0);
        f.opts->trunk_tune_group_calls = f.opts->trunk_tune_private_calls = 1;
        rc |= expect_eq_int("scan report: zero row list",
                            dsd_test_install_radio_csv(f.st, "id,name,mode\n0,Zero,B\n42,Control,B\n"), 0);
        g_zero_report_count = 0;
        DSD_MEMSET(g_zero_reports, 0, sizeof g_zero_reports);
        send_zero_lc(&f, cases[i].format, 0x00, cases[i].target, 0U, cases[i].s_bit, cases[i].soft, 0);
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "scan report: %s reported", cases[i].tag);
        rc |= expect_eq_int(tag, g_zero_report_count >= 1, 1);
        DSD_SNPRINTF(tag, sizeof tag, "scan report: %s first report's source", cases[i].tag);
        rc |= expect_eq_int(tag, (int)g_zero_reports[0].source, 0);
        DSD_SNPRINTF(tag, sizeof tag, "scan report: %s first report marked", cases[i].tag);
        rc |= expect_eq_int(tag, g_zero_reports[0].marked, cases[i].marked);
        DSD_SNPRINTF(tag, sizeof tag, "scan report: %s first report holds", cases[i].tag);
        rc |= expect_eq_int(tag, g_zero_reports[0].tune_allowed, !cases[i].marked);
        zero_fixture_close(&f);
    }
    dsd_trunk_scan_hooks_set(NULL);
    return rc;
}

/* Issue #1041: on a conventional call (trunking off) a special address in a voice user's source field ($FFFFFC FNE,
 * $FFFFFD System Default, $FFFFFE Registration Default, $FFFFFF all units) names no radio. A call it opens has no
 * source, is not a checked 0, and no radio row covering those numbers names it. Inside a radio's call it neither
 * splits the call nor replaces the radio, and it takes the radio's checked verdict away (no alias learned after). */
static int
test_conventional_special_source_is_no_radio(void) {
    int rc = 0;
    for (uint32_t special = 0xFFFFFCU; special <= 0xFFFFFFU; special++) {
        zero_fixture f = zero_fixture_open(0);
        send_zero_lc(&f, 0x00, 0x00, ZERO_TG, special, 0, 0, 0);
        dsd_call_snapshot call = zero_call(&f);
        rc |= expect_eq_int("special source opens a call", call.phase == DSD_CALL_PHASE_ACTIVE, 1);
        rc |= expect_eq_int("special source is no source", (int)call.ota_source_id, 0);
        rc |= expect_eq_int("special source is no checked 0", call.source_zero_checked, 0);
        send_zero_lc(&f, 0x03, 0x00, ZERO_UNIT, special, 0, 0, 0);
        call = zero_call(&f);
        rc |= expect_eq_int("private special source is no source", (int)call.ota_source_id, 0);
        zero_fixture_close(&f);
    }

    /* A radio's call, then a frame naming $FFFFFF: one call, the radio kept, its verdict gone. */
    zero_fixture f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, ZERO_RADIO, 0, 0, 0);
    dsd_call_snapshot before = zero_call(&f);
    rc |= expect_eq_int("radio call learnable", dsd_call_state_source_learnable(f.st, &before), 1);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFFU, 0, 0, 0);
    dsd_call_snapshot after = zero_call(&f);
    rc |= expect_eq_int("special frame keeps the radio's call", after.epoch == before.epoch, 1);
    rc |= expect_eq_int("special frame keeps the radio", (int)after.ota_source_id, ZERO_RADIO);
    rc |= expect_eq_int("special frame withdraws the verdict", dsd_call_state_source_learnable(f.st, &after), 0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFFU, 0, 0, 0);
    rc |= expect_eq_int("repeated special frames keep one call", zero_call(&f).epoch == before.epoch, 1);
    zero_fixture_close(&f);

    /* A call opened by a special address, then a radio: the radio enriches it in place. */
    f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFCU, 0, 0, 0);
    before = zero_call(&f);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFDU, 0, 0, 0);
    rc |= expect_eq_int("two special addresses are one call", zero_call(&f).epoch == before.epoch, 1);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, ZERO_RADIO, 0, 0, 0);
    after = zero_call(&f);
    rc |= expect_eq_int("radio enriches a special-address call", after.epoch == before.epoch, 1);
    rc |= expect_eq_int("radio named after a special address", (int)after.ota_source_id, ZERO_RADIO);
    zero_fixture_close(&f);

    /* A checked 0 (issue #1036), then a special address: the call stays the checked 0's. */
    f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 0, 0, 0);
    before = zero_call(&f);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFDU, 0, 0, 0);
    after = zero_call(&f);
    rc |= expect_eq_int("special after checked 0 keeps the call", after.epoch == before.epoch, 1);
    rc |= expect_eq_int("special after checked 0 keeps the mark", after.source_zero_checked, 1);
    zero_fixture_close(&f);

    /* $FFFFFB is the last assignable unit: a radio. */
    f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFBU, 0, 0, 0);
    rc |= expect_eq_int("last assignable unit is a source", (int)zero_call(&f).ota_source_id, 0xFFFFFB);
    zero_fixture_close(&f);
    return rc;
}

/* Issue #1041: a radio list row covering the special addresses judges nothing: the call they open plays. */
static int
test_conventional_special_source_escapes_radio_rows(void) {
    int rc = 0;
    zero_fixture f = zero_fixture_open(0);
    rc |= expect_eq_int("radio list installed",
                        dsd_test_install_radio_csv(f.st, "id,name,mode\n0,Zero,B\n16777212-16777215,Network,B\n"), 0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFDU, 0, 0, 0);
    int muted = -1;
    rc |= expect_eq_int("group gate evaluated", dsd_audio_group_gate_mono(f.opts, f.st, ZERO_TG, 0, &muted), 0);
    rc |= expect_eq_int("special-address call not muted by radio rows", muted, 0);
    zero_fixture_close(&f);
    return rc;
}

/* Issue #1041: a Tait Subscriber FQ-SUID naming a special address as its unit names no radio: the call keeps its
 * talker for display, and loses that talker's checked verdict, as a voice user naming one does. */
static int
test_fq_suid_special_unit_withdraws(void) {
    int rc = 0;
    zero_fixture f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, ZERO_RADIO, 0, 0, 0);
    dsd_call_snapshot before = zero_call(&f);
    rc |= expect_eq_int("radio call learnable", dsd_call_state_source_learnable(f.st, &before), 1);
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits_msb(lcw, 0, 8, 0x01);
    set_bits_msb(lcw, 8, 8, 0xD8);
    set_bits_msb(lcw, 16, 20, 0xBEE00U);
    set_bits_msb(lcw, 36, 12, 0x123U);
    set_bits_msb(lcw, 48, 24, 0xFFFFFDU);
    p25_lcw(f.opts, f.st, lcw, 0);
    dsd_call_snapshot after = zero_call(&f);
    rc |= expect_eq_int("special FQ-SUID keeps the call", after.epoch == before.epoch, 1);
    rc |= expect_eq_int("special FQ-SUID keeps the talker", (int)after.ota_source_id, ZERO_RADIO);
    rc |= expect_eq_int("special FQ-SUID withdraws the verdict", dsd_call_state_source_learnable(f.st, &after), 0);
    zero_fixture_close(&f);

    /* The same Tait FQ-SUID carried by the TDULC that ended the call withdraws the verdict the ended call keeps. */
    f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, ZERO_RADIO, 0, 0, 0);
    rc |= expect_eq_int("radio call ends", dsd_call_state_end(f.st, 0U, dsd_decode_now_mono_s()) > 0, 1);
    dsd_call_snapshot ended = zero_call(&f);
    rc |= expect_eq_int("ended radio call learnable", dsd_call_state_source_learnable(f.st, &ended), 1);
    p25_lcw_from_tdulc(f.opts, f.st, lcw, 0, NULL, ended.epoch);
    ended = zero_call(&f);
    rc |= expect_eq_int("TDULC special FQ-SUID keeps the talker", (int)ended.ota_source_id, ZERO_RADIO);
    rc |=
        expect_eq_int("TDULC special FQ-SUID withdraws the verdict", dsd_call_state_source_learnable(f.st, &ended), 0);
    zero_fixture_close(&f);
    return rc;
}

/* Issue #1041: a link control as LDU1 dispatches it, hard-decoded: $03 (Unit to Unit Voice Channel User) from @p source
 * to @p target, or $46 (Telephone Interconnect Voice Channel User) naming @p target. */
static void
send_private_lc(dsd_opts* opts, dsd_state* state, int telephone, uint32_t target, uint32_t source) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    if (telephone) {
        set_bits_msb(lcw, 0, 8, 0x46);
        set_bits_msb(lcw, 32, 16, 125U);
        set_bits_msb(lcw, 48, 24, target);
    } else {
        set_bits_msb(lcw, 0, 8, 0x03);
        set_bits_msb(lcw, 24, 24, target);
        set_bits_msb(lcw, 48, 24, source);
    }
    p25_lcw(opts, state, lcw, 0);
}

static dsd_call_snapshot
slot0_call(const dsd_state* state) {
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    (void)dsd_call_state_get(state, 0U, &call);
    return call;
}

enum { TEL_UNIT = 0x034567, TEL_RADIO = 0x010203 };

/* A followed private call from TEL_RADIO to TEL_UNIT on a trunked Phase 1 voice channel, its voice user decoded. */
static int
init_followed_private_call(dsd_opts* opts, dsd_state* state) {
    if (!init_retained_p1_call(opts, state, 0x1234, TEL_RADIO)) {
        return 0;
    }
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x100A, 851125000, TEL_UNIT, TEL_RADIO, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(sm, opts, state, &ev);
    send_private_lc(opts, state, 0, TEL_UNIT, TEL_RADIO);
    const dsd_call_snapshot call = slot0_call(state);
    return sm->state == P25_SM_TUNED && sm->slots[0].src == TEL_RADIO && call.phase == DSD_CALL_PHASE_ACTIVE
           && call.ota_source_id == TEL_RADIO && call.ota_target_id == TEL_UNIT;
}

/* Issue #1041: a telephone interconnect call ($06) has no source and is another call than a radio's private call to the
 * same address, on a trunked voice channel: entering it from the radio's active call starts a new call with no source;
 * its repeats continue it; the radio's voice user after it starts another call again. */
static int
test_trunked_telephone_call_is_not_the_radios(void) {
    dsd_opts* const opts_p = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* const state_p = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts_p || !state_p) {
        free(opts_p);
        free(state_p);
        return 1;
    }
    int rc = 0;
    rc |= expect_eq_int("trunked telephone fixture", init_followed_private_call(opts_p, state_p), 1);
    const uint64_t radio_epoch = slot0_call(state_p).epoch;

    send_private_lc(opts_p, state_p, 1, TEL_UNIT, 0U);
    dsd_call_snapshot call = slot0_call(state_p);
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    rc |= expect_eq_int("telephone after radio is another call", call.epoch != radio_epoch, 1);
    rc |= expect_eq_int("telephone call has no source", (int)call.ota_source_id, 0);
    rc |= expect_eq_int("telephone call marked", call.source_absent, 1);
    rc |= expect_eq_int("telephone slot has no source", sm->slots[0].src, 0);
    rc |= expect_eq_int("telephone slot has no checked talker", (int)sm->slots[0].checked_src, 0);
    rc |= expect_eq_int("telephone is exactly the next call", call.epoch == radio_epoch + 1U, 1);
    rc |= expect_eq_int("telephone stays tuned", sm->state, P25_SM_TUNED);
    const uint64_t telephone_epoch = call.epoch;

    send_private_lc(opts_p, state_p, 1, TEL_UNIT, 0U);
    rc |= expect_eq_int("repeated telephone LC keeps the call", slot0_call(state_p).epoch == telephone_epoch, 1);

    send_private_lc(opts_p, state_p, 0, TEL_UNIT, TEL_RADIO);
    call = slot0_call(state_p);
    rc |= expect_eq_int("radio after telephone is another call", call.epoch != telephone_epoch, 1);
    rc |= expect_eq_int("radio after telephone named", (int)call.ota_source_id, TEL_RADIO);
    rc |= expect_eq_int("radio call not marked", call.source_absent, 0);
    dsd_state_ext_free_all(state_p);
    free(state_p);
    free(opts_p);
    return rc;
}

/* Issue #1041 (control: main's accepted END already drops the talker, and the post-END guard holds back a repeat naming
 * the ended call): after the radio's call ended, a repeat of its grant in hangtime, then the telephone voice user; the
 * telephone call does not inherit the radio. */
static int
test_trunked_telephone_does_not_inherit_after_end(void) {
    dsd_opts* const opts_p = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* const state_p = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts_p || !state_p) {
        free(opts_p);
        free(state_p);
        return 1;
    }
    int rc = 0;
    rc |= expect_eq_int("telephone hangtime fixture", init_followed_private_call(opts_p, state_p), 1);
    rc |= expect_eq_int("radio call ends",
                        p25_sm_emit_end_call_at(opts_p, state_p, 0, TEL_UNIT, TEL_RADIO, dsd_decode_now_mono_s()) != 0,
                        1);
    p25_sm_event_t ev = p25_sm_ev_indiv_grant_update(0x100A, 851125000, TEL_UNIT, TEL_RADIO, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(p25_sm_get_ctx(), opts_p, state_p, &ev);
    send_private_lc(opts_p, state_p, 1, TEL_UNIT, 0U);
    const dsd_call_snapshot call = slot0_call(state_p);
    rc |= expect_eq_int("hangtime telephone call active", call.phase == DSD_CALL_PHASE_ACTIVE, 1);
    rc |= expect_eq_int("hangtime telephone call has no source", (int)call.ota_source_id, 0);
    rc |= expect_eq_int("hangtime telephone slot has no source", p25_sm_get_ctx()->slots[0].src, 0);
    dsd_state_ext_free_all(state_p);
    free(state_p);
    free(opts_p);
    return rc;
}

/* Issue #1041: the same on a conventional channel (trunking off), where no grant names anything: the telephone call
 * after a radio's (its terminator missed) is another call with no source, and the radio after it another again. */
static int
test_conventional_telephone_call_is_not_the_radios(void) {
    int rc = 0;
    zero_fixture f = zero_fixture_open(0);
    send_private_lc(f.opts, f.st, 0, TEL_UNIT, TEL_RADIO);
    const uint64_t radio_epoch = zero_call(&f).epoch;
    send_private_lc(f.opts, f.st, 1, TEL_UNIT, 0U);
    dsd_call_snapshot call = zero_call(&f);
    rc |= expect_eq_int("conventional telephone after radio is another call", call.epoch != radio_epoch, 1);
    rc |= expect_eq_int("conventional telephone call has no source", (int)call.ota_source_id, 0);
    const uint64_t telephone_epoch = call.epoch;
    send_private_lc(f.opts, f.st, 1, TEL_UNIT, 0U);
    rc |= expect_eq_int("conventional telephone repeat keeps the call", zero_call(&f).epoch == telephone_epoch, 1);
    send_private_lc(f.opts, f.st, 0, TEL_UNIT, TEL_RADIO);
    call = zero_call(&f);
    rc |= expect_eq_int("conventional radio after telephone is another call", call.epoch != telephone_epoch, 1);
    rc |= expect_eq_int("conventional radio after telephone named", (int)call.ota_source_id, TEL_RADIO);
    zero_fixture_close(&f);
    return rc;
}

/* A link control as LDU1 dispatches it: $46 naming @p target with service options @p svc. */
static void
send_telephone_lc_svc(dsd_opts* opts, dsd_state* state, uint32_t target, uint8_t svc) {
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    set_bits_msb(lcw, 0, 8, 0x46);
    set_bits_msb(lcw, 16, 8, svc);
    set_bits_msb(lcw, 32, 16, 125U);
    set_bits_msb(lcw, 48, 24, target);
    p25_lcw(opts, state, lcw, 0);
}

/* Issue #1041: the telephone mark of a followed call survives a fade: after the canonical call ended on a loss of sync
 * and came back without it (the ESS reopening it from the assignment's target alone), the next $06 puts it back in the
 * same call, and a radio's voice user after it is another call. */
static int
test_trunked_telephone_mark_returns_after_fade(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    int rc = 0;
    rc |= expect_eq_int("fade telephone fixture", init_followed_private_call(opts, state), 1);
    send_private_lc(opts, state, 1, TEL_UNIT, 0U);
    rc |= expect_eq_int("fade telephone marked", slot0_call(state).source_absent, 1);
    const double ended_m = dsd_decode_now_mono_s();
    rc |=
        expect_eq_int("fade ends the call", dsd_call_state_end_ex(state, 0U, ended_m, DSD_CALL_END_SYNC_LOSS) == 1, 1);
    const dsd_call_observation reopen = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_PRIVATE_VOICE,
        .ota_target_id = TEL_UNIT,
        .policy_target_id = TEL_UNIT,
        .observed_m = ended_m + 30.0,
    };
    rc |=
        expect_eq_int("ESS reopens the call", dsd_call_state_observe(state, &reopen, DSD_CALL_BOUNDARY_BEGIN) == 1, 1);
    const dsd_call_snapshot reopened = slot0_call(state);
    rc |= expect_eq_int("reopened call unmarked", reopened.source_absent, 0);
    send_private_lc(opts, state, 1, TEL_UNIT, 0U);
    dsd_call_snapshot call = slot0_call(state);
    rc |= expect_eq_int("telephone LC marks the reopened call", call.source_absent, 1);
    rc |= expect_eq_int("telephone LC keeps the reopened call", call.epoch == reopened.epoch, 1);
    send_private_lc(opts, state, 0, TEL_UNIT, TEL_RADIO);
    call = slot0_call(state);
    rc |= expect_eq_int("radio after the faded telephone call is another call", call.epoch != reopened.epoch, 1);
    rc |= expect_eq_int("radio after the faded telephone call named", (int)call.ota_source_id, TEL_RADIO);

    /* The same after the vocoder opened an identity-less voice epoch (no target yet): the $06 names it in place. */
    rc |= expect_eq_int("second fade fixture", init_followed_private_call(opts, state), 1);
    send_private_lc(opts, state, 1, TEL_UNIT, 0U);
    const double faded_m = dsd_decode_now_mono_s();
    rc |= expect_eq_int("second fade ends the call",
                        dsd_call_state_end_ex(state, 0U, faded_m, DSD_CALL_END_SYNC_LOSS) == 1, 1);
    const dsd_call_observation media = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
        .observed_m = faded_m + 30.0,
    };
    rc |= expect_eq_int("identity-less epoch opens",
                        dsd_call_state_observe(state, &media, DSD_CALL_BOUNDARY_BEGIN) == 1, 1);
    const uint64_t identityless = slot0_call(state).epoch;
    send_private_lc(opts, state, 1, TEL_UNIT, 0U);
    call = slot0_call(state);
    rc |= expect_eq_int("telephone LC names the identity-less epoch in place", call.epoch == identityless, 1);
    rc |= expect_eq_int("telephone LC gives it its target", (int)call.ota_target_id, TEL_UNIT);
    rc |= expect_eq_int("telephone LC marks it", call.source_absent, 1);
    send_private_lc(opts, state, 0, TEL_UNIT, TEL_RADIO);
    rc |= expect_eq_int("radio after it is another call", slot0_call(state).epoch != identityless, 1);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #1041: a grant repeat naming a radio on a telephone call's assignment is another call: the radio's call takes
 * none of the telephone call's service options (emergency, priority), and the assignment is no longer a telephone
 * call. */
static int
test_trunked_named_repeat_leaves_telephone_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    int rc = 0;
    rc |= expect_eq_int("named repeat fixture", init_followed_private_call(opts, state), 1);
    send_telephone_lc_svc(opts, state, TEL_UNIT, 0x85U);
    const dsd_call_snapshot telephone = slot0_call(state);
    rc |= expect_eq_int("telephone call is an emergency", telephone.emergency, 1);
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_event_t ev = p25_sm_ev_indiv_grant_update(0x100A, 851125000, TEL_UNIT, TEL_RADIO, P25_SM_SVC_UNKNOWN);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(sm, opts, state, &ev);
    const dsd_call_snapshot call = slot0_call(state);
    rc |= expect_eq_int("named repeat is another call", call.epoch != telephone.epoch, 1);
    rc |= expect_eq_int("named repeat names the radio", (int)call.ota_source_id, TEL_RADIO);
    rc |= expect_eq_int("named repeat takes no emergency", call.emergency, 0);
    rc |= expect_eq_int("named repeat clears the telephone mark", sm->slots[0].source_absent, 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #1041: an anonymous start on a telephone assignment learns the mark from the first $06 (one call), and the
 * radio's voice user after it is another call; a $06 to one target, then a voice user to another target naming a
 * special address, then the radio on that second target: two calls, the last enriched in place. */
static int
test_trunked_telephone_mark_learned_and_dropped(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    int rc = 0;
    rc |= expect_eq_int("anonymous telephone fixture", init_retained_p1_call(opts, state, 0x1234, TEL_RADIO), 1);
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x100A, 851125000, TEL_UNIT, 0, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(sm, opts, state, &ev);
    rc |= expect_eq_int("anonymous start", p25_sm_emit_active(opts, state, 0), 1);
    const uint64_t anonymous = slot0_call(state).epoch;
    send_private_lc(opts, state, 1, TEL_UNIT, 0U);
    dsd_call_snapshot call = slot0_call(state);
    rc |= expect_eq_int("telephone LC learns the mark", call.source_absent, 1);
    rc |= expect_eq_int("telephone LC keeps the anonymous call", call.epoch == anonymous, 1);
    send_private_lc(opts, state, 0, TEL_UNIT, TEL_RADIO);
    rc |= expect_eq_int("radio after the learned telephone call is another call", slot0_call(state).epoch != anonymous,
                        1);

    rc |= expect_eq_int("second fixture", init_followed_private_call(opts, state), 1);
    send_private_lc(opts, state, 1, TEL_UNIT, 0U);
    const uint64_t telephone = slot0_call(state).epoch;
    send_private_lc(opts, state, 0, TEL_UNIT + 1U, 0xFFFFFDU);
    call = slot0_call(state);
    const uint64_t second = call.epoch;
    rc |= expect_eq_int("another target is another call", second == telephone + 1U, 1);
    rc |= expect_eq_int("another target is no telephone call", call.source_absent, 0);
    rc |= expect_eq_int("another target drops the slot's mark", sm->slots[0].source_absent, 0);
    send_private_lc(opts, state, 0, TEL_UNIT + 1U, TEL_RADIO);
    call = slot0_call(state);
    rc |= expect_eq_int("radio enriches the second call", call.epoch == second, 1);
    rc |= expect_eq_int("radio named on the second call", (int)call.ota_source_id, TEL_RADIO);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #1041: a conventional call opened by a special address, then a checked 0 (issue #1036): one call, marked as
 * the checked 0's. */
static int
test_conventional_special_then_checked_zero(void) {
    int rc = 0;
    zero_fixture f = zero_fixture_open(0);
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0xFFFFFDU, 0, 0, 0);
    const uint64_t epoch = zero_call(&f).epoch;
    send_zero_lc(&f, 0x00, 0x00, ZERO_TG, 0U, 0, 0, 0);
    const dsd_call_snapshot call = zero_call(&f);
    rc |= expect_eq_int("checked 0 after a special address keeps the call", call.epoch == epoch, 1);
    rc |= expect_eq_int("checked 0 after a special address marks it", call.source_zero_checked, 1);
    zero_fixture_close(&f);
    return rc;
}

int
main(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state st;
    install_trunk_tuning_hooks();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&st, 0, sizeof st);
    opts.trunk_enable = 1;
    opts.p25_lcw_retune = 1;
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_enc_calls = 0;
    st.p25_cc_freq = 851000000;
    // Seed IDEN 1 (FDMA): base in 5 kHz units, spacing 100 (5 kHz → 500 kHz)
    // Populate new dual-array
    st.p25_iden_fdma[1].base_freq = 851000000 / 5;
    st.p25_iden_fdma[1].chan_type = 0;
    st.p25_iden_fdma[1].chan_spac = 100;
    st.p25_iden_fdma[1].trust = 2;
    st.p25_iden_fdma[1].populated = 1;
    st.p25_chan_tdma_explicit[1] = 1; // FDMA known

    // Base LCW for 0x44 (Group Voice Channel Update – Explicit)
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof lcw);
    const int svc = 0x00;
    const int tg = 0x1234;
    const int ch = 0x100A;
    set_bits_msb(lcw, 0, 8, 0x44);
    set_bits_msb(lcw, 8, 8, 0x00);
    set_bits_msb(lcw, 16, 8, (unsigned)svc);
    set_bits_msb(lcw, 24, 16, (unsigned)tg);
    set_bits_msb(lcw, 40, 16, (unsigned)ch);

    // Control case: clear SVC should tune once
    g_tunes = 0;
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("clear->tune", g_tunes, 1);

    // Trunking disabled: a decoded 0x44 grant may update display state, but it
    // must not be treated as a trunking grant.
    opts.trunk_enable = 0;
    g_tunes = 0;
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("no trunk->no-tune", g_tunes, 0);
    opts.trunk_enable = 1;

    // Retune disabled should warn only once and never dispatch a grant.
    opts.p25_lcw_retune = 0;
    st.p25_lcw_retune_disabled_warned = 0;
    g_tunes = 0;
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("retune disabled no tune", g_tunes, 0);
    rc |= expect_eq_int("retune disabled warned", st.p25_lcw_retune_disabled_warned, 1);
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("retune disabled warned once", st.p25_lcw_retune_disabled_warned, 1);
    opts.p25_lcw_retune = 1;

    // TG hold mismatch suppresses an otherwise tunable group grant.
    st.tg_hold = tg + 1;
    g_tunes = 0;
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("tg hold mismatch no tune", g_tunes, 0);
    st.tg_hold = 0;

    // An immediate reassignment remains eligible after an explicit release.
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "test-explicit-release");
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    const double decoded_cc_m = sm->t_cc_tune_m + 0.01;
    st.last_cc_sync_time = time(NULL);
    st.last_cc_sync_time_m = decoded_cc_m;
    st.p25_last_cc_msg_time = st.last_cc_sync_time;
    st.p25_last_cc_msg_time_m = decoded_cc_m;
    g_tunes = 0;
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("clear retunes after release", g_tunes, 1);

    // Packet bit set: tuning disabled by default policy (trunk_tune_data_calls=0)
    set_bits_msb(lcw, 16, 8, (unsigned)(svc | 0x10));
    g_tunes = 0;
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("packet->no-tune", g_tunes, 0);

    // Encrypted bit set: tuning disabled by default (trunk_tune_enc_calls=0)
    set_bits_msb(lcw, 16, 8, (unsigned)(svc | 0x40));
    g_tunes = 0;
    p25_lcw(&opts, &st, lcw, 0);
    rc |= expect_eq_int("enc->no-tune", g_tunes, 0);

    // A 0x44 LCW decoded on a VC must not learn that VC as the control channel.
    {
        static dsd_opts vc_opts;
        static dsd_state vc_st;
        DSD_MEMSET(&vc_opts, 0, sizeof vc_opts);
        DSD_MEMSET(&vc_st, 0, sizeof vc_st);
        vc_opts.trunk_enable = 1;
        vc_opts.p25_lcw_retune = 0;
        vc_opts.trunk_is_tuned = 1;
        vc_opts.audio_in_type = AUDIO_IN_RTL;
        vc_opts.rtlsdr_center_freq = 852112500U;
        set_bits_msb(lcw, 16, 8, (unsigned)svc);

        p25_lcw(&vc_opts, &vc_st, lcw, 0);
        rc |= expect_eq_int("vc-lcw no p25 cc seed", (int)vc_st.p25_cc_freq, 0);
        rc |= expect_eq_int("vc-lcw no trunk cc seed", (int)vc_st.trunk_cc_freq, 0);
        rc |= expect_eq_int("vc-lcw no lcn0 seed", (int)vc_st.trunk_lcn_freq[0], 0);
    }

    // Some unmanaged VC monitoring paths have not set the tuned flags; LCW must
    // still avoid treating the current tuner frequency as a control channel.
    {
        static dsd_opts vc_opts;
        static dsd_state vc_st;
        DSD_MEMSET(&vc_opts, 0, sizeof vc_opts);
        DSD_MEMSET(&vc_st, 0, sizeof vc_st);
        vc_opts.trunk_enable = 1;
        vc_opts.p25_lcw_retune = 1;
        vc_opts.trunk_tune_group_calls = 1;
        vc_opts.audio_in_type = AUDIO_IN_RTL;
        vc_opts.rtlsdr_center_freq = 852112500U;

        g_tunes = 0;
        p25_lcw(&vc_opts, &vc_st, lcw, 0);
        rc |= expect_eq_int("unmanaged vc-lcw no tune", g_tunes, 0);
        rc |= expect_eq_int("unmanaged vc-lcw no p25 cc seed", (int)vc_st.p25_cc_freq, 0);
        rc |= expect_eq_int("unmanaged vc-lcw no trunk cc seed", (int)vc_st.trunk_cc_freq, 0);
        rc |= expect_eq_int("unmanaged vc-lcw no lcn0 seed", (int)vc_st.trunk_lcn_freq[0], 0);
    }

    // In-band voice-user LCWs arrive before the next LDU's voice frames. An
    // encrypted indication must revoke a grant-derived clear classification,
    // except when an active regroup explicitly declares KEY=0.
    {
        uint8_t voice_lcw[72];
        const int voice_tg = 0x3456;
        opts.trunk_tune_private_calls = 1;
        DSD_MEMSET(voice_lcw, 0, sizeof(voice_lcw));
        set_bits_msb(voice_lcw, 0, 8, 0x00);
        set_bits_msb(voice_lcw, 16, 8, 0x40);
        set_bits_msb(voice_lcw, 32, 16, (unsigned)voice_tg);
        set_bits_msb(voice_lcw, 48, 24, 0x123456U);

        st.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        st.p25_p2_audio_allowed[0] = 1;
        p25_lcw(&opts, &st, voice_lcw, 0);
        rc |= expect_eq_int("encrypted group user revokes clear state", st.p25_crypto_state[0],
                            DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_eq_int("encrypted group user closes audio gate", st.p25_p2_audio_allowed[0], 0);

        p25_patch_update(&st, 69, 1, 1);
        p25_patch_add_wgid(&st, 69, voice_tg);
        p25_patch_set_kas(&st, 69, 0, 0x84, 17);
        st.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        st.p25_p2_audio_allowed[0] = 1;
        p25_lcw(&opts, &st, voice_lcw, 0);
        rc |= expect_eq_int("regroup KEY=0 preserves group clear state", st.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
        rc |= expect_eq_int("regroup KEY=0 preserves group audio gate", st.p25_p2_audio_allowed[0], 1);

        DSD_MEMSET(voice_lcw, 0, sizeof(voice_lcw));
        set_bits_msb(voice_lcw, 0, 8, 0x03);
        set_bits_msb(voice_lcw, 16, 8, 0x40);
        set_bits_msb(voice_lcw, 24, 24, 0x234567U);
        set_bits_msb(voice_lcw, 48, 24, 0x123456U);
        st.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        st.p25_p2_audio_allowed[0] = 1;
        p25_lcw(&opts, &st, voice_lcw, 0);
        rc |= expect_eq_int("encrypted unit user revokes clear state", st.p25_crypto_state[0],
                            DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_eq_int("encrypted unit user closes audio gate", st.p25_p2_audio_allowed[0], 0);
    }

    rc |= test_mfid90_regroup_reassigns_retained_call();
    rc |= test_extended_private_resolves_retained_identity();
    rc |= test_extended_private_encrypted_service_lockout();
    rc |= test_telephone_resolves_retained_identity();
    rc |= test_telephone_after_missed_boundary_drops_old_source();
    rc |= test_rejected_lcw_stops_post_processing(0x00, 0x00);
    rc |= test_rejected_lcw_stops_post_processing(0x03, 0x00);
    // Preservation: a rejected MFID90 LCGRGR (patched supergroup) leaves no crypto mark either.
    rc |= test_rejected_lcw_stops_post_processing(0x00, 0x90);
    rc |= test_group_voice_user_parity(0x00);
    rc |= test_group_voice_user_parity(0x90);
    rc |= test_voice_user_keeps_its_calls_alias();
    rc |= test_foreign_suid_withdraws_learning();
    rc |= test_voice_user_identity_checked_follows_hard_decode();
    rc |= test_soft_voice_user_learns_no_affiliation();
    rc |= test_hard_sourceless_voice_user_notes_no_unchecked_talker();
    rc |= test_nonlocal_voice_user_notes_no_affiliation();
    rc |= test_soft_sourceless_voice_user_refreshes_no_affiliation();
    rc |= test_lcgrgr_key0_keeps_clear_gate();
    rc |= test_lcgrgr_from_tdulc_records_without_voice_start();
    rc |= test_lcw_identities_go_only_to_the_p25_call();
    rc |= test_talker_end_takes_its_talkgroup_from_the_call_it_ends();
    rc |= test_explicit_update_follows_held_patch_member();
    rc |= test_checked_zero_source_eligibility();
    rc |= test_checked_zero_source_lifetime();
    rc |= test_conventional_special_source_is_no_radio();
    rc |= test_conventional_special_source_escapes_radio_rows();
    rc |= test_fq_suid_special_unit_withdraws();
    rc |= test_trunked_telephone_call_is_not_the_radios();
    rc |= test_trunked_telephone_does_not_inherit_after_end();
    rc |= test_conventional_telephone_call_is_not_the_radios();
    rc |= test_trunked_telephone_mark_returns_after_fade();
    rc |= test_trunked_named_repeat_leaves_telephone_call();
    rc |= test_trunked_telephone_mark_learned_and_dropped();
    rc |= test_conventional_special_then_checked_zero();
    rc |= test_unrequested_source_extension_leaves_the_call();
    rc |= test_checked_zero_source_scan_report();

    dsd_state_ext_free_all(&st);
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
