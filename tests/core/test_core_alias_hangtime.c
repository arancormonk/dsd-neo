// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Regression: Motorola P25 systems transmit the talker alias during hangtime,
 * after the transmission ended and with it the call epoch. The alias attach gate
 * must accept the retained ended epoch when the FQ-SUID source matches, or
 * every hangtime alias is deferred and lost (observed live: 21/21 CRC-valid
 * aliases dropped with "current call source mismatch").
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/dmr/dmr_utf8_text.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/receive_types.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

static int g_fail;

/* The GPS decoders' Cellocator path prints through the DMR text helper, which this core-only binary does not link. */
void
utf8_to_text(dsd_state* state, uint8_t wr, uint16_t len, const uint8_t* input) {
    (void)state;
    (void)wr;
    (void)len;
    (void)input;
}

static void
expect_true(const char* label, int got) {
    if (!got) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_fail = 1;
    }
}

static void
set_bits(uint8_t* bits, int start, int len, uint32_t value) {
    for (int i = 0; i < len; i++) {
        bits[start + i] = (uint8_t)((value >> (len - 1 - i)) & 1U);
    }
}

/* Build the post-CRC input handed to apx_embedded_alias_dump: the FQ-SUID
 * occupies bits 72..127 (WACN 20, SYSID 12, RID 24). */
static void
build_alias_input(uint8_t* input, size_t input_bits, uint32_t wacn, uint32_t sys, uint32_t rid) {
    DSD_MEMSET(input, 0, input_bits);
    set_bits(input, 72, 20, wacn);
    set_bits(input, 92, 12, sys);
    set_bits(input, 104, 24, rid);
}

/* Decoded alias characters live in the odd bytes of the decoded buffer. */
static uint16_t
build_alias_decoded(uint8_t* decoded, size_t decoded_sz, const char* text) {
    DSD_MEMSET(decoded, 0, decoded_sz);
    size_t len = strlen(text);
    for (size_t i = 0; i < len && (i * 2 + 1) < decoded_sz; i++) {
        decoded[(i * 2) + 1] = (uint8_t)text[i];
    }
    return (uint16_t)(len * 2);
}

static int
observe_call(dsd_state* state, uint64_t tg, uint64_t src, double observed_m, dsd_call_boundary boundary) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = tg,
        .policy_target_id = tg,
        .ota_source_id = src,
        .service_options = 0U,
        .has_service_metadata = 1U,
        .observed_m = observed_m,
    };
    return dsd_call_state_observe(state, &observation, boundary);
}

/* Harris Phase 1 alias block LCW: opcode (0x32..0x35) in bits 0..7, seven
 * payload characters starting at bit 16. */
static void
build_l3h_block(uint8_t* lcw, size_t lcw_bits, uint8_t opcode, const char payload[7]) {
    DSD_MEMSET(lcw, 0, lcw_bits);
    set_bits(lcw, 0, 8, opcode);
    for (int i = 0; i < 7; i++) {
        set_bits(lcw, 16 + (i * 8), 8, (uint8_t)payload[i]);
    }
}

static int
history_has_alias(const dsd_state* state, const char* needle) {
    for (int i = 0; i < 8; i++) {
        if (strstr(state->event_history_s[0].Event_History_Items[i].alias, needle) != NULL) {
            return 1;
        }
    }
    return 0;
}

/* A fresh state whose slot @p slot holds an open call of @p protocol, @p tg / @p src, its epoch opened on the event
   row: another protocol's call whose end never decoded (-fa, or a -Y step), which slot 0 keeps until the next call
   begins. */
static dsd_state*
foreign_call_fixture(dsd_opts* opts, int protocol, uint8_t slot, uint64_t tg, uint64_t src) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    Event_History_I* history = (Event_History_I*)calloc(2, sizeof(Event_History_I));
    if (!state || !history) {
        free(state);
        free(history);
        return NULL;
    }
    state->event_history_s = history;
    init_event_history(&state->event_history_s[0], 0, 255);
    init_event_history(&state->event_history_s[1], 0, 255);
    state->currentslot = slot;
    const dsd_call_observation observation = {
        .protocol = protocol,
        .slot = slot,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = tg,
        .policy_target_id = tg,
        .ota_source_id = src,
        .observed_m = 1.0,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    dsd_event_sync_slot(opts, state, slot);
    return state;
}

static void
free_fixture(dsd_state* state) {
    if (state) {
        Event_History_I* history = state->event_history_s;
        dsd_state_ext_free_all(state);
        free(history);
        free(state);
    }
}

/* Whether a radio alias was learned for @p id (the talkgroup policy's runtime alias rows). */
static int
alias_learned_for(dsd_state* state, uint32_t id) {
    dsd_tg_policy_lookup lookup;
    return dsd_tg_policy_lookup_id(state, id, &lookup) == 0 && lookup.match != DSD_TG_POLICY_MATCH_NONE;
}

/* Whether the open call's row (the staged row of @p slot) took an alias or a position. */
static int
call_row_took_detail(const dsd_state* state, uint8_t slot) {
    const Event_History* row = &state->event_history_s[slot].Event_History_Items[0];
    return row->alias[0] != '\0' || row->gps_s[0] != '\0';
}

/* An alias or a position decoded before its own protocol's call opened on the slot is that protocol's, never the open
   call of another protocol the slot still holds: that call's row takes nothing, whichever writer it comes from. */
