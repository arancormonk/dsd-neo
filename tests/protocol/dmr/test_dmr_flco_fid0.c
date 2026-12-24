// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * DMR Full LC identity gates (issue #903).
 *
 * - Under FID 0 only FLCO 0x00 (Grp_V_Ch_Usr) and 0x03 (UU_V_Ch_Usr) are voice channel users (TS 102 361-2 Table B.1).
 *   Any other FID 0 FLCO opens no call, holds no scan target and arms no encryption lockout. The vendor FIDs keep the
 *   voice FLCOs they had.
 * - The Hytera XPT branding changes how later LCs are read (a 16-bit target), so an LC accepted under relaxed RAS
 *   handling must not set it: a later clean standard header keeps its 24-bit target.
 * - The XPT group call alert names 250-254 as emergency groups and 255 as All Call; 249 is an ordinary group.
 * - The same holds for an XPT CSBK: one accepted under relaxed RAS handling does not brand the site.
 * - A FID 0 LC that is no voice channel user carries no service options: it neither moves the slot's encryption
 *   classification nor ends a voice hold, and the terminal shows no encryption, emergency or service options from it.
 * - The PF bit of an LC whose check failed is unread: the terminal shows no "Protected LC" and no FLCO/FID for it.
 * - A voice LC's target 0 is unknown: the terminal shows no source-list or group-list label beside it.
 * - Under Motorola's FID 0x10 only the FLCOs known to be voice channel users open a call. Any other one leaves the live
 *   call, its encryption classification, a voice hold, the scan and the encryption lockout alone.
 */

#include <assert.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int s_scan_activity_calls = 0;

static void
count_scan_activity(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source, int is_private,
                    int encrypted, int data_call) {
    (void)opts;
    (void)state;
    (void)target;
    (void)source;
    (void)is_private;
    (void)encrypted;
    (void)data_call;
    s_scan_activity_calls++;
}

static void
write_bits(uint8_t* bits, size_t start, uint64_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        bits[start + i] = (uint8_t)((value >> ((nbits - 1U) - i)) & 1U);
    }
}

static void
build_lc(uint8_t bits[80], uint8_t flco, uint8_t fid, uint8_t so, uint32_t target, uint32_t source) {
    DSD_MEMSET(bits, 0, 80U);
    write_bits(bits, 2U, flco, 6U);
    write_bits(bits, 8U, fid, 8U);
    write_bits(bits, 16U, so, 8U);
    write_bits(bits, 24U, target, 24U);
    write_bits(bits, 48U, source, 24U);
}

static dsd_state*
new_state(void) {
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->currentslot = 0;
    return state;
}

static void
free_state(dsd_state* state) {
    dsd_state_ext_free_all(state);
    free(state);
}

/* A checked voice LC header on slot 0; returns 1 and fills @p call when the slot has a call afterwards. */
static int
run_header(dsd_opts* opts, dsd_state* state, uint8_t flco, uint8_t fid, uint8_t so, uint32_t target, uint32_t source,
           dsd_call_snapshot* call) {
    uint8_t bits[80];
    build_lc(bits, flco, fid, so, target, source);
    uint32_t irr = 0;
    dmr_flco(opts, state, bits, 1U, &irr, 1U);
    return dsd_call_state_get(state, 0U, call) > 0;
}

