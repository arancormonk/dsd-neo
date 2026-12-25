// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
 * p25p2_xcch.c
 * Phase 2 SACCH/FACCH/LCCH Handling
 *
 * LWVMOBILE
 * 2022-09 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_lfsr.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25_xcch.h>
#include <dsd-neo/protocol/p25/p25p2_mac_parse.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include "../p25_heard_tg.h"
#include "../p25_trunk_sm_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/secret_redaction.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/trunk_tuning_hooks.h"
#include "p25p2_color_code.h"
#include "p25p2_frame_internal.h"
#include "p25p2_voice_home.h"

static int
p25p2_xcch_slot_valid(int slot) {
    return slot >= 0 && slot <= 1;
}

static void
p25p2_xcch_set_slot_audio_allowed(const dsd_opts* opts, dsd_state* state, int slot, int allow_audio) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    state->p25_p2_audio_allowed[slot] = (allow_audio != 0 && p25_crypto_audio_permitted(opts, state, slot)) ? 1 : 0;
}

static int
p25p2_xcch_slot_audio_allowed(const dsd_opts* opts, const dsd_state* state, int slot) {
    int alg = 0;

    if (!state || slot < 0 || slot > 1) {
        return 0;
    }

    if (slot == 0) {
        alg = state->payload_algid;
    } else {
        alg = state->payload_algidR;
    }

    return dsd_p25p2_decode_audio_allowed(opts, state, slot, alg);
}

static unsigned long long int
p25p2_xcch_build_mi(const unsigned long long int mac[24]) {
    return (mac[1] << 56) | (mac[2] << 48) | (mac[3] << 40) | (mac[4] << 32) | (mac[5] << 24) | (mac[6] << 16)
           | (mac[7] << 8) | (mac[8] << 0);
}

static uint32_t
p25p2_xcch_src_from_mac(const unsigned long long int mac[24]) {
    return (uint32_t)((mac[13] << 16) | (mac[14] << 8) | mac[15]);
}

static int
p25p2_xcch_tg_from_mac(const unsigned long long int mac[24]) {
    return (int)((mac[16] << 8) | mac[17]);
}

/* The color code a MAC_END_PTT names (TIA-102.BBAD-A Figure 14: octet 1's low nibble and octet 2). */
static int
p25p2_xcch_end_color_code(const unsigned long long int mac[24]) {
    return (int)(((mac[1] & 0x0FULL) << 8) | (mac[2] & 0xFFULL));
}

/* Whether the MAC_END_PTT @p mac comes from another system (p25p2_mac_color_code_foreign()): it is refused before it
   has any effect, and printed so. */
static int
p25p2_xcch_end_refused_as_foreign(const dsd_state* state, const unsigned long long int mac[24]) {
    if (!p25p2_mac_color_code_foreign(state, p25p2_xcch_end_color_code(mac))) {
        return 0;
    }
    DSD_FPRINTF(stderr, "(other system CC %03X) ", p25p2_xcch_end_color_code(mac));
    DSD_FPRINTF(stderr, "%s", KNRM);
    return 1;
}

static void
p25p2_xcch_ptt_signature(const unsigned long long int mac[24], uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES]) {
    for (int i = 0; i < P25_SM_PTT_SIGNATURE_BYTES; i++) {
        signature[i] = (uint8_t)(mac[i + 1] & 0xFFULL);
    }
}

static int
p25p2_xcch_extract_opcode(const int* payload) {
    return ((payload[0] & 1) << 2) | ((payload[1] & 1) << 1) | (payload[2] & 1);
}

static int
p25p2_xcch_extract_mac_offset(const int* payload) {
    return ((payload[3] & 1) << 2) | ((payload[4] & 1) << 1) | (payload[5] & 1);
}

static int
p25p2_xcch_extract_res(const int* payload) {
    return ((payload[6] & 1) << 1) | (payload[7] & 1);
}

static void
p25p2_xcch_unpack_mac_bits(const int* payload, int full_octets, int tail_start, unsigned long long int mac[24]) {
    int byte = 0;
    int k = 0;

    for (int j = 0; j < full_octets; j++) {
        for (int i = 0; i < 8; i++) {
            byte = (byte << 1) | (payload[k++] & 1);
        }
        mac[j] = (unsigned long long int)byte;
        byte = 0;
    }

    mac[full_octets] =
        (unsigned long long int)(((payload[tail_start] & 1) << 7) | ((payload[tail_start + 1] & 1) << 6)
                                 | ((payload[tail_start + 2] & 1) << 5) | ((payload[tail_start + 3] & 1) << 4));
}

static void
p25p2_xcch_print_payload_dump(const char* label, int mac_offset, int res, const unsigned long long int mac[24]) {
    DSD_FPRINTF(stderr, "\n %s OFFSET: %d RES: %d \n ", label, mac_offset, res);
    for (int i = 0; i < 24; i++) {
        if (i == 12) {
            DSD_FPRINTF(stderr, "\n ");
        }
        DSD_FPRINTF(stderr, "[%02llX]", mac[i]);
    }
}