static void
test_enrichment_skips_another_protocols_call(dsd_opts* opts) {
    uint8_t input[3200];
    uint8_t decoded[200];
    uint8_t bits[512];
    char label[96];

    /* P25 Motorola (APX) talker alias naming a radio whose ID an open DMR call happens to carry. */
    dsd_state* state = foreign_call_fixture(opts, DSD_SYNC_DMR_BS_VOICE_POS, 0U, 100U, 10976U);
    build_alias_input(input, sizeof(input), 0xBEE00, 0x4C9, 10976U);
    uint16_t num_bytes = build_alias_decoded(decoded, sizeof(decoded), "APXUNIT");
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("p25 apx alias leaves the dmr call's row alone", !call_row_took_detail(state, 0U));
    expect_true("p25 apx alias shows no alias for the dmr call", state->generic_talker_alias[0][0] == '\0');
    free_fixture(state);

    /* P25 Phase 2 Harris talker alias (it names no source: the slot's call is taken as its talker). */
    state = foreign_call_fixture(opts, DSD_SYNC_DMR_BS_VOICE_POS, 1U, 100U, 810001U);
    uint8_t l3h_msg[24];
    DSD_MEMSET(l3h_msg, 0, sizeof(l3h_msg));
    DSD_MEMCPY(l3h_msg + 4, "HARRIS1", 7);
    l3h_embedded_alias_decode(opts, state, 1U, 10, l3h_msg);
    expect_true("p25 harris alias leaves the dmr call's row alone", !call_row_took_detail(state, 1U));
    expect_true("p25 harris alias shows no alias for the dmr call", state->generic_talker_alias[1][0] == '\0');
    expect_true("p25 harris alias teaches the dmr radio no alias", !alias_learned_for(state, 810001U));
    free_fixture(state);

    /* P25 Tait talker alias (it names no source either). */
    state = foreign_call_fixture(opts, DSD_SYNC_NXDN_POS, 0U, 100U, 4242U);
    DSD_MEMSET(bits, 0, sizeof(bits));
    const char tait[] = "TAITUNIT";
    for (int i = 0; i < 8; i++) {
        set_bits(bits, 16 + (i * 7), 7, (uint32_t)tait[i]);
    }
    tait_iso7_embedded_alias_decode(opts, state, 0U, 8, bits);
    expect_true("p25 tait alias leaves the nxdn call's row alone", !call_row_took_detail(state, 0U));
    expect_true("p25 tait alias teaches the nxdn radio no alias", !alias_learned_for(state, 4242U));
    free_fixture(state);

    /* DMR talker alias, its voice LC not decoded yet, with a P25 call still open on the slot. */
    state = foreign_call_fixture(opts, DSD_SYNC_P25P1_POS, 0U, 100U, 3333U);
    DSD_MEMSET(state->dmr_pdu_sf[0], 0, sizeof(state->dmr_pdu_sf[0]));
    const char ta[] = "DMRUNIT7";
    for (int i = 0; i < 8; i++) {
        set_bits(state->dmr_pdu_sf[0], i * 8, 8, (uint32_t)ta[i]);
    }
    dmr_talker_alias_lc_decode(opts, state, 0U, 0U, 8U, 8U);
    expect_true("dmr talker alias leaves the p25 call's row alone", !call_row_took_detail(state, 0U));
    free_fixture(state);

    /* Positions: DMR embedded GPS and LIP, P25 Motorola and Harris GPS, NXDN GPS, DMR UDT NMEA. Each payload is a
       valid fix the feed admits (22.5 S 45 W, or 22.5 N for the P25 reports), decoded on its own protocol's carrier;
       the open call is another protocol's (with the source the report names, where it names one). */
    static const struct {
        const char* name;
        int call_protocol;
        int report_protocol;
        int writer;
    } gps[] = {
        {"dmr embedded gps", DSD_SYNC_P25P1_POS, DSD_SYNC_DMR_BS_VOICE_POS, 0},
        {"p25 apx gps", DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_P25P1_POS, 1},
        {"p25 harris gps", DSD_SYNC_NXDN_POS, DSD_SYNC_P25P1_POS, 2},
        {"nxdn gps", DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_NXDN_POS, 3},
        {"dmr lip report", DSD_SYNC_P25P1_POS, DSD_SYNC_DMR_BS_DATA_POS, 4},
        {"dmr udt nmea", DSD_SYNC_NXDN_POS, DSD_SYNC_DMR_BS_DATA_POS, 5},
    };

    for (size_t i = 0; i < sizeof(gps) / sizeof(gps[0]); i++) {
        const uint32_t src = 5555U;
        state = foreign_call_fixture(opts, gps[i].call_protocol, 0U, 100U, src);
        if (state == NULL || dsd_position_feed_start(state) != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s fixture\n", gps[i].name);
            g_fail = 1;
            free_fixture(state);
            continue;
        }
        state->synctype = gps[i].report_protocol;
        state->lastsynctype = gps[i].report_protocol;
        DSD_MEMSET(bits, 0, sizeof(bits));
        /* The P25 link-control reports as a checked message of the report's source would carry them, to the slot's
           ACTIVE call; the carried reports addressed from that source. */
        dsd_gps_report_ctx p25_ctx;
        DSD_MEMSET(&p25_ctx, 0, sizeof(p25_ctx));
        p25_ctx.source_id = src;
        p25_ctx.protocol = DSD_SYNC_P25P1_POS;
        p25_ctx.pos_verified = 1U;
        p25_ctx.source_verified = 1U;
        const dsd_gps_address addr = {src, 0U, 0U, 0U};
        /* L3Harris body: 22 30 N, 45 E, 02:00:00, heading 90.0, at rest, quality %01, 5 satellites. */
        static const uint8_t harris[14] = {0, 0, 30, 22, 0, 0, 0, 45, 0x1C, 0x20, 0x84, 0x00, 0x03, 0x15};
        switch (gps[i].writer) {
            case 0:
                /* Embedded GPS LC (FLCO 0x08): 20 m, 22.5 S, 45 W. */
                set_bits(bits, 2, 6, 0x08);
                set_bits(bits, 20, 3, 1);
                set_bits(bits, 23, 1, 1);
                set_bits(bits, 24, 24, 0xC00000);
                set_bits(bits, 48, 1, 1);
                set_bits(bits, 49, 23, 0x600000);
                dmr_embedded_gps(opts, state, bits);
                break;
            case 1:
                /* MFID $90 LCO $06: latitude magnitude 0x200000 (22.5 N), longitude magnitude 0x300000 (67.5 E). */
                set_bits(bits, 0, 8, 0x06);
                set_bits(bits, 8, 8, 0x90);
                set_bits(bits, 24, 24, 0x200000);
                set_bits(bits, 48, 24, 0x300000);
                (void)apx_embedded_gps(opts, state, bits, &p25_ctx);
                break;
            case 2: (void)nmea_harris(opts, state, harris, &p25_ctx); break;
            case 3:
                /* After the 0xFFFC marker: longitude and latitude DDDMM/DDMM, then the date. */
                set_bits(bits, 168 - 16, 16, 2230U);
                set_bits(bits, 200 - 16, 16, 1000U);
                set_bits(bits, 152 - 16, 7, 25U);
                set_bits(bits, 159 - 16, 4, 6U);
                set_bits(bits, 163 - 16, 5, 20U);
                nxdn_gps_report(opts, state, bits, sizeof(bits), src, NULL);
                break;
            case 4:
                /* LIP short location report: 22.5 S, 45 W. */
                set_bits(bits, 4, 1, 1);
                set_bits(bits, 5, 24, 0xC00000);
                set_bits(bits, 29, 1, 1);
                set_bits(bits, 30, 23, 0x600000);
                set_bits(bits, 68, 8, 32);
                lip_pdu_decoder(opts, state, bits, 76U, &addr);
                break;
            default:
                /* Long-form binary NMEA: 22 30 S, 45 W. */
                set_bits(bits, 3, 1, 1);
                set_bits(bits, 11, 7, 22);
                set_bits(bits, 18, 6, 30);
                set_bits(bits, 38, 8, 45);
                set_bits(bits, 66, 5, 11);
                set_bits(bits, 71, 6, 22);
                set_bits(bits, 77, 6, 33);
                nmea_iec_61162_1(opts, state, bits, NMEA_UDT_LONG_BITS, &addr, 2);
                break;
        }
        dsd_position_fix fix;
        dsd_position_feed_meta meta;
        DSD_SNPRINTF(label, sizeof(label), "%s is admitted", gps[i].name);
        expect_true(label, dsd_position_feed_copy_since(state, 0U, &fix, 1U, &meta) == 1);
        DSD_SNPRINTF(label, sizeof(label), "%s leaves the other protocol's call row alone", gps[i].name);
        const Event_History* row = &state->event_history_s[0].Event_History_Items[0];
        expect_true(label, row->gps_s[0] == '\0' && row->pos.valid == 0U);
        free_fixture(state);
    }
}