/* FID 0 FLCO 0x01 is no voice channel user: no call, no scan hold and no encryption lockout from its fields. */
static void
fid0_flco_01_opens_no_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    opts->trunk_enable = 1;
    opts->trunk_tune_enc_calls = 0;
    dsd_state* state = new_state();

    s_scan_activity_calls = 0;
    dsd_trunk_scan_hooks hooks = {0};
    hooks.dmr_conventional_activity = count_scan_activity;
    dsd_trunk_scan_hooks_set(&hooks);

    dsd_call_snapshot call;
    const int have_call = run_header(opts, state, 0x01U, 0x00U, 0x40U, 0x123U, 0x456U, &call);
    dsd_trunk_scan_hooks_set(NULL);

    assert(!have_call || call.phase != DSD_CALL_PHASE_ACTIVE);
    assert(s_scan_activity_calls == 0);
    assert(!dsd_enc_lockout_lookup(state, 0x123U, 1, NULL));
    free_state(state);

    // Control: the same opts and service options on FLCO 0x00, a voice channel user, lock the talkgroup out.
    state = new_state();
    assert(run_header(opts, state, 0x00U, 0x00U, 0x40U, 0x123U, 0x456U, &call));
    assert(dsd_enc_lockout_entry_active(state, 0x123U, 1));
    free_state(state);

    // A type-1 header carrying a talker alias or GPS FLCO is no voice user either.
    for (uint8_t flco = 0x04U; flco <= 0x08U; flco++) {
        state = new_state();
        assert(!run_header(opts, state, flco, 0x00U, 0x00U, 0x123U, 0x456U, &call)
               || call.phase != DSD_CALL_PHASE_ACTIVE);
        free_state(state);
    }
    // Nor is an undefined FLCO in the vendor bit range.
    state = new_state();
    assert(!run_header(opts, state, 0x13U, 0x00U, 0x00U, 0x123U, 0x456U, &call) || call.phase != DSD_CALL_PHASE_ACTIVE);
    free_state(state);
    // Nor a Hytera talker alias or GPS FLCO (FID 0x68, 0x04..0x08) in a header.
    for (uint8_t flco = 0x04U; flco <= 0x08U; flco++) {
        state = new_state();
        assert(!run_header(opts, state, flco, 0x68U, 0x00U, 0x123U, 0x456U, &call)
               || call.phase != DSD_CALL_PHASE_ACTIVE);
        free_state(state);
    }
    // Nor a Capacity Max talker alias or GPS FLCO (FID 0x10, 0x14..0x18) in a header: its bits are no group address.
    for (uint8_t flco = 0x14U; flco <= 0x18U; flco++) {
        state = new_state();
        assert(!run_header(opts, state, flco, 0x10U, 0x00U, 0x123U, 0x456U, &call)
               || call.phase != DSD_CALL_PHASE_ACTIVE);
        free_state(state);
    }
    free(opts);
}

static void
fid0_flco_00_opens_group(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();

    s_scan_activity_calls = 0;
    dsd_trunk_scan_hooks hooks = {0};
    hooks.dmr_conventional_activity = count_scan_activity;
    dsd_trunk_scan_hooks_set(&hooks);

    dsd_call_snapshot call;
    assert(run_header(opts, state, 0x00U, 0x00U, 0x00U, 0x123U, 0x456U, &call));
    dsd_trunk_scan_hooks_set(NULL);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.kind == DSD_CALL_KIND_GROUP_VOICE);
    assert(call.ota_target_id == 0x123U && call.ota_source_id == 0x456U);
    assert(s_scan_activity_calls == 1);
    free_state(state);
    free(opts);
}

static void
fid0_flco_03_opens_unit(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();

    dsd_call_snapshot call;
    assert(run_header(opts, state, 0x03U, 0x00U, 0x00U, 0x123U, 0x456U, &call));
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.kind == DSD_CALL_KIND_PRIVATE_VOICE);
    assert(call.ota_target_id == 0x123U && call.ota_source_id == 0x456U);
    free_state(state);
    free(opts);
}