static int
p25p2_xcch_get_slot_algid(const dsd_state* state, int slot) {
    return (slot == 0) ? state->payload_algid : state->payload_algidR;
}

static int
p25p2_xcch_get_slot_keyid(const dsd_state* state, int slot) {
    return (slot == 0) ? state->payload_keyid : state->payload_keyidR;
}

static unsigned long long int
p25p2_xcch_get_slot_mi(const dsd_state* state, int slot) {
    return (slot == 0) ? state->payload_miP : state->payload_miN;
}

static int
p25p2_xcch_get_slot_tg(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    if (!p25p2_xcch_slot_valid(slot) || dsd_call_state_get(state, (uint8_t)slot, &call) <= 0
        || (call.phase != DSD_CALL_PHASE_ACTIVE && call.phase != DSD_CALL_PHASE_ENDED)
        || call.ota_target_id > INT_MAX) {
        return 0;
    }
    return (int)call.ota_target_id;
}

static int
p25p2_xcch_get_slot_src(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    if (!p25p2_xcch_slot_valid(slot) || dsd_call_state_get(state, (uint8_t)slot, &call) <= 0
        || (call.phase != DSD_CALL_PHASE_ACTIVE && call.phase != DSD_CALL_PHASE_ENDED)
        || call.ota_source_id > INT_MAX) {
        return 0;
    }
    return (int)call.ota_source_id;
}

/* MAC_PTT and MAC_ACTIVE reach their handlers only after the PDU's CRC passed (process_SACCH_MAC_PDU(),
 * process_FACCH_MAC_PDU()), so the identity they decode from the MAC itself is checked provenance (spec 2.19). */
static int
p25p2_xcch_emit_checked_voice_start(dsd_opts* opts, dsd_state* state, p25_sm_event_t* ev) {
    ev->identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    return p25_sm_emit_voice_start(opts, state, ev);
}

static int
p25p2_xcch_emit_active(dsd_opts* opts, dsd_state* state, int type, int span, int slot,
                       const unsigned long long int mac[24]) {
    struct p25p2_mac_voice_identity identity;
    if (p25p2_mac_decode_voice_identity_span(type, span, mac, &identity) == 1) {
        p25_sm_event_t ev = identity.source_optional
                                ? p25_sm_ev_active_call_source_absent(slot, identity.tg, identity.dst,
                                                                      identity.is_group, identity.svc_bits)
                                : p25_sm_ev_active_call(slot, identity.tg, identity.dst, identity.src,
                                                        identity.is_group, identity.svc_bits);
        /* A talker named by a home SUID alone (Source Address 0) is no local radio: a source the call inherits loses its
           verdict (p25_sm_event_t::source_nonlocal). */
        ev.source_nonlocal = (uint8_t)(identity.home_valid && identity.src == 0);
        const int accepted = p25p2_xcch_emit_checked_voice_start(opts, state, &ev);
        /* The voice start may open the call after the voice-user pass named its home: the call it opened carries it, and
           only that call (one naming this voice user's target). A voice user that names a working address and no home
           takes away a home an earlier talker left on that call (p25p2_note_voice_home()). */
        const uint64_t named_target = (uint64_t)(uint32_t)(identity.is_group ? identity.tg : identity.dst);
        const uint32_t working =
            (!identity.source_optional && p25_source_id_is_subscriber((uint64_t)(uint32_t)identity.src))
                ? (uint32_t)identity.src
                : 0U;
        dsd_call_snapshot published;
        if (accepted && (identity.home_valid || working != 0U) && named_target != 0U
            && dsd_call_state_get(state, (uint8_t)slot, &published) > 0 && published.phase == DSD_CALL_PHASE_ACTIVE
            && published.ota_target_id == named_target) {
            const dsd_call_source_home home = {.wacn = identity.home_wacn,
                                               .unit = identity.home_unit,
                                               .source = working,
                                               .sysid = (uint16_t)identity.home_sysid,
                                               .valid = (uint8_t)(identity.home_valid != 0)};
            p25p2_note_voice_home(opts, state, slot, working, &home);
        }
        return accepted;
    }
    return p25_sm_emit_active(opts, state, slot);
}

/* The working address @p source a MAC_PTT named, once the call it started or continued on @p slot holds it: a home,
 * with its alias, that an earlier talker left on that call goes, as when a voice user names the address and no home
 * (p25p2_note_voice_home()). A PTT that names no radio leaves them. One naming another radio than the open call still
 * does published no call of its own (an individual PTT has no destination, and with trunking off nothing else gives
 * one): the call goes on with its address, but its talker is withdrawn, live position included
 * (p25_sm_withdraw_call_source()). So is it when the start was not @p accepted, which says nothing else of the call;
 * then a special address counts as another talker too (an accepted start told the trunk state machine itself). */
static void
p25p2_xcch_note_ptt_address(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint32_t source, int accepted) {
    dsd_call_snapshot call;
    if (source == 0U || dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_P25P2(call.protocol) || (accepted && !p25_source_id_is_subscriber(source))) {
        return;
    }
    if (call.ota_source_id == (uint64_t)source) {
        if (accepted) {
            p25p2_note_voice_home(opts, state, slot, source, NULL);
        }
    } else if (call.ota_target_id <= UINT32_MAX) {
        p25_sm_withdraw_call_source(state, slot, (uint32_t)call.ota_target_id, call.kind == DSD_CALL_KIND_GROUP_VOICE);
    }
}