/* A fresh state whose slot 0 holds an open P25 Phase 2 call from a roaming radio: working address @p src (0: none), its
   home SUID 0xABCDE / 0x2A7 / 1234567 recorded on the call, as an extended voice user names it. */
static dsd_state*
roaming_call_fixture(dsd_opts* opts, uint64_t src) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    Event_History_I* history = (Event_History_I*)calloc(2, sizeof(Event_History_I));
    if (!state || !history) {
        free(state);
        free(history);
        abort();
    }
    state->event_history_s = history;
    init_event_history(&state->event_history_s[0], 0, 255);
    init_event_history(&state->event_history_s[1], 0, 255);
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 4660U,
        .policy_target_id = 4660U,
        .ota_source_id = src,
        .observed_m = 1.0,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    const dsd_call_source_home home = {
        .wacn = 0xABCDEU, .sysid = 0x2A7U, .unit = 1234567U, .source = (uint32_t)src, .valid = 1U};
    (void)dsd_call_state_note_source_home(state, 0U, DSD_SYNC_P25P2_POS, &home, NULL);
    dsd_call_snapshot call;
    if (src != 0U && dsd_call_state_get(state, 0U, &call) > 0) {
        /* The trunk state machine checked the working address (its #800 identity record, mirrored on the call). */
        (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, (uint32_t)src, 1,
                                                 dsd_state_reception_generation(state));
    }
    dsd_event_sync_slot(opts, state, 0U);
    return state;
}

/* A roaming radio's talker alias: Harris (no source in the alias) and Motorola (named by its home SUID) both show on
   its call, and neither is learned, since its home unit ID is not a radio of the system received. */
static void
test_roaming_radio_alias_is_shown_not_learned(dsd_opts* opts) {
    uint8_t input[3200];
    uint8_t decoded[200];

    dsd_state* state = roaming_call_fixture(opts, 0U);
    dsd_call_snapshot call;
    expect_true("roaming call open", dsd_call_state_get(state, 0U, &call) > 0 && call.ota_source_id == 0U);
    uint8_t l3h_msg[24];
    DSD_MEMSET(l3h_msg, 0, sizeof(l3h_msg));
    DSD_MEMCPY(l3h_msg + 4, "ROAMH01", 7);
    l3h_embedded_alias_decode(opts, state, 0U, 10, l3h_msg);
    expect_true("harris alias shows for a roaming radio", strstr(state->generic_talker_alias[0], "ROAMH01") != NULL);
    expect_true("harris alias reaches the roaming call's row", history_has_alias(state, "ROAMH01"));
    expect_true("harris alias is bound to the roaming call", state->generic_talker_alias_epoch[0] == call.epoch);
    expect_true("harris alias of a roaming radio is not learned", !alias_learned_for(state, 1234567U));
    free_fixture(state);

    state = roaming_call_fixture(opts, 0U);
    build_alias_input(input, sizeof(input), 0xABCDEU, 0x2A7U, 1234567U);
    uint16_t num_bytes = build_alias_decoded(decoded, sizeof(decoded), "APXROAM");
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("motorola alias shows for its home SUID", strstr(state->generic_talker_alias[0], "APXROAM") != NULL);
    expect_true("motorola alias of a roaming radio is not learned", !alias_learned_for(state, 1234567U));
    free_fixture(state);

    /* The same unit ID from another home names another radio. */
    state = roaming_call_fixture(opts, 0U);
    build_alias_input(input, sizeof(input), 0xABCDEU, 0x2A8U, 1234567U);
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("motorola alias of another home is deferred", state->generic_talker_alias[0][0] == '\0');
    free_fixture(state);

    /* A roaming radio with a working address (3002) still matches its alias by home SUID, learned for neither ID. */
    state = roaming_call_fixture(opts, 3002U);
    build_alias_input(input, sizeof(input), 0xABCDEU, 0x2A7U, 1234567U);
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("motorola alias matches a working-address roamer",
                strstr(state->generic_talker_alias[0], "APXROAM") != NULL);
    expect_true("roamer's home ID not learned", !alias_learned_for(state, 1234567U));
    expect_true("roamer's working address not learned", !alias_learned_for(state, 3002U));
    free_fixture(state);

    /* A bare unit number from another home is another radio, even when it equals the roamer's working address. */
    state = roaming_call_fixture(opts, 3002U);
    build_alias_input(input, sizeof(input), 0x12345U, 0x111U, 3002U);
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("motorola alias of another home's 3002 is deferred", state->generic_talker_alias[0][0] == '\0');
    expect_true("another home's 3002 not learned", !alias_learned_for(state, 3002U));
    free_fixture(state);

    /* The roamer named by its home alone, then another radio's abbreviated voice user (working address 3002) on the
       same call with no end decoded: 3002 talks now, so its alias matches and the roamer's no longer does. */
    state = roaming_call_fixture(opts, 0U);
    const dsd_call_observation abbreviated = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 4660U,
        .policy_target_id = 4660U,
        .ota_source_id = 3002U,
        .observed_m = 2.0,
    };
    expect_true("abbreviated voice user keeps the call",
                dsd_call_state_observe(state, &abbreviated, DSD_CALL_BOUNDARY_CONTINUE) == 0);
    int dropped = 0;
    expect_true("abbreviated voice user noted",
                dsd_call_state_note_source_address(state, 0U, DSD_SYNC_P25P2_POS, 3002U, &dropped) == 1);
    expect_true("abbreviated voice user drops the roamer's home", dropped == 1);
    build_alias_input(input, sizeof(input), 0xABCDEU, 0x2A7U, 1234567U);
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("motorola alias of the earlier roamer is deferred", state->generic_talker_alias[0][0] == '\0');
    build_alias_input(input, sizeof(input), 0xABCDEU, 0x2A7U, 3002U);
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("motorola alias of the radio talking now shows",
                strstr(state->generic_talker_alias[0], "APXROAM") != NULL);
    free_fixture(state);

    /* A local radio (working address = the alias's unit ID) is still learned. */
    state = roaming_call_fixture(opts, 1234567U);
    build_alias_input(input, sizeof(input), 0xABCDEU, 0x2A7U, 1234567U);
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("motorola alias of a local radio is learned", alias_learned_for(state, 1234567U));
    free_fixture(state);
}