/* The predicate keyed on the raw FID: FID 0 names two voice users, the vendor FIDs keep theirs. */
static void
opens_voice_call_table(void) {
    for (unsigned int flco = 0U; flco < 0x40U; flco++) {
        const int fid0 = dmr_flco_opens_voice_call(0x00U, (uint8_t)flco, 0);
        assert(fid0 == (flco == 0x00U || flco == 0x03U));
        assert(dmr_flco_opens_voice_call(0x00U, (uint8_t)flco, 1) == fid0);
        // A recognised Kenwood scrambler LC (raw FID 0x20) is a standard LC; any other FID 0x20 LC is unknown.
        assert(dmr_flco_opens_voice_call(0x20U, (uint8_t)flco, 1) == fid0);
        assert(!dmr_flco_opens_voice_call(0x20U, (uint8_t)flco, 0));
    }
    // Motorola: the standard, Capacity Plus (0x04, 0x07) and RAS-marked (bit 0x10 or 0x20) voice users, no other FLCO.
    static const uint8_t k_motorola_voice[] = {0x00U, 0x03U, 0x04U, 0x07U, 0x10U, 0x13U, 0x20U, 0x23U};
    for (unsigned int flco = 0U; flco < 0x40U; flco++) {
        int voice = 0;
        for (size_t i = 0; i < sizeof k_motorola_voice / sizeof k_motorola_voice[0]; i++) {
            voice |= flco == k_motorola_voice[i];
        }
        assert(dmr_flco_opens_voice_call(0x10U, (uint8_t)flco, 0) == voice);
    }
    // Hytera: group and private voice users; the XPT alert, Enhanced privacy and the other Hytera LCs do not.
    assert(dmr_flco_opens_voice_call(0x68U, 0x00U, 0));
    assert(dmr_flco_opens_voice_call(0x68U, 0x03U, 0));
    assert(!dmr_flco_opens_voice_call(0x68U, 0x02U, 0));
    // Its talker alias and GPS LCs (0x04..0x08, as under FID 0) are no voice user in any LC type.
    for (uint8_t flco = 0x04U; flco <= 0x08U; flco++) {
        assert(!dmr_flco_opens_voice_call(0x68U, flco, 0));
    }
    assert(!dmr_flco_opens_voice_call(0x68U, 0x09U, 0));
    assert(!dmr_flco_opens_voice_call(0x68U, 0x13U, 0));
    assert(!dmr_flco_opens_voice_call(0x68U, 0x2EU, 0));
    assert(!dmr_flco_opens_voice_call(0x68U, 0x2FU, 0));
    assert(!dmr_flco_opens_voice_call(0x68U, 0x31U, 0));
    assert(dmr_flco_opens_voice_call(0x08U, 0x00U, 0));
    assert(dmr_flco_opens_voice_call(0x08U, 0x05U, 0));
    // FIDs whose LCs dsd-neo does not read as calls (Tait, Kirisun, unknown).
    assert(!dmr_flco_opens_voice_call(0x58U, 0x00U, 0));
    assert(!dmr_flco_opens_voice_call(0x0AU, 0x00U, 0));
    assert(!dmr_flco_opens_voice_call(0x33U, 0x00U, 0));
}

/* Raw FID 0x20: a Kenwood scrambler LC (PF and the privacy bit set, check passed) is a standard call; a FID 0x20 LC
   without that shape is an unknown LC and opens none. */
static void
kenwood_sc_opens_standard_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    dsd_state* state = new_state();
    build_lc(bits, 0x00U, 0x20U, 0x40U, 0x123U, 0x456U);
    bits[0] = 1U; // PF
    dmr_flco(opts, state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.kind == DSD_CALL_KIND_GROUP_VOICE && call.ota_target_id == 0x123U);
    free_state(state);

    state = new_state();
    build_lc(bits, 0x00U, 0x20U, 0x00U, 0x123U, 0x456U);
    irr = 0;
    dmr_flco(opts, state, bits, 1U, &irr, 1U);
    assert(!(dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE));
    free_state(state);
    free(opts);
}

/* A Hytera XPT call alert LC on slot 0. */
static void
build_xpt_alert(uint8_t bits[80], int group, uint32_t target) {
    DSD_MEMSET(bits, 0, 80U);
    bits[1] = (uint8_t)(group != 0);
    write_bits(bits, 2U, 0x09U, 6U);
    write_bits(bits, 8U, 0x68U, 8U);
    write_bits(bits, 32U, target, 16U);
    write_bits(bits, 56U, 0x0042U, 16U);
}

static void
ras_relaxed_lc_does_not_brand_xpt(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();

    uint8_t bits[80];
    build_xpt_alert(bits, 1, 0x0005U);
    uint32_t irr = 0;
    state->event_crc_invalid[0] = DSD_CRC_RAS_UNVERIFIED; // accepted by RAS under -F; its own CRC never verified
    dmr_flco(opts, state, bits, 1U, &irr, 3U);
    state->event_crc_invalid[0] = 0U;
    assert(strcmp(state->dmr_branding_sub, "XPT ") != 0);

    dsd_call_snapshot call;
    assert(run_header(opts, state, 0x00U, 0x00U, 0x00U, 0x123456U, 0x000042U, &call));
    assert(call.kind == DSD_CALL_KIND_GROUP_VOICE);
    assert(call.ota_target_id == 0x123456U);
    free_state(state);

    // A checked XPT LC still brands the site.
    state = new_state();
    irr = 0;
    dmr_flco(opts, state, bits, 1U, &irr, 3U);
    assert(strcmp(state->dmr_branding_sub, "XPT ") == 0);
    free_state(state);
    free(opts);
}