/* MAC_PTT: the group address field and the source, with the raw octets that coalesce SACCH/FACCH retransmissions. The
 * call it started or continued is the slot's own transmission, whose group it proves (issue #903); group address 0
 * names an individual call (TIA-102.BBAC §7.3.1). */
static int
p25p2_xcch_emit_ptt(dsd_opts* opts, dsd_state* state, uint8_t slot, const unsigned long long int mac[24],
                    double observed_m, int facch) {
    const int tg = p25p2_xcch_tg_from_mac(mac);
    p25_sm_event_t ev = p25_sm_ev_ptt_call(slot, tg, 0, (int)p25p2_xcch_src_from_mac(mac), 1, P25_SM_SVC_UNKNOWN);
    p25p2_xcch_ptt_signature(mac, ev.ptt_signature);
    ev.ptt_signature_valid = observed_m > 0.0 ? 1 : 0;
    ev.observed_m = observed_m;
    ev.facch = facch ? 1 : 0;
    const int accepted = p25p2_xcch_emit_checked_voice_start(opts, state, &ev);
    p25p2_xcch_note_ptt_address(opts, state, slot, (uint32_t)ev.src, accepted);
    if (accepted && tg > 0) {
        p25p2_heard_tg_ptt(opts, state, slot, (uint32_t)tg);
    }
    return accepted;
}

static void
p25p2_xcch_set_slot_drop(dsd_state* state, int slot, int value) {
    if (slot == 0) {
        state->dropL = value;
    } else {
        state->dropR = value;
    }
}

static void
p25p2_xcch_set_slot_burst(dsd_state* state, int slot, int value) {
    if (slot == 0) {
        state->dmrburstL = value;
    } else {
        state->dmrburstR = value;
    }
}

static void
p25p2_xcch_close_slot_mbe_out(dsd_opts* opts, dsd_state* state, int slot) {
    dsd_mbe_out_close_protocol(opts, state, slot == 0 ? DSD_MBE_OUT_SLOT1 : DSD_MBE_OUT_SLOT2, DSD_SYNC_P25P2_POS);
}

static void
p25p2_xcch_handle_mac_hangtime_slot(dsd_opts* opts, dsd_state* state, int slot) {
    // The transmission is over: its playout stream closes and what it queued still plays (issue #651); its ESS-B
    // fragments speak for nothing that follows.
    dsd_p25p2_flush_partial_audio_slot(opts, state, slot);
    p25p2_ess_b_forget_slot(state, slot);
    p25p2_xcch_set_slot_burst(state, slot, 22);
    p25p2_xcch_close_slot_mbe_out(opts, state, slot);
}

static void
p25p2_xcch_blank_slot_call_string(const dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
}

static void
p25p2_xcch_clear_slot_idle_metadata(dsd_state* state, uint8_t slot, int clear_slot_ids) {
    if (!state || !p25p2_xcch_slot_valid(slot)) {
        return;
    }

    p25p2_xcch_blank_slot_call_string(state, slot);
    (void)clear_slot_ids;
    if (slot == 0) {
        state->dmr_so = 0;
    } else {
        state->dmr_soR = 0;
    }
}

static void
p25p2_xcch_clear_idle_metadata_if_stale(dsd_state* state, uint8_t slot, uint32_t idle_grant_seq, int clear_slot_ids) {
    if (!state || !p25p2_xcch_slot_valid(slot)) {
        return;
    }
    if (p25_sm_slot_grant_since(slot, idle_grant_seq)) {
        return;
    }

    p25p2_xcch_clear_slot_idle_metadata(state, slot, clear_slot_ids);
}

static void
p25p2_xcch_clear_slot_gps(dsd_state* state, int slot) {
    if (!state) {
        return;
    }
    if (slot == 0) {
        state->dmr_embedded_gps[0][0] = '\0';
        dsd_p25_live_position_clear(&state->p25_live_position[0]);
        state->dmr_lrrp_gps[0][0] = '\0';
    } else if (slot == 1) {
        state->dmr_embedded_gps[1][0] = '\0';
        dsd_p25_live_position_clear(&state->p25_live_position[1]);
        state->dmr_lrrp_gps[1][0] = '\0';
    }
}

static void
p25p2_xcch_set_slot_crypto_from_mac(dsd_opts* opts, dsd_state* state, int slot, const unsigned long long int mac[24]) {
    const int algid = (int)mac[10];
    const int keyid = (int)((mac[11] << 8) | mac[12]);
    const uint64_t mi = p25p2_xcch_build_mi(mac);
    (void)p25_crypto_resolve(opts, state, DSD_P25_CRYPTO_PHASE2, slot, algid, keyid, mi,
                             p25p2_xcch_get_slot_tg(state, slot));
}