/* A P25 alias is learned only for a source the trunk state machine checked under the reception now (its #800 identity
   record, mirrored on the call): a foreign home unit ID from a grant, an unchecked decode or a working address an
   addressless roamer replaced has no such verdict. Without one the Harris and Motorola aliases show and are not
   learned; with it they are; a verdict from another reception does not count. */
static void
test_alias_learned_only_for_a_checked_source(dsd_opts* opts) {
    uint8_t input[3200];
    uint8_t decoded[200];
    uint8_t l3h_msg[24];
    DSD_MEMSET(l3h_msg, 0, sizeof(l3h_msg));
    DSD_MEMCPY(l3h_msg + 4, "FOREIGN", 7);
    build_alias_input(input, sizeof(input), 0x12345U, 0x111U, 3001U);
    uint16_t num_bytes = build_alias_decoded(decoded, sizeof(decoded), "APXFRGN");

    for (int verdict = 0; verdict <= 2; verdict++) {
        dsd_state* state = foreign_call_fixture(opts, DSD_SYNC_P25P2_POS, 0U, 4660U, 3001U);
        if (!state) {
            abort();
        }
        dsd_call_snapshot call;
        (void)dsd_call_state_get(state, 0U, &call);
        if (verdict != 0) {
            /* 1: checked now; 2: checked under an earlier reception. */
            (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, 3001U, 1,
                                                     dsd_state_reception_generation(state));
            if (verdict == 2) {
                state->rx_id.epoch++;
            }
        }
        l3h_embedded_alias_decode(opts, state, 0U, 10, l3h_msg);
        expect_true("harris alias shows", strstr(state->generic_talker_alias[0], "FOREIGN") != NULL);
        dsd_p25_l3h_alias_talker_named(opts, state, 0U, 3001U);
        expect_true(verdict == 1 ? "harris alias of a checked source learned"
                                 : "harris alias without a verdict not learned",
                    alias_learned_for(state, 3001U) == (verdict == 1));
        free_fixture(state);

        state = foreign_call_fixture(opts, DSD_SYNC_P25P2_POS, 0U, 4660U, 3001U);
        if (!state) {
            abort();
        }
        (void)dsd_call_state_get(state, 0U, &call);
        if (verdict != 0) {
            (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, 3001U, 1,
                                                     dsd_state_reception_generation(state));
            if (verdict == 2) {
                state->rx_id.epoch++;
            }
        }
        apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
        expect_true("motorola alias shows", strstr(state->generic_talker_alias[0], "APXFRGN") != NULL);
        expect_true(verdict == 1 ? "motorola alias of a checked source learned"
                                 : "motorola alias without a verdict not learned",
                    alias_learned_for(state, 3001U) == (verdict == 1));
        free_fixture(state);
    }
}

/* The P25 history line of a roaming radio with no working address names it by its home identity, for display only:
   the row's source fields stay those of a call with no source. */
static void
test_roaming_radio_row_source(dsd_opts* opts) {
    dsd_state* state = roaming_call_fixture(opts, 0U);
    const Event_History* row = &state->event_history_s[0].Event_History_Items[0];
    expect_true("roaming row names the home identity", strstr(row->event_string, "SRC: 1234567@2A7;") != NULL);
    expect_true("roaming row keeps no source id", row->source_id == 0U);
    expect_true("roaming row keeps no source text", row->src_str[0] == '\0');
    free_fixture(state);
    state = roaming_call_fixture(opts, 3002U);
    expect_true("working address row keeps the number",
                strstr(state->event_history_s[0].Event_History_Items[0].event_string, "SRC: 00003002;") != NULL);
    free_fixture(state);
}

/* ---- Whose an L3Harris alias is (issue #1102): the alias names no radio ------------------------------------- */

enum { L3H_TG = 2101, L3H_A = 810001, L3H_B = 810002 };

/* An open Phase 2 call of radio @p src whose source the trunk state machine checked. */
static dsd_state*
l3h_call_fixture(dsd_opts* opts, int protocol, uint32_t src) {
    dsd_state* state = foreign_call_fixture(opts, protocol, 0U, L3H_TG, src);
    if (!state) {
        abort();
    }
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, src, 1, dsd_state_reception_generation(state));
    return state;
}

static void
l3h_next_call(dsd_opts* opts, dsd_state* state, uint32_t src, double at) {
    (void)observe_call(state, L3H_TG, src, at, DSD_CALL_BOUNDARY_BEGIN);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, src, 1, dsd_state_reception_generation(state));
    dsd_event_sync_slot(opts, state, 0U);
}

/* A whole Phase 2 alias of up to 20 characters. */
static void
l3h_hear(dsd_opts* opts, dsd_state* state, const char* text) {
    uint8_t msg[24];
    DSD_MEMSET(msg, 0, sizeof msg);
    DSD_MEMCPY(msg + 4, text, strlen(text));
    l3h_embedded_alias_decode(opts, state, 0U, (int16_t)(3U + strlen(text)), msg);
}

static void
l3h_hear_block(dsd_opts* opts, dsd_state* state, uint8_t opcode, const char* text) {
    uint8_t lcw[72];
    build_l3h_block(lcw, sizeof(lcw), opcode, text);
    l3h_embedded_alias_blocks_phase1(opts, state, 0U, lcw);
}

static int
l3h_shows(const dsd_state* state, const char* text) {
    return strcmp(state->generic_talker_alias[0], text) == 0
           && strcmp(state->event_history_s[0].Event_History_Items[0].alias, text) == 0;
}

static int
l3h_learned(dsd_state* state, uint32_t id, const char* name) {
    dsd_tg_policy_lookup lookup;
    const int found = dsd_tg_policy_lookup_id(state, id, &lookup) == 0 && lookup.match != DSD_TG_POLICY_MATCH_NONE;
    return name == NULL ? !found : (found && strcmp(lookup.entry.name, name) == 0);
}

/* The next talker's alias on a call nothing ended: as recorded from a site (the radio's alias, the radio named, then a
 * console's alias just before the END), and with the call's end lost. */