/* An XPT CSBK (FID 0x68) with opcode @p csbk_o on slot 0, its CRC passing or accepted by RAS. */
static void
run_xpt_csbk(dsd_opts* opts, dsd_state* state, uint8_t csbk_o, int ras_relaxed) {
    uint8_t pdu[12];
    uint8_t pdu_bits[96];
    DSD_MEMSET(pdu, 0, sizeof(pdu));
    pdu[0] = csbk_o;
    pdu[1] = 0x68U;
    for (size_t i = 0; i < sizeof(pdu_bits); i++) {
        pdu_bits[i] = (uint8_t)((pdu[i / 8U] >> (7U - (i % 8U))) & 1U);
    }
    state->event_crc_invalid[0] = ras_relaxed ? DSD_CRC_RAS_UNVERIFIED : 0U;
    dmr_cspdu(opts, state, pdu_bits, pdu, 1U, 0U);
    state->event_crc_invalid[0] = 0U;
}

static void
ras_relaxed_csbk_does_not_brand_xpt(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    // 0x0A: XPT site status; 0x0B: XPT adjacent sites.
    const uint8_t opcodes[2] = {0x0AU, 0x0BU};
    for (size_t i = 0; i < 2U; i++) {
        dsd_state* state = new_state();
        run_xpt_csbk(opts, state, opcodes[i], 1);
        assert(strcmp(state->dmr_branding_sub, "XPT ") != 0);
        dsd_call_snapshot call;
        assert(run_header(opts, state, 0x00U, 0x00U, 0x00U, 0x123456U, 0x000042U, &call));
        assert(call.ota_target_id == 0x123456U);
        free_state(state);

        // A checked XPT CSBK still brands the site.
        state = new_state();
        run_xpt_csbk(opts, state, opcodes[i], 0);
        assert(strcmp(state->dmr_branding_sub, "XPT ") == 0);
        free_state(state);
    }
    free(opts);
}

/* A checked LC of the given type on slot 0. */
static void
run_lc(dsd_opts* opts, dsd_state* state, uint8_t type, uint8_t flco, uint8_t so) {
    uint8_t bits[80];
    build_lc(bits, flco, 0x00U, so, 0x123U, 0x456U);
    uint32_t irr = 0;
    dmr_flco(opts, state, bits, 1U, &irr, type);
}

static void
fid0_non_voice_lc_leaves_privacy_and_hold(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);

    // An open clear call stays clear: a type-1 header with FLCO 0x04 (strong evidence, were it a voice user) and
    // repeated embedded FLCO 0x01 LCs whose service-option byte would read as encrypted.
    dsd_state* state = new_state();
    run_lc(opts, state, 1U, 0x00U, 0x00U);
    assert(dmr_enc_class_established_clear(state, 0U));
    run_lc(opts, state, 1U, 0x04U, 0x40U);
    for (int i = 0; i < 4; i++) {
        run_lc(opts, state, 3U, 0x01U, 0x40U);
    }
    assert(dmr_enc_class_established_clear(state, 0U));
    assert(!dmr_enc_class_established_enc(state, 0U));
    assert((state->dmr_so & 0x40U) == 0U);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.ota_target_id == 0x123U);
    free_state(state);

    // A held slot stays held until a voice user's checked LC says what the call is.
    state = new_state();
    dmr_enc_class_hold(state);
    assert(state->dmr_enc_class_held[0] == 1U);
    run_lc(opts, state, 1U, 0x04U, 0x00U);
    run_lc(opts, state, 3U, 0x01U, 0x00U);
    assert(state->dmr_enc_class_held[0] == 1U);
    run_lc(opts, state, 1U, 0x00U, 0x00U);
    assert(state->dmr_enc_class_held[0] == 0U);
    free_state(state);
    free(opts);
}