static void
p25p2_xcch_log_slot_encryption(const dsd_opts* opts, dsd_state* state, int slot) {
    int algid = p25p2_xcch_get_slot_algid(state, slot);
    int keyid = p25p2_xcch_get_slot_keyid(state, slot);
    unsigned long long int mi = p25p2_xcch_get_slot_mi(state, slot);
    unsigned long long int key = (slot == 0) ? state->R : state->RR;

    if (algid == 0x80 || algid == 0x0) {
        return;
    }

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, "\n         ALG ID: 0x%02X", algid);
    DSD_FPRINTF(stderr, " KEY ID: 0x%04X", keyid);
    DSD_FPRINTF(stderr, " MI: 0x%016llX", mi);
    DSD_FPRINTF(stderr, " MPTT");

    if (key != 0 && algid == 0xAA) {
        char key_text[19];
        DSD_FPRINTF(stderr, " Key %s", dsd_secret_format_hex(key_text, sizeof key_text, opts->show_keys, key, 10U, 1));
    }
    if (key != 0 && algid == 0x81) {
        char key_text[19];
        DSD_FPRINTF(stderr, " Key %s", dsd_secret_format_hex(key_text, sizeof key_text, opts->show_keys, key, 16U, 1));
    }

    if ((algid == 0x84 || algid == 0x89) && state->aes_key_loaded[slot] == 1) {
        DSD_FPRINTF(stderr, "\n ");
        const unsigned long long segments[4] = {state->A1[slot], state->A2[slot], state->A3[slot], state->A4[slot]};
        char key_text[68];
        DSD_FPRINTF(stderr, "Key: %s ",
                    dsd_secret_format_u64_segments(key_text, sizeof key_text, opts->show_keys, segments,
                                                   (algid == 0x84) ? 4U : 2U));
    }

    if (algid == 0x84 || algid == 0x89) {
        p25_lfsr128_slot(state, slot);
    }
}

static void
p25p2_xcch_reset_ptt_slot_state(dsd_state* state, int slot) {
    state->fourv_counter[slot] = 0;
    p25p2_xcch_set_slot_drop(state, slot, 256);
}

// Both callers already dropped a PTT their voice-event emit rejected, so
// reaching here means MAC_PTT really is the last MAC PDU decoded for this slot.
// The burst hint records that fact and nothing more, so it is set unconditionally
// and up front: gating it on the audio decision (as the SACCH caller used to,
// while the FACCH caller always set it) left a slot whose audio was still
// waiting on crypto classification sitting on a stale or cleared hint, which
// every consumer then reads as "not in a call". Downstream teardown -- lockout,
// policy reject -- clears the hint after this and must keep the last word.
static void
p25p2_xcch_handle_ptt_slot(dsd_opts* opts, dsd_state* state, const unsigned long long int mac[24], int slot) {
    uint32_t src = p25p2_xcch_src_from_mac(mac);
    int allow_audio = 0;

    p25p2_xcch_reset_ptt_slot_state(state, slot);
    p25p2_xcch_set_slot_burst(state, slot, 20);

    DSD_FPRINTF(stderr, "\n VCH %d - ", slot + 1);
    DSD_FPRINTF(stderr, "TG %d ", p25p2_xcch_get_slot_tg(state, slot));
    DSD_FPRINTF(stderr, "SRC %d ", src);

    p25p2_xcch_set_slot_crypto_from_mac(opts, state, slot, mac);
    p25p2_xcch_log_slot_encryption(opts, state, slot);

    allow_audio = p25p2_xcch_slot_audio_allowed(opts, state, slot);
    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, allow_audio);
    p25_sm_note_conventional_activity(opts, state, slot, (uint32_t)p25p2_xcch_tg_from_mac(mac));
}

static void
p25p2_xcch_handle_end_slot(dsd_opts* opts, dsd_state* state, int slot, int clear_call_string) {
    if (slot < 0 || slot >= 2) {
        return;
    }
    dsd_p25p2_flush_partial_audio_slot(opts, state, slot);
    p25p2_xcch_set_slot_drop(state, slot, 256);
    p25p2_xcch_set_slot_burst(state, slot, 23);

    DSD_FPRINTF(stderr, "\n VCH %d - ", slot + 1);
    DSD_FPRINTF(stderr, "TG %d ", p25p2_xcch_get_slot_tg(state, slot));
    DSD_FPRINTF(stderr, "SRC %d ", p25p2_xcch_get_slot_src(state, slot));

    p25p2_xcch_close_slot_mbe_out(opts, state, slot);

    if (clear_call_string) {
        p25p2_xcch_blank_slot_call_string(state, slot);
    }

    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, 0);
    p25p2_xcch_clear_slot_gps(state, slot);
    p25_crypto_reset_slot(state, slot);
}

static void
p25p2_xcch_reset_ptt_voice_counter_sacch(dsd_state* state) {
    if (state->currentslot == 1
        && (state->payload_algidR == 0x81 || state->payload_algidR == 0x84 || state->payload_algidR == 0x89)) {
        state->DMRvcL = 0;
    }

    if (state->currentslot == 0
        && (state->payload_algid == 0x81 || state->payload_algid == 0x84 || state->payload_algid == 0x89)) {
        state->DMRvcR = 0;
    }
}