static void
test_l3h_next_talkers_alias_leaves_the_call(dsd_opts* opts) {
    dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
    l3h_hear(opts, state, "PORT 03");
    expect_true("an alias shows at once", l3h_shows(state, "PORT 03"));
    expect_true("an alias is not learned before its talker is named", l3h_learned(state, L3H_A, NULL));
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    expect_true("naming the talker learns the alias heard before", l3h_learned(state, L3H_A, "PORT 03"));
    l3h_hear(opts, state, "CONSOLE");
    expect_true("another talker's alias does not replace the talker's", l3h_shows(state, "PORT 03"));
    expect_true("another talker's alias does not rename the radio", l3h_learned(state, L3H_A, "PORT 03"));
    l3h_hear(opts, state, "PORT 03");
    expect_true("the talker's alias stays", l3h_shows(state, "PORT 03"));
    l3h_next_call(opts, state, L3H_B, 6.0);
    l3h_hear(opts, state, "CONSOLE");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_B);
    expect_true("the next call takes its own talker's alias",
                l3h_shows(state, "CONSOLE") && l3h_learned(state, L3H_B, "CONSOLE"));
    expect_true("the first radio keeps its name", l3h_learned(state, L3H_A, "PORT 03"));
    free_fixture(state);

    /* The first radio's own alias was never heard, or never confirmed: the wrong one may show, and is not learned. */
    for (int own_heard = 0; own_heard <= 1; own_heard++) {
        state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
        if (own_heard) {
            l3h_hear(opts, state, "PORT 03");
        }
        l3h_hear(opts, state, "CONSOLE");
        l3h_hear(opts, state, "CONSOLE");
        l3h_next_call(opts, state, L3H_B, 6.0);
        dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_B);
        expect_true("an alias heard on another call is nobody's",
                    l3h_learned(state, L3H_A, NULL) && l3h_learned(state, L3H_B, NULL));
        free_fixture(state);
    }

    /* A first alias that was wrong gives way to the talker's. */
    state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
    l3h_hear(opts, state, "EARLIER");
    l3h_hear(opts, state, "PORT 03");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    expect_true("the last alias before the naming is the talker's",
                l3h_shows(state, "PORT 03") && l3h_learned(state, L3H_A, "PORT 03"));
    free_fixture(state);
}

/* An alias that may not be learned still supersedes the one that waits, and neither a call the policy has not judged yet
 * nor a repeat heard while it was withheld teaches anything. */
static void
test_l3h_alias_waits_only_while_it_is_the_last(dsd_opts* opts) {
    dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    l3h_hear(opts, state, "EARLIER");
    (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, 0U, 0, dsd_state_reception_generation(state));
    l3h_hear(opts, state, "PORT 03");
    (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, L3H_A, 1, dsd_state_reception_generation(state));
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    expect_true("a superseded alias is not learned", l3h_learned(state, L3H_A, NULL) && l3h_shows(state, "PORT 03"));
    free_fixture(state);

    char error[160];
    if (dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_NAC, 1, "293", "", "", error, sizeof error) != 0) {
        abort();
    }
    state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
    state->p2_cc = 0x293;
    state->p2_proven_nac = -1;
    l3h_next_call(opts, state, L3H_B, 6.0);
    (void)observe_call(state, L3H_TG, L3H_A, 9.0, DSD_CALL_BOUNDARY_BEGIN); /* no event sync has judged it */
    (void)dsd_call_state_get(state, 0U, &call);
    (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, L3H_A, 1, dsd_state_reception_generation(state));
    expect_true("the new call has no verdict yet", !dsd_call_snapshot_withheld(&call));
    l3h_hear(opts, state, "CONSOLE");
    state->p2_cc_verified = 1;
    state->p2_proven_nac = 0x293;
    dsd_call_state_refresh_receive(opts, state, 0U);
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    expect_true("an alias heard before the call was judged is not learned", l3h_learned(state, L3H_A, NULL));
    free_fixture(state);
    if (dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_NAC, 0, "", "", "", error, sizeof error) != 0) {
        abort();
    }

    /* The repeat of a confirmed alias, its talker withdrawn from the set: shown, and not learned again. */
    state = l3h_call_fixture(opts, DSD_SYNC_P25P1_POS, L3H_A);
    static const char* const own[4] = {"RADIO10", "1      ", "RADIO10", "1      "};
    for (int round = 0; round <= 1; round++) {
        if (round == 1) {
            (void)dsd_tg_policy_clear(state);
        }
        for (uint8_t i = 0; i < 4U; i++) {
            l3h_hear_block(opts, state, (uint8_t)(0x32U + i), own[i]);
            if (round == 0) {
                dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
            } else {
                state->p25_l3h_alias_phase1[0].named = -1;
            }
        }
        expect_true("the repeat shows", l3h_shows(state, "RADIO101"));
        expect_true(round ? "a set marked nobody's teaches nothing" : "the first one is learned",
                    l3h_learned(state, L3H_A, round ? NULL : "RADIO101"));
    }
    free_fixture(state);
}

/* What does not make a heard alias the talker's, and what ends the talker's hold on the call. */
static void
test_l3h_alias_needs_its_talker_named(dsd_opts* opts) {
    for (int k = 0; k < 6; k++) {
        static const char* const tags[] = {"another source", "no source",    "another reception",
                                           "a lost carrier", "a withdrawal", "an unchecked source"};
        dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
        dsd_call_snapshot call;
        (void)dsd_call_state_get(state, 0U, &call);
        if (k == 5) {
            (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, 0U, 0,
                                                     dsd_state_reception_generation(state));
        }
        l3h_hear(opts, state, "PORT 03");
        switch (k) {
            case 0: dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_B); break;
            case 1: dsd_p25_l3h_alias_talker_named(opts, state, 0U, 0U); break;
            case 2: state->rx_id.epoch++; break;
            case 3: dsd_p25_l3h_alias_break(state, 0U); break;
            case 4: dsd_p25_l3h_alias_forget_talker(state, 0U); break;
            default: break;
        }
        (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, L3H_A, 1,
                                                 dsd_state_reception_generation(state));
        dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
        expect_true(tags[k], l3h_learned(state, L3H_A, NULL));
        l3h_hear(opts, state, "PORT 03");
        dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
        expect_true("the alias heard again is learned", l3h_learned(state, L3H_A, "PORT 03"));
        free_fixture(state);
    }

    dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
    l3h_hear(opts, state, "PORT 03");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    uint8_t blank[24];
    DSD_MEMSET(blank, 0, sizeof blank);
    l3h_embedded_alias_decode(opts, state, 0U, 10, blank);
    l3h_hear(opts, state, "       ");
    expect_true("a blank alias takes nothing away", l3h_shows(state, "PORT 03"));
    dsd_p25_l3h_alias_forget_talker(state, 0U);
    l3h_hear(opts, state, "CONSOLE");
    expect_true("a withdrawn talker's alias gives way", l3h_shows(state, "CONSOLE"));
    free_fixture(state);

    /* A sync loss takes the live alias and the verdict; the call taken up again still has its talker's alias. */
    state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
    l3h_hear(opts, state, "PORT 3");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    (void)dsd_call_state_end_ex(state, 0U, 1.2, DSD_CALL_END_SYNC_LOSS);
    dsd_event_sync_slot(opts, state, 0U);
    state->generic_talker_alias[0][0] = '\0';
    dsd_p25_l3h_alias_break(state, 0U);
    dsd_call_snapshot before;
    dsd_call_snapshot after;
    (void)dsd_call_state_get(state, 0U, &before);
    (void)observe_call(state, L3H_TG, L3H_A, 1.5, DSD_CALL_BOUNDARY_CONTINUE);
    (void)dsd_call_state_get(state, 0U, &after);
    dsd_event_sync_slot(opts, state, 0U);
    expect_true("the call was taken up again",
                after.epoch != before.epoch
                    && dsd_call_snapshot_transmission(&after) == dsd_call_snapshot_transmission(&before));
    l3h_hear(opts, state, "LONG CONSOLE");
    expect_true("another alias does not take a call taken up again", !history_has_alias(state, "LONG CONSOLE"));
    l3h_hear(opts, state, "PORT 3");
    expect_true("the talker's alias shows again", l3h_shows(state, "PORT 3"));
    free_fixture(state);
}