/* A checked embedded LC on slot 0 from its nine octets. */
static void
run_embedded_octets(dsd_opts* opts, dsd_state* state, const uint8_t octets[9]) {
    uint8_t bits[80];
    DSD_MEMSET(bits, 0, sizeof bits);
    for (size_t i = 0; i < 9U; i++) {
        write_bits(bits, i * 8U, octets[i], 8U);
    }
    uint32_t irr = 0;
    dmr_flco(opts, state, bits, 1U, &irr, 3U);
}

/* A checked embedded Motorola group voice LC (FLCO 0x10) of talkgroup 0x123, source 0x456, on slot 0. */
static void
run_motorola_voice(dsd_opts* opts, dsd_state* state) {
    static const uint8_t k_voice[9] = {0x10U, 0x10U, 0x00U, 0x00U, 0x01U, 0x23U, 0x00U, 0x04U, 0x56U};
    run_embedded_octets(opts, state, k_voice);
}

/* Motorola LCs that are no voice channel user, as Capacity Max sites send them inside a call (FLCO 0x09, 0x28, 0x29),
   and FLCO 0x08 and 0x21 with the bits that would read as an emergency, encrypted call. */
static const uint8_t k_motorola_non_voice[][9] = {
    {0x09U, 0x10U, 0xC3U, 0x85U, 0x1DU, 0x50U, 0x00U, 0x00U, 0x00U},
    {0x29U, 0x10U, 0xCFU, 0x12U, 0x34U, 0x56U, 0x07U, 0x00U, 0x00U},
    {0x28U, 0x10U, 0xC0U, 0x12U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U},
    {0x08U, 0x10U, 0xC1U, 0x12U, 0x34U, 0x56U, 0x00U, 0x00U, 0x00U},
    {0x21U, 0x10U, 0xC3U, 0x12U, 0x34U, 0x56U, 0x65U, 0x43U, 0x21U},
};

static uint32_t
motorola_non_voice_target(const uint8_t octets[9]) {
    return ((uint32_t)octets[3] << 16U) | ((uint32_t)octets[4] << 8U) | octets[5];
}

/* Such an LC inside a live clear call changes nothing of the call. */
static void
motorola_non_voice_lc_keeps_the_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    for (size_t i = 0; i < sizeof k_motorola_non_voice / sizeof k_motorola_non_voice[0]; i++) {
        dsd_state* state = new_state();
        dsd_call_snapshot before;
        assert(run_header(opts, state, 0x00U, 0x00U, 0x00U, 0x123U, 0x456U, &before));
        run_motorola_voice(opts, state);
        assert(dsd_call_state_get(state, 0U, &before) > 0 && before.phase == DSD_CALL_PHASE_ACTIVE);

        for (int copy = 0; copy < 3; copy++) {
            run_embedded_octets(opts, state, k_motorola_non_voice[i]);
            dsd_call_snapshot after;
            assert(dsd_call_state_get(state, 0U, &after) > 0 && after.phase == DSD_CALL_PHASE_ACTIVE);
            assert(after.epoch == before.epoch);
            assert(after.ota_target_id == 0x123U && after.ota_source_id == 0x456U);
            assert(after.emergency == 0U && after.service_options == 0U);
            assert(dmr_enc_class_established_clear(state, 0U));
            assert(state->dmr_enc_class_pending[0] == 0U);
            assert(state->dmr_so == 0U);
        }
        run_motorola_voice(opts, state);
        dsd_call_snapshot after;
        assert(dsd_call_state_get(state, 0U, &after) > 0 && after.epoch == before.epoch);
        free_state(state);
    }
    free(opts);
}

/* On a late entry, with encryption lockout on, two such LCs ahead of the call's first voice LC neither open a call, hold
   the scan nor lock out their own bits or the talkgroup that follows; a voice hold stands until that LC. */