static void
p25p2_xcch_reset_ptt_voice_counter_facch(dsd_state* state) {
    if (state->currentslot == 0
        && (state->payload_algid == 0x81 || state->payload_algid == 0x84 || state->payload_algid == 0x89)) {
        state->DMRvcL = 0;
    }

    if (state->currentslot == 1
        && (state->payload_algidR == 0x81 || state->payload_algidR == 0x84 || state->payload_algidR == 0x89)) {
        state->DMRvcR = 0;
    }
}

static void
p25p2_xcch_reset_idle_slot_facch(dsd_state* state, uint8_t slot) {
    p25_crypto_reset_slot(state, slot);
    p25p2_xcch_set_slot_burst(state, slot, 24);
    p25p2_ess_b_forget_slot(state, slot);
}

static int
p25p2_xcch_validate_sacch_crc(dsd_opts* opts, dsd_state* state, const int payload[180],
                              const unsigned long long int smac[24], int opcode, uint8_t slot, int* abort_processing) {
    int err = -2;

    *abort_processing = 0;
    if (state->p2_is_lcch == 0) {
        err = crc12_xb_bridge(payload, 180 - 12);
        if (err != 0 && smac[1] != 0x0) {
            DSD_FPRINTF(stderr, " CRC12 ERR S");
            *abort_processing = 1;
        }
    }

    if (state->p2_is_lcch == 1) {
        err = crc16_lb_bridge(payload, 164);
        if (err != 0 && smac[1] == 0x0) {
            state->p2_is_lcch = 0;
            *abort_processing = 1;
        }

        if (err != 0 && smac[1] != 0x0 && opts->aggressive_framesync == 1) {
            DSD_FPRINTF(stderr, " CRC16 ERR L");
            if (opcode == 0x0) {
                p25p2_xcch_set_slot_audio_allowed(opts, state, slot, 0);
                dsd_p25p2_flush_partial_audio_slot(opts, state, slot);
            }
            state->p2_is_lcch = 0;
            *abort_processing = 1;
        }
    }

    return err;
}

static int
p25p2_xcch_validate_facch_crc(const dsd_state* state, const int payload[156], const unsigned long long int fmac[24],
                              int* abort_processing) {
    int err = -2;

    *abort_processing = 0;
    if (state->p2_is_lcch == 0) {
        err = crc12_xb_bridge(payload, 156 - 12);
        if (err != 0 && fmac[1] != 0x0) {
            DSD_FPRINTF(stderr, " CRC12 ERR F");
            *abort_processing = 1;
        }
    }

    return err;
}

static void
p25p2_xcch_handle_sacch_mac_signal(dsd_opts* opts, dsd_state* state, unsigned long long int smac[24], int err) {
    DSD_FPRINTF(stderr, " MAC_SIGNAL ");
    if (err != 0) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, "CRC16 ERR ");
    }
    DSD_FPRINTF(stderr, "%s", KYEL);
    process_MAC_VPDU_crc(opts, state, 1, P25_MAC_PDU_SIGNAL, smac, err == 0);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
p25p2_xcch_handle_sacch_mac_ptt(dsd_opts* opts, dsd_state* state, uint8_t slot, int mac_offset, int res,
                                const unsigned long long int smac[24]) {
    const double ptt_observed_m = dsd_decode_now_mono_s();

    DSD_FPRINTF(stderr, " MAC_PTT ");
    DSD_FPRINTF(stderr, "%s", KGRN);

    state->p25_p2_last_mac_active[slot] = dsd_decode_time();
    state->p25_p2_last_mac_active_m[slot] = ptt_observed_m;

    if (!p25p2_xcch_emit_ptt(opts, state, slot, smac, ptt_observed_m, 0)) {
        // A companion slot can keep the traffic carrier tuned after this slot
        // is rejected. Preserve the denied identity so a later ESS decision
        // cannot evaluate the preceding allowed call and reopen audio.
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }
    p25p2_xcch_handle_ptt_slot(opts, state, smac, slot);

    if (opts->payload == 1) {
        p25p2_xcch_print_payload_dump("MAC_PTT_PAYLOAD_S", mac_offset, res, smac);
    }

    p25p2_xcch_reset_ptt_voice_counter_sacch(state);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
p25p2_xcch_handle_sacch_mac_end(dsd_opts* opts, dsd_state* state, uint8_t slot, const unsigned long long int smac[24]) {
    const double end_observed_m = dsd_decode_now_mono_s();
    const int tg = p25p2_xcch_tg_from_mac(smac);
    const int src = (int)p25p2_xcch_src_from_mac(smac);

    DSD_FPRINTF(stderr, " MAC_END_PTT ");
    DSD_FPRINTF(stderr, "%s", KRED);
    if (p25p2_xcch_end_refused_as_foreign(state, smac)) {
        return;
    }
    // The END closes the slot's transmission whether or not the trunk machine follows it: its ESS-B goes with it.
    p25p2_ess_b_forget_slot(state, slot);

    if (!p25_sm_emit_end_call_at(opts, state, slot, tg, src, end_observed_m)) {
        DSD_FPRINTF(stderr, "(stale/repeated) ");
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }
    state->p25_p2_last_end_ptt[slot] = dsd_decode_time();
    p25p2_xcch_handle_end_slot(opts, state, slot, 1);
    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, 0);

    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
p25p2_xcch_handle_sacch_mac_idle(dsd_opts* opts, dsd_state* state, uint8_t slot, unsigned long long int smac[24]) {
    double idle_observed_m = dsd_decode_now_mono_s();
    // The grants the PDU carries are newer than the IDLE. They can share its clock reading (an I/Q replay's window,
    // a coarse clock), so the slot's grant sequence tells them apart (issue #747).
    const uint32_t idle_grant_seq = p25_sm_slot_grant_seq(slot);

    dsd_p25p2_flush_partial_audio_slot(opts, state, slot);
    p25p2_xcch_set_slot_burst(state, slot, 24);

    DSD_FPRINTF(stderr, " MAC_IDLE ");
    DSD_FPRINTF(stderr, "%s", KYEL);
    const p25p2_retune_token token = p25p2_retune_token_now();
    process_MAC_VPDU(opts, state, 1, P25_MAC_PDU_IDLE, smac);
    DSD_FPRINTF(stderr, "%s", KNRM);
    // A retune the PDU accepted left this channel: nothing below may act on the assignment it moved to (issue #651).
    if (p25p2_retune_token_changed(&token)) {
        return;
    }

    // The IDLE closes the slot's transmission, whether or not a grant in it keeps the assignment.
    p25p2_ess_b_forget_slot(state, slot);
    p25_sm_emit_idle_at(opts, state, slot, idle_observed_m, idle_grant_seq);
    p25p2_xcch_clear_idle_metadata_if_stale(state, slot, idle_grant_seq, 0);
    if (!p25_sm_slot_grant_since(slot, idle_grant_seq)) {
        p25_crypto_reset_slot(state, slot);
    }
    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, 0);
}