/* Phase 1: the alias in four blocks, the talker named between them. */
static void
test_l3h_phase1_alias_of_the_talker(dsd_opts* opts) {
    dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P1_POS, L3H_A);
    l3h_hear_block(opts, state, 0x32U, "ENGINE ");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    l3h_hear_block(opts, state, 0x33U, "51     ");
    expect_true("a partial alias shows", l3h_shows(state, "ENGINE51"));
    l3h_hear_block(opts, state, 0x34U, "STATION");
    l3h_hear_block(opts, state, 0x35U, "9      ");
    expect_true("an alias its talker was named in is learned when whole",
                l3h_shows(state, "ENGINE51STATION9") && l3h_learned(state, L3H_A, "ENGINE51STATION9"));
    l3h_hear_block(opts, state, 0x32U, "ENGINE ");
    l3h_hear_block(opts, state, 0x33U, "51     ");
    expect_true("its repeat does not shorten it", l3h_shows(state, "ENGINE51STATION9"));
    l3h_hear_block(opts, state, 0x35U, "9      ");
    expect_true("a repeat with a block missing changes nothing", l3h_shows(state, "ENGINE51STATION9"));
    state->generic_talker_alias[0][0] = '\0';
    dsd_p25_l3h_alias_break(state, 0U);
    l3h_hear_block(opts, state, 0x32U, "ENGINE ");
    l3h_hear_block(opts, state, 0x33U, "51     ");
    expect_true("its first blocks bring the alias back", l3h_shows(state, "ENGINE51STATION9"));
    l3h_hear_block(opts, state, 0x32U, "DISPATC");
    l3h_hear_block(opts, state, 0x33U, "H      ");
    expect_true("another talker's first blocks do not show", l3h_shows(state, "ENGINE51STATION9"));
    free_fixture(state);

    /* A set no voice user came into is shown, and the next one is learned. */
    state = l3h_call_fixture(opts, DSD_SYNC_P25P1_POS, L3H_A);
    static const char* const parts[4] = {"ENGINE ", "51     ", "STATION", "9      "};
    for (int round = 0; round <= 1; round++) {
        for (uint8_t i = 0; i < 4U; i++) {
            l3h_hear_block(opts, state, (uint8_t)(0x32U + i), parts[i]);
            if (round == 1) {
                dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
            }
        }
        expect_true("a whole alias shows", l3h_shows(state, "ENGINE51STATION9"));
        dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
        expect_true(round ? "one the talker was named in is learned" : "one nobody was named in is not learned",
                    l3h_learned(state, L3H_A, round ? "ENGINE51STATION9" : NULL));
    }
    free_fixture(state);
}

/* Blocks of two transmissions make no alias, though both name one source and group (issue #1102). */
static void
test_l3h_phase1_blocks_stay_in_their_transmission(dsd_opts* opts) {
    dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P1_POS, L3H_A);
    l3h_hear_block(opts, state, 0x32U, "FIRST  ");
    (void)dsd_call_state_end_ex(state, 0U, 2.0, DSD_CALL_END_TERMINATOR);
    dsd_event_sync_slot(opts, state, 0U);
    l3h_next_call(opts, state, L3H_A, 6.0);
    l3h_hear_block(opts, state, 0x33U, "SECOND ");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    l3h_hear_block(opts, state, 0x34U, "THIRD  ");
    l3h_hear_block(opts, state, 0x35U, "FOURTH ");
    expect_true("no alias of two transmissions shows", !history_has_alias(state, "SECOND"));
    expect_true("no alias of two transmissions is learned", l3h_learned(state, L3H_A, NULL));

    /* A block 0 that came while only the ended call was held joins the call that opens then, and only that one. */
    (void)dsd_call_state_end_ex(state, 0U, 7.0, DSD_CALL_END_TERMINATOR);
    dsd_event_sync_slot(opts, state, 0U);
    l3h_hear_block(opts, state, 0x32U, "LATE   ");
    l3h_next_call(opts, state, L3H_A, 12.0);
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    (void)dsd_call_state_end_ex(state, 0U, 13.0, DSD_CALL_END_TERMINATOR);
    dsd_event_sync_slot(opts, state, 0U);
    l3h_next_call(opts, state, L3H_A, 18.0);
    l3h_hear_block(opts, state, 0x33U, "WRONG  ");
    expect_true("a set its call claimed stays with that call", !history_has_alias(state, "LATEWRONG"));
    (void)dsd_call_state_end_ex(state, 0U, 19.0, DSD_CALL_END_TERMINATOR);
    dsd_event_sync_slot(opts, state, 0U);
    l3h_hear_block(opts, state, 0x32U, "LATE   ");
    l3h_next_call(opts, state, L3H_A, 24.0);
    l3h_hear_block(opts, state, 0x33U, "ENTRY  ");
    expect_true("a late entry's alias still shows", l3h_shows(state, "LATEENTRY"));
    free_fixture(state);
}