static void
motorola_non_voice_lc_before_the_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    opts->trunk_enable = 1;
    opts->trunk_tune_enc_calls = 0;
    dsd_trunk_scan_hooks hooks = {0};
    hooks.dmr_conventional_activity = count_scan_activity;
    dsd_trunk_scan_hooks_set(&hooks);

    for (size_t i = 0; i < sizeof k_motorola_non_voice / sizeof k_motorola_non_voice[0]; i++) {
        dsd_state* state = new_state();
        dmr_enc_class_hold(state);
        s_scan_activity_calls = 0;
        for (int copy = 0; copy < 2; copy++) {
            run_embedded_octets(opts, state, k_motorola_non_voice[i]);
            dsd_call_snapshot call;
            assert(dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);
            assert(state->dmr_enc_class[0] == 0U && state->dmr_enc_class_est[0] == 0U);
            assert(state->dmr_enc_class_held[0] == 1U);
        }
        assert(s_scan_activity_calls == 0);

        run_motorola_voice(opts, state);
        dsd_call_snapshot call;
        assert(dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
        assert(call.ota_target_id == 0x123U);
        assert(s_scan_activity_calls == 1);
        assert(state->dmr_enc_class_held[0] == 0U);
        assert(!dmr_enc_class_established_enc(state, 0U));
        assert(!dsd_enc_lockout_lookup(state, 0x123U, 1, NULL));
        assert(!dsd_enc_lockout_lookup(state, motorola_non_voice_target(k_motorola_non_voice[i]), 1, NULL));
        free_state(state);
    }
    dsd_trunk_scan_hooks_set(NULL);
    free(opts);
}

/* Nor does it hold a followed voice channel: only a call's own link control and voice do. */
static void
motorola_non_voice_lc_holds_no_channel(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    for (size_t i = 0; i < sizeof k_motorola_non_voice / sizeof k_motorola_non_voice[0]; i++) {
        dsd_state* state = new_state();
        run_embedded_octets(opts, state, k_motorola_non_voice[i]);
        assert(state->last_vc_sync_time == 0 && state->last_cc_sync_time == 0);
        run_motorola_voice(opts, state);
        assert(state->last_vc_sync_time != 0);
        free_state(state);
    }
    free(opts);
}

/* It is shown by its opcode and raw payload, with no party or service option read from it. */
static void
motorola_non_voice_lc_prints_raw(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();
    char out[2048];
    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dsdneo_dmr_moto_print") == 0);
    run_embedded_octets(opts, state, k_motorola_non_voice[0]);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, sizeof out) == 0);
    assert(strstr(out, "Unknown LC FLCO=0x09 FID=0x10 LC: 09 10 C3 85 1D 50 00 00 00") != NULL);
    assert(strstr(out, "TGT=") == NULL);
    assert(strstr(out, "Emergency") == NULL);
    assert(strstr(out, "Encrypted") == NULL);
    free_state(state);
    free(opts);
}

/* FID 0x08 keeps its FLCO 0x05 as a private call: only Motorola's list changed. */
static void
fid08_flco_05_stays_private(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();
    dsd_call_snapshot call;
    assert(run_header(opts, state, 0x05U, 0x08U, 0x00U, 0x123U, 0x456U, &call));
    assert(call.phase == DSD_CALL_PHASE_ACTIVE && call.kind == DSD_CALL_KIND_PRIVATE_VOICE);
    free_state(state);
    state = new_state();
    assert(!run_header(opts, state, 0x05U, 0x10U, 0x00U, 0x123U, 0x456U, &call) || call.phase != DSD_CALL_PHASE_ACTIVE);
    free_state(state);
    free(opts);
}

/* The terminal line of a checked voice LC header on slot 0. */
static void
header_print(uint8_t flco, uint8_t so, char* out, size_t out_size) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();
    dsd_call_snapshot call;

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dsdneo_dmr_fid0_print") == 0);
    (void)run_header(opts, state, flco, 0x00U, so, 0x123U, 0x456U, &call);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, out_size) == 0);
    free_state(state);
    free(opts);
}