static void
p25p2_xcch_handle_sacch_mac_active(dsd_opts* opts, dsd_state* state, uint8_t slot, unsigned long long int smac[24]) {
    int allow_audio = 0;

    // Set before the emit below, matching the FACCH path: the hint states that
    // MAC_ACTIVE was the last MAC PDU decoded for this slot, which is true
    // whether or not audio is permitted yet, and a rejection downstream still
    // clears it afterwards. Gating it on allow_audio stranded a slot that was
    // mid-crypto-classification on a cleared hint.
    p25p2_xcch_set_slot_burst(state, slot, 21);

    DSD_FPRINTF(stderr, " MAC_ACTIVE ");
    DSD_FPRINTF(stderr, "%s", KYEL);
    const p25p2_retune_token token = p25p2_retune_token_now();
    process_MAC_VPDU(opts, state, 1, P25_MAC_PDU_ACTIVE, smac);
    if (p25p2_retune_token_changed(&token)) {
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }

    state->p25_p2_last_mac_active[slot] = dsd_decode_time();
    state->p25_p2_last_mac_active_m[slot] = dsd_decode_now_mono_s();

    DSD_FPRINTF(stderr, "%s", KNRM);

    // A MAC Release in this PDU ended the slot's call: the PDU's MAC_ACTIVE type starts nothing on it. Its stamps above
    // stay, as before: a checked MAC_ACTIVE was on the air, which the frame's watchdogs read.
    if ((state->p25_p2_pdu_released_slots & (1U << slot)) != 0U) {
        return;
    }

    if (!p25p2_xcch_emit_active(opts, state, 1, p25p2_mac_span(1, 0), slot, smac)) {
        return;
    }
    allow_audio = p25p2_xcch_slot_audio_allowed(opts, state, slot);
    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, allow_audio);
}