/* Phase 1 blocks teach an alias only when the whole set and the voice user in it are one talker's. */
static void
test_l3h_phase1_blocks_of_one_talker(dsd_opts* opts) {
    dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P1_POS, L3H_A);
    static const char* const old_alias[4] = {"OLDALIA", "S      ", "       ", "       "};
    for (uint8_t i = 0; i < 4U; i++) {
        l3h_hear_block(opts, state, (uint8_t)(0x32U + i), old_alias[i]);
    }
    expect_true("an unconfirmed alias shows", l3h_shows(state, "OLDALIAS"));
    l3h_hear_block(opts, state, 0x32U, "RADIO10");
    l3h_hear_block(opts, state, 0x33U, "1      ");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    expect_true("a superseded alias is not learned", l3h_learned(state, L3H_A, NULL) && l3h_shows(state, "RADIO101"));
    l3h_hear_block(opts, state, 0x34U, "       ");
    l3h_hear_block(opts, state, 0x35U, "       ");
    expect_true("the alias named in between is learned", l3h_learned(state, L3H_A, "RADIO101"));
    free_fixture(state);

    state = l3h_call_fixture(opts, DSD_SYNC_P25P1_POS, L3H_A);
    l3h_hear_block(opts, state, 0x32U, "RADIO10");
    l3h_hear_block(opts, state, 0x33U, "1      ");
    dsd_p25_l3h_alias_forget_talker(state, 0U);
    l3h_hear_block(opts, state, 0x34U, "CONSOLE");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    l3h_hear_block(opts, state, 0x35U, "9      ");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    expect_true("an alias its talker was withdrawn in is not learned", l3h_learned(state, L3H_A, NULL));
    static const char* const own[4] = {"RADIO10", "1      ", "RADIO10", "1      "};
    /* Nor one that began while the call only showed its source, or one that spans two receptions. */
    for (int k = 0; k <= 1; k++) {
        dsd_call_snapshot call;
        (void)dsd_call_state_get(state, 0U, &call);
        if (k == 0) {
            (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, 0U, 0,
                                                     dsd_state_reception_generation(state));
        }
        for (uint8_t i = 0; i < 4U; i++) {
            l3h_hear_block(opts, state, (uint8_t)(0x32U + i), i == 0U ? "CONSOLE" : "       ");
            if (i == 0U) {
                state->rx_id.epoch += (uint32_t)k;
                (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, L3H_A, 1,
                                                         dsd_state_reception_generation(state));
            }
            dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
        }
        expect_true(k ? "a set of two receptions is not learned" : "a set begun with no checked talker is not learned",
                    l3h_learned(state, L3H_A, NULL));
    }
    for (uint8_t i = 0; i < 4U; i++) {
        l3h_hear_block(opts, state, (uint8_t)(0x32U + i), own[i]);
        dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    }
    expect_true("the talker's own alias after it is",
                l3h_shows(state, "RADIO101") && l3h_learned(state, L3H_A, "RADIO101"));
    free_fixture(state);

    /* A block 0 heard while A's ended call was held may be B's: B named drops it, and with nobody named it can show on
       A's next call but is never learned. */
    for (int named = 0; named <= 1; named++) {
        state = l3h_call_fixture(opts, DSD_SYNC_P25P1_POS, L3H_A);
        (void)dsd_call_state_end_ex(state, 0U, 2.0, DSD_CALL_END_TERMINATOR);
        dsd_event_sync_slot(opts, state, 0U);
        l3h_hear_block(opts, state, 0x32U, "CONSOLE");
        if (named) {
            l3h_next_call(opts, state, L3H_B, 7.0);
            dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_B);
            (void)dsd_call_state_end_ex(state, 0U, 8.0, DSD_CALL_END_TERMINATOR);
            dsd_event_sync_slot(opts, state, 0U);
        }
        l3h_next_call(opts, state, L3H_A, 13.0);
        dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
        l3h_hear_block(opts, state, 0x33U, "1      ");
        l3h_hear_block(opts, state, 0x34U, "       ");
        l3h_hear_block(opts, state, 0x35U, "       ");
        expect_true("a block 0 from before the call teaches nothing", l3h_learned(state, L3H_A, NULL));
        expect_true("another radio's block 0 goes when it is named", !named || !history_has_alias(state, "CONSOLE"));
        free_fixture(state);
    }
}

/* A call the receive policy checks teaches no alias, and one heard then is not held against the talker's own once the
 * call is admitted. */
static void
test_l3h_withheld_call_teaches_nothing(dsd_opts* opts) {
    char error[160];
    if (dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_NAC, 1, "293", "", "", error, sizeof error) != 0) {
        abort();
    }
    dsd_state* state = l3h_call_fixture(opts, DSD_SYNC_P25P2_POS, L3H_A);
    state->p2_cc = 0x293;
    state->p2_proven_nac = -1;
    dsd_call_state_refresh_receive(opts, state, 0U);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    expect_true("the call is being checked", call.receive_verdict == DSD_RECEIVE_CHECKING);
    l3h_hear(opts, state, "CONSOLE");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    uint8_t input[3200];
    uint8_t decoded[200];
    build_alias_input(input, sizeof(input), 0x12345U, 0x111U, L3H_A);
    const uint16_t num_bytes = build_alias_decoded(decoded, sizeof(decoded), "APX UNIT");
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    uint8_t tait[72];
    DSD_MEMSET(tait, 0, sizeof tait);
    for (int i = 0; i < 8; i++) {
        set_bits(tait, 16 + (i * 7), 7, (uint8_t)"TAITUNIT"[i]);
    }
    tait_iso7_embedded_alias_decode(opts, state, 0U, 8, tait);
    expect_true("a withheld call teaches no alias", l3h_learned(state, L3H_A, NULL));
    l3h_hear_block(opts, state, 0x32U, "REJECTE");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    l3h_hear_block(opts, state, 0x33U, "D      ");
    state->p2_cc_verified = 1;
    state->p2_proven_nac = 0x293;
    dsd_call_state_refresh_receive(opts, state, 0U);
    (void)dsd_call_state_note_source_verdict(state, 0U, call.epoch, L3H_A, 1, dsd_state_reception_generation(state));
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    l3h_hear_block(opts, state, 0x34U, "       ");
    l3h_hear_block(opts, state, 0x35U, "       ");
    expect_true("blocks heard while withheld teach nothing later", l3h_learned(state, L3H_A, NULL));
    l3h_hear(opts, state, "PORT 03");
    dsd_p25_l3h_alias_talker_named(opts, state, 0U, L3H_A);
    expect_true("the admitted call takes its talker's alias",
                state->generic_talker_alias[0][0] == 'P' && l3h_learned(state, L3H_A, "PORT 03"));
    free_fixture(state);
    if (dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_NAC, 0, "", "", "", error, sizeof error) != 0) {
        abort();
    }
}