static void
fid0_non_voice_lc_prints_no_service_options(void) {
    // Emergency, privacy, broadcast, OVCM and priority 3, were the byte service options.
    const uint8_t so = 0x80U | 0x40U | 0x08U | 0x04U | 0x03U;
    char out[2048];
    header_print(0x01U, so, out, sizeof out);
    // No party, call class or call fields read through the voice layout: the opcode and the raw payload instead.
    assert(strstr(out, "Unknown LC") != NULL);
    assert(strstr(out, "FLCO=0x01 FID=0x00") != NULL);
    assert(strstr(out, "LC: 01 00 CF 00 01 23 00 04 56") != NULL);
    assert(strstr(out, "TGT=") == NULL);
    assert(strstr(out, "SRC=") == NULL);
    assert(strstr(out, "Group") == NULL);
    assert(strstr(out, "Private") == NULL);
    assert(strstr(out, "Call") == NULL);
    assert(strstr(out, "Encrypted") == NULL);
    assert(strstr(out, "Emergency") == NULL);
    assert(strstr(out, "Priority") == NULL);
    assert(strstr(out, "Broadcast") == NULL);
    assert(strstr(out, "OVCM") == NULL);

    // A voice channel user shows them, and its parties.
    header_print(0x00U, so, out, sizeof out);
    assert(strstr(out, "TGT=291 SRC=1110") != NULL);
    assert(strstr(out, "Encrypted") != NULL);
    assert(strstr(out, "Emergency") != NULL);
    assert(strstr(out, "Priority 3") != NULL);
    assert(strstr(out, "Broadcast") != NULL);
    assert(strstr(out, "OVCM") != NULL);
}

static void
xpt_alert_label(uint32_t target, char* out, size_t out_size) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();
    uint8_t bits[80];
    build_xpt_alert(bits, 1, target);
    uint32_t irr = 0;

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dsdneo_dmr_xpt_alert") == 0);
    dmr_flco(opts, state, bits, 1U, &irr, 3U);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, out_size) == 0);
    free_state(state);
    free(opts);
}

static void
xpt_alert_labels(void) {
    char out[2048];
    xpt_alert_label(249U, out, sizeof out);
    assert(strstr(out, "Group Call Alert") != NULL);
    assert(strstr(out, "Emergency") == NULL);

    xpt_alert_label(250U, out, sizeof out);
    assert(strstr(out, "Group Emergency Call Alert") != NULL);
    xpt_alert_label(254U, out, sizeof out);
    assert(strstr(out, "Group Emergency Call Alert") != NULL);

    xpt_alert_label(255U, out, sizeof out);
    assert(strstr(out, "Group All Call Alert") != NULL);
    assert(strstr(out, "Emergency") == NULL);
}

/* The terminal line of a protected (PF set) LC of the given FLCO, FID and burst type on slot 0, under the given check
   verdicts. */
static void
protected_lc_print(uint8_t flco, uint8_t fid, uint8_t type, uint32_t crc_correct, uint32_t irr, uint8_t crc_event,
                   char* out, size_t out_size) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();
    uint8_t bits[80];
    build_lc(bits, flco, fid, 0x00U, 0x123U, 0x456U);
    bits[0] = 1U; // PF

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dsdneo_dmr_fid0_protected") == 0);
    state->event_crc_invalid[0] = crc_event;
    dmr_flco(opts, state, bits, crc_correct, &irr, type);
    state->event_crc_invalid[0] = 0U;
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, out_size) == 0);
    free_state(state);
    free(opts);
}

/* The terminal line of a protected (PF set) FID 0 FLCO 0 voice LC header on slot 0, under the given check verdicts. */
static void
protected_header_print(uint32_t crc_correct, uint32_t irr, uint8_t crc_event, char* out, size_t out_size) {
    protected_lc_print(0x00U, 0x00U, 1U, crc_correct, irr, crc_event, out, out_size);
}

/* The PF bit of an LC whose check failed is unread: no "Protected LC" label and no FLCO/FID shown because of it. */
static void
failed_check_lc_prints_no_protected_label(void) {
    char out[2048];

    // CRC failed.
    protected_header_print(0U, 0U, 0U, out, sizeof out);
    assert(strstr(out, "Protected LC") == NULL);
    assert(strstr(out, "FLCO=0x00 FID=0x00") == NULL);

    // FEC failed: the FEC diagnostic stays.
    protected_header_print(1U, 1U, 0U, out, sizeof out);
    assert(strstr(out, "Protected LC") == NULL);
    assert(strstr(out, "FLCO=0x00 FID=0x00") == NULL);
    assert(strstr(out, "FLCO FEC ERR") != NULL);

    // Check passed: the label and the LC's FLCO and FID are shown.
    protected_header_print(1U, 0U, 0U, out, sizeof out);
    assert(strstr(out, "Protected LC") != NULL);
    assert(strstr(out, "FLCO=0x00 FID=0x00") != NULL);

    // Accepted by RAS under -F: shown as well.
    protected_header_print(1U, 0U, DSD_CRC_RAS_UNVERIFIED, out, sizeof out);
    assert(strstr(out, "Protected LC") != NULL);
    assert(strstr(out, "FLCO=0x00 FID=0x00") != NULL);

    // A terminator shaped like a Hytera Enhanced LC (FID 0x68, FLCO 0x02) passed its check: it is routed as
    // irrecoverable only to reach the vendor handler, so the label and its FLCO and FID are still shown.
    protected_lc_print(0x02U, 0x68U, 2U, 1U, 0U, 0U, out, sizeof out);
    assert(strstr(out, "Protected LC") != NULL);
    assert(strstr(out, "FLCO=0x02 FID=0x68") != NULL);
}