static void
p25p2_xcch_handle_sacch_mac_hangtime(dsd_opts* opts, dsd_state* state, unsigned long long int smac[24]) {
    int slot = 0;
    if (state->currentslot == 1) {
        slot = 0;
    } else {
        slot = 1;
    }
    p25p2_xcch_handle_mac_hangtime_slot(opts, state, slot);
    p25_sm_emit_hangtime(opts, state, slot);

    DSD_FPRINTF(stderr, " MAC_HANGTIME ");
    DSD_FPRINTF(stderr, "%s", KYEL);
    process_MAC_VPDU(opts, state, 1, P25_MAC_PDU_HANGTIME, smac);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
p25p2_xcch_handle_facch_mac_ptt(dsd_opts* opts, dsd_state* state, uint8_t slot, int mac_offset, int res,
                                const unsigned long long int fmac[24]) {
    const double ptt_observed_m = dsd_decode_now_mono_s();

    DSD_FPRINTF(stderr, " MAC_PTT  ");
    DSD_FPRINTF(stderr, "%s", KGRN);

    state->p25_p2_last_mac_active[slot] = dsd_decode_time();
    state->p25_p2_last_mac_active_m[slot] = ptt_observed_m;

    if (!p25p2_xcch_emit_ptt(opts, state, slot, fmac, ptt_observed_m, 1)) {
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }
    p25p2_xcch_handle_ptt_slot(opts, state, fmac, slot);

    if (opts->payload == 1) {
        p25p2_xcch_print_payload_dump("MAC_PTT_PAYLOAD_F", mac_offset, res, fmac);
    }

    DSD_FPRINTF(stderr, "%s", KNRM);
    p25p2_xcch_reset_ptt_voice_counter_facch(state);
}

static void
p25p2_xcch_handle_facch_mac_end(dsd_opts* opts, dsd_state* state, uint8_t slot, const unsigned long long int fmac[24]) {
    if (!p25p2_xcch_slot_valid(slot)) {
        return;
    }
    const double end_observed_m = dsd_decode_now_mono_s();
    const int tg = p25p2_xcch_tg_from_mac(fmac);
    const int src = (int)p25p2_xcch_src_from_mac(fmac);

    DSD_FPRINTF(stderr, " MAC_END_PTT ");
    DSD_FPRINTF(stderr, "%s", KRED);
    if (p25p2_xcch_end_refused_as_foreign(state, fmac)) {
        return;
    }
    // The END closes the slot's transmission whether or not the trunk machine follows it: its ESS-B goes with it.
    p25p2_ess_b_forget_slot(state, slot);

    const int end_result =
        p25_sm_emit_facch_end_call_cc_at(opts, state, slot, tg, src, p25p2_xcch_end_color_code(fmac), end_observed_m);
    if (end_result == P25_SM_END_IGNORED) {
        DSD_FPRINTF(stderr, "(stale/repeated) ");
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }
    if (end_result == P25_SM_END_CHANNEL_RELEASED) {
        DSD_FPRINTF(stderr, "(channel release) ");
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }
    p25p2_xcch_handle_end_slot(opts, state, slot, state->currentslot == 0);
    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, 0);

    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
p25p2_xcch_handle_facch_mac_idle(dsd_opts* opts, dsd_state* state, uint8_t slot, unsigned long long int fmac[24]) {
    if (!p25p2_xcch_slot_valid(slot)) {
        return;
    }

    double idle_observed_m = dsd_decode_now_mono_s();
    // As on SACCH: the slot's grant sequence, not the clock, orders the PDU's grants after the IDLE.
    const uint32_t idle_grant_seq = p25_sm_slot_grant_seq(slot);

    dsd_p25p2_flush_partial_audio_slot(opts, state, slot);
    p25p2_xcch_reset_idle_slot_facch(state, slot);

    DSD_FPRINTF(stderr, " MAC_IDLE ");
    DSD_FPRINTF(stderr, "%s", KYEL);
    const p25p2_retune_token token = p25p2_retune_token_now();
    process_MAC_VPDU(opts, state, 0, P25_MAC_PDU_IDLE, fmac);
    DSD_FPRINTF(stderr, "%s", KNRM);
    if (p25p2_retune_token_changed(&token)) {
        return;
    }

    p25_sm_emit_idle_at(opts, state, slot, idle_observed_m, idle_grant_seq);
    p25p2_xcch_clear_idle_metadata_if_stale(state, slot, idle_grant_seq, 1);
    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, 0);
}

static void
p25p2_xcch_handle_facch_mac_active(dsd_opts* opts, dsd_state* state, uint8_t slot, unsigned long long int fmac[24]) {
    int allow_audio = 0;

    if (!p25p2_xcch_slot_valid(slot)) {
        return;
    }

    p25p2_xcch_set_slot_burst(state, slot, 21);

    DSD_FPRINTF(stderr, " MAC_ACTIVE ");
    DSD_FPRINTF(stderr, "%s", KYEL);
    const p25p2_retune_token token = p25p2_retune_token_now();
    process_MAC_VPDU(opts, state, 0, P25_MAC_PDU_ACTIVE, fmac);
    DSD_FPRINTF(stderr, "%s", KNRM);
    if (p25p2_retune_token_changed(&token)) {
        return;
    }
    // A MAC Release in this PDU ended the slot's call: the PDU's MAC_ACTIVE type starts nothing on it.
    if ((state->p25_p2_pdu_released_slots & (1U << slot)) != 0U) {
        return;
    }

    if (!p25p2_xcch_emit_active(opts, state, 0, p25p2_mac_span(0, 0), slot, fmac)) {
        return;
    }

    allow_audio = p25p2_xcch_slot_audio_allowed(opts, state, slot);
    p25p2_xcch_set_slot_audio_allowed(opts, state, slot, allow_audio);
}