int
main(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    Event_History_I* history = (Event_History_I*)calloc(2, sizeof(Event_History_I));
    if (!opts || !state || !history) {
        DSD_FPRINTF(stderr, "FAIL: allocation\n");
        free(history);
        free(state);
        free(opts);
        return 1;
    }
    state->event_history_s = history;
    init_event_history(&state->event_history_s[0], 0, 255);
    init_event_history(&state->event_history_s[1], 0, 255);

    const uint32_t wacn = 0xBEE00;
    const uint32_t sys = 0x4C9;
    const uint32_t rid = 10976;
    const uint64_t tg = 5204;

    uint8_t input[3200];
    uint8_t decoded[200];

    /* Sanity: alias during the active call attaches. */
    expect_true("observe begins epoch", observe_call(state, tg, rid, 1.0, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_event_sync_slot(opts, state, 0U);
    build_alias_input(input, sizeof(input), wacn, sys, rid);
    uint16_t num_bytes = build_alias_decoded(decoded, sizeof(decoded), "ACTIVE1");
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("active-call alias attaches", strstr(state->generic_talker_alias[0], "ACTIVE1") != NULL);

    /* Regression: Motorola hangtime alias arrives after the epoch ended. */
    expect_true("end call", dsd_call_state_end_ex(state, 0U, 2.0, DSD_CALL_END_TERMINATOR) > 0);
    dsd_event_sync_slot(opts, state, 0U);
    state->generic_talker_alias[0][0] = '\0';
    num_bytes = build_alias_decoded(decoded, sizeof(decoded), "HANGTIME");
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("hangtime alias attaches to retained ended call",
                strstr(state->generic_talker_alias[0], "HANGTIME") != NULL);
    expect_true("hangtime alias reaches event history", history_has_alias(state, "HANGTIME"));

    /* A hangtime alias for a different radio must not attach. */
    state->generic_talker_alias[0][0] = '\0';
    build_alias_input(input, sizeof(input), wacn, sys, rid + 1U);
    num_bytes = build_alias_decoded(decoded, sizeof(decoded), "WRONGRID");
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("mismatched source is still deferred", state->generic_talker_alias[0][0] == '\0');
    expect_true("mismatched source never reaches history", !history_has_alias(state, "WRONGRID"));

    /* Once a new call begins with a different source, the stale alias must not attach. */
    expect_true("next call begins", observe_call(state, tg, rid + 2U, 3.0, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_event_sync_slot(opts, state, 0U);
    state->generic_talker_alias[0][0] = '\0';
    build_alias_input(input, sizeof(input), wacn, sys, rid);
    num_bytes = build_alias_decoded(decoded, sizeof(decoded), "STALE999");
    apx_embedded_alias_dump(opts, state, 0U, num_bytes, input, decoded);
    expect_true("stale alias does not attach to the next call", state->generic_talker_alias[0][0] == '\0');

    /* Harris Phase 1: alias blocks that straddle the end of the transmission
     * must finish assembling against the retained ended epoch. */
    const uint64_t l3h_src = 810001;
    uint8_t lcw[72];
    expect_true("harris call begins", observe_call(state, tg, l3h_src, 4.0, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_event_sync_slot(opts, state, 0U);
    state->generic_talker_alias[0][0] = '\0';
    build_l3h_block(lcw, sizeof(lcw), 0x32U, "ENGINE ");
    l3h_embedded_alias_blocks_phase1(opts, state, 0U, lcw);
    build_l3h_block(lcw, sizeof(lcw), 0x33U, "51     ");
    l3h_embedded_alias_blocks_phase1(opts, state, 0U, lcw);
    expect_true("harris partial alias attaches while active",
                strstr(state->generic_talker_alias[0], "ENGINE51") != NULL);

    expect_true("harris call ends", dsd_call_state_end_ex(state, 0U, 5.0, DSD_CALL_END_TERMINATOR) > 0);
    dsd_event_sync_slot(opts, state, 0U);
    build_l3h_block(lcw, sizeof(lcw), 0x34U, "STATION");
    l3h_embedded_alias_blocks_phase1(opts, state, 0U, lcw);
    build_l3h_block(lcw, sizeof(lcw), 0x35U, "9      ");
    l3h_embedded_alias_blocks_phase1(opts, state, 0U, lcw);
    expect_true("harris alias completes during hangtime",
                strstr(state->generic_talker_alias[0], "ENGINE51STATION9") != NULL);
    expect_true("harris hangtime completion reaches event history", history_has_alias(state, "ENGINE51STATION9"));

    /* Regression: a phase-2 Harris alias (single self-contained MAC message, no
     * source in the payload) that arrives while only the retained ended epoch is
     * on the slot may belong to the *next* talker, whose grant has not been
     * observed yet. Attaching it would overwrite the ended call's history row
     * with the wrong alias (observed live as event-history rows carrying the
     * following call's alias). It must defer instead. */
    uint8_t l3h_msg[24];
    DSD_MEMSET(l3h_msg, 0, sizeof(l3h_msg));
    DSD_MEMCPY(l3h_msg + 4, "NEXTGUY", 7);
    state->generic_talker_alias[0][0] = '\0';
    l3h_embedded_alias_decode(opts, state, 0U, 10, l3h_msg);
    expect_true("phase-2 alias with no active call is deferred", state->generic_talker_alias[0][0] == '\0');
    expect_true("phase-2 alias never lands on the ended call's row", !history_has_alias(state, "NEXTGUY"));
    expect_true("ended harris call keeps its own alias", history_has_alias(state, "ENGINE51STATION9"));

    /* Once the next call is active, the repeated phase-2 alias attaches to it. */
    expect_true("phase-2 follow-on call begins",
                observe_call(state, tg, l3h_src + 1U, 6.0, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_event_sync_slot(opts, state, 0U);
    l3h_embedded_alias_decode(opts, state, 0U, 10, l3h_msg);
    expect_true("phase-2 alias attaches to the active call", strstr(state->generic_talker_alias[0], "NEXTGUY") != NULL);

    /* Regression: phase-1 fragments whose block 0 arrived after the epoch ended
     * carry no proof they belong to that epoch; the assembled alias must defer
     * rather than rewrite the ended call's row. */
    expect_true("phase-1 follow-on call ends", dsd_call_state_end_ex(state, 0U, 7.0, DSD_CALL_END_TERMINATOR) > 0);
    dsd_event_sync_slot(opts, state, 0U);
    state->generic_talker_alias[0][0] = '\0';
    build_l3h_block(lcw, sizeof(lcw), 0x32U, "LATCHED");
    l3h_embedded_alias_blocks_phase1(opts, state, 0U, lcw);
    build_l3h_block(lcw, sizeof(lcw), 0x33U, "WRONG  ");
    l3h_embedded_alias_blocks_phase1(opts, state, 0U, lcw);
    expect_true("phase-1 fragments started after end are deferred", state->generic_talker_alias[0][0] == '\0');
    expect_true("phase-1 late fragments never reach history", !history_has_alias(state, "LATCHEDWRONG"));

    dsd_state_ext_free_all(state);
    free(history);
    free(state);
    test_enrichment_skips_another_protocols_call(opts);
    test_roaming_radio_alias_is_shown_not_learned(opts);
    test_roaming_radio_row_source(opts);
    test_alias_learned_only_for_a_checked_source(opts);
    test_l3h_next_talkers_alias_leaves_the_call(opts);
    test_l3h_alias_needs_its_talker_named(opts);
    test_l3h_alias_waits_only_while_it_is_the_last(opts);
    test_l3h_phase1_alias_of_the_talker(opts);
    test_l3h_phase1_blocks_stay_in_their_transmission(opts);
    test_l3h_phase1_blocks_of_one_talker(opts);
    test_l3h_withheld_call_teaches_nothing(opts);
    free(opts);
    return g_fail;
}