/* The terminal line of a checked FID 0 voice LC header on slot 0 whose state has a source list row covering radios
   0-999 and group list rows for groups 0 and 291. */
static void
labelled_header_print(uint8_t flco, uint32_t target, char* out, size_t out_size) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = new_state();

    dsd_source_alias_store* store = dsd_source_alias_store_create();
    assert(store != NULL);
    dsd_source_alias_entry radios;
    DSD_MEMSET(&radios, 0, sizeof radios);
    radios.id_start = 0U;
    radios.id_end = 999U;
    radios.kind = DSD_TG_POLICY_ROW_RANGE;
    DSD_SNPRINTF(radios.name, sizeof radios.name, "%s", "RadioRangeName");
    assert(dsd_source_alias_store_append(store, &radios) == 0);
    dsd_source_alias_install(state, store);

    dsd_tg_policy_entry row;
    assert(dsd_tg_policy_make_exact_entry(0U, "A", "GroupZeroName", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0);
    assert(dsd_tg_policy_upsert_exact(state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST) == 0);
    assert(dsd_tg_policy_make_exact_entry(0x123U, "A", "GroupTestName", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0);
    assert(dsd_tg_policy_upsert_exact(state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST) == 0);

    dsd_call_snapshot call;
    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dsdneo_dmr_fid0_label") == 0);
    (void)run_header(opts, state, flco, 0x00U, 0x00U, target, 0x456U, &call);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, out_size) == 0);
    free_state(state);
    free(opts);
}

/* Target 0 names no party, so neither list labels it; a nonzero target keeps its label. */
static void
target_zero_prints_no_label(void) {
    char out[2048];

    // Private voice (FLCO 0x03): the source list row covering 0 does not name target 0.
    labelled_header_print(0x03U, 0U, out, sizeof out);
    assert(strstr(out, "TGT=0 ") != NULL);
    assert(strstr(out, "RadioRangeName") == NULL);
    labelled_header_print(0x03U, 0x123U, out, sizeof out);
    assert(strstr(out, "[RadioRangeName]") != NULL);

    // Group voice (FLCO 0x00): the group list's 0 row does not name target 0.
    labelled_header_print(0x00U, 0U, out, sizeof out);
    assert(strstr(out, "TGT=0 ") != NULL);
    assert(strstr(out, "GroupZeroName") == NULL);
    labelled_header_print(0x00U, 0x123U, out, sizeof out);
    assert(strstr(out, "[GroupTestName]") != NULL);
}

int
main(void) {
    fid0_flco_01_opens_no_call();
    fid0_flco_00_opens_group();
    fid0_flco_03_opens_unit();
    opens_voice_call_table();
    kenwood_sc_opens_standard_call();
    ras_relaxed_lc_does_not_brand_xpt();
    xpt_alert_labels();
    ras_relaxed_csbk_does_not_brand_xpt();
    fid0_non_voice_lc_leaves_privacy_and_hold();
    fid0_non_voice_lc_prints_no_service_options();
    motorola_non_voice_lc_keeps_the_call();
    motorola_non_voice_lc_before_the_call();
    motorola_non_voice_lc_holds_no_channel();
    motorola_non_voice_lc_prints_raw();
    fid08_flco_05_stays_private();
    failed_check_lc_prints_no_protected_label();
    target_zero_prints_no_label();
    printf("DMR FLCO FID 0 gate tests passed.\n");
    return 0;
}