static void
p25p2_xcch_handle_facch_mac_hangtime(dsd_opts* opts, dsd_state* state, unsigned long long int fmac[24]) {
    int slot = 0;
    if (state->currentslot == 0) {
        slot = 0;
    } else {
        slot = 1;
    }
    p25p2_xcch_handle_mac_hangtime_slot(opts, state, slot);
    p25_sm_emit_hangtime(opts, state, slot);

    DSD_FPRINTF(stderr, " MAC_HANGTIME ");
    DSD_FPRINTF(stderr, "%s", KYEL);
    process_MAC_VPDU(opts, state, 0, P25_MAC_PDU_HANGTIME, fmac);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

/* A checked LCCH carries MAC_SIGNAL only (TIA-102.BBAD-A: the only PDU defined for the LCCH), so a PDU of another
   opcode is printed and ignored: no voice channel state comes from a control channel. It is no fragment of the
   multi-fragment message its logical channel was assembling either, whose fragments come in consecutive bursts of the
   channel, so that message cannot be completed across it. */
static void
p25p2_xcch_ignore_lcch_pdu(dsd_state* state, int opcode) {
    DSD_FPRINTF(stderr, " LCCH opcode %d ignored ", opcode);
    DSD_MEMSET(&state->p25_mac_frag[state->currentslot & 1], 0, sizeof(state->p25_mac_frag[0]));
}

static void
p25p2_xcch_dispatch_sacch(dsd_opts* opts, dsd_state* state, unsigned long long int smac[24], int opcode, int slot,
                          int mac_offset, int res, int err) {
    if (opcode == 0x0) {
        p25p2_xcch_handle_sacch_mac_signal(opts, state, smac, err);
        return;
    }
    if (err != 0) {
        return;
    }

    switch (opcode) {
        case 0x1: p25p2_xcch_handle_sacch_mac_ptt(opts, state, slot, mac_offset, res, smac); break;
        case 0x2: p25p2_xcch_handle_sacch_mac_end(opts, state, slot, smac); break;
        case 0x3: p25p2_xcch_handle_sacch_mac_idle(opts, state, slot, smac); break;
        case 0x4: p25p2_xcch_handle_sacch_mac_active(opts, state, slot, smac); break;
        case 0x6: p25p2_xcch_handle_sacch_mac_hangtime(opts, state, smac); break;
        default: break;
    }
}

void
process_SACCH_MAC_PDU(dsd_opts* opts, dsd_state* state, int payload[180]) {
    if (!opts || !state || !payload) {
        return;
    }

    int slot = p25_sacch_to_voice_slot(state->currentslot);
    if (!p25p2_xcch_slot_valid(slot)) {
        return;
    }
    unsigned long long int smac[24] = {0};
    int opcode = 0;
    int mac_offset = 0;
    int res = 0;
    int abort_processing = 0;
    int err = -2;

    p25p2_xcch_unpack_mac_bits(payload, 22, 176, smac);
    opcode = p25p2_xcch_extract_opcode(payload);
    mac_offset = p25p2_xcch_extract_mac_offset(payload);
    res = p25p2_xcch_extract_res(payload);

    err = p25p2_xcch_validate_sacch_crc(opts, state, payload, smac, opcode, slot, &abort_processing);
    if (abort_processing) {
        return;
    }

    /* An LCCH burst whose RS and CRC-16 passed is Phase 2 control: noted as validated control, and dispatched with an
       identifier that has both IDEN tables resolving to its TDMA entry, whatever the stored control-channel type says.
       A SACCH (and a failed burst) names no phase. */
    const int checked_lcch = state->p2_is_lcch == 1 && err == 0;
    const int outer_block_phase = checked_lcch ? p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA) : p25_block_phase();
    if (checked_lcch) {
        p25_sm_note_validated_cc(opts, state);
    }
    if (checked_lcch && opcode != 0x0) {
        p25p2_xcch_ignore_lcch_pdu(state, opcode);
    } else {
        p25p2_xcch_dispatch_sacch(opts, state, smac, opcode, slot, mac_offset, res, err);
    }
    p25_block_phase_leave(outer_block_phase);
}

void
process_FACCH_MAC_PDU(dsd_opts* opts, dsd_state* state, int payload[156]) {
    if (!opts || !state || !payload) {
        return;
    }

    int slot = state->currentslot;
    if (!p25p2_xcch_slot_valid(slot)) {
        return;
    }
    unsigned long long int fmac[24] = {0};
    int opcode = 0;
    int mac_offset = 0;
    int res = 0;
    int abort_processing = 0;
    int err = -2;

    p25p2_xcch_unpack_mac_bits(payload, 19, 152, fmac);
    fmac[20] = 0;
    fmac[21] = 0;
    fmac[22] = 0;

    opcode = p25p2_xcch_extract_opcode(payload);
    mac_offset = p25p2_xcch_extract_mac_offset(payload);
    res = p25p2_xcch_extract_res(payload);

    err = p25p2_xcch_validate_facch_crc(state, payload, fmac, &abort_processing);
    if (abort_processing || err != 0) {
        return;
    }

    switch (opcode) {
        case 0x1: p25p2_xcch_handle_facch_mac_ptt(opts, state, slot, mac_offset, res, fmac); break;
        case 0x2: p25p2_xcch_handle_facch_mac_end(opts, state, slot, fmac); break;
        case 0x3: p25p2_xcch_handle_facch_mac_idle(opts, state, slot, fmac); break;
        case 0x4: p25p2_xcch_handle_facch_mac_active(opts, state, slot, fmac); break;
        case 0x6: p25p2_xcch_handle_facch_mac_hangtime(opts, state, fmac); break;
        default: break;
    }
}
