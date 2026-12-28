// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 Phase 2 ESS across a carrier boundary, through the real RS(63,35) decoder (issue #575).
 *
 * The ESS_B the 4V bursts collect sits in dsd_state until a 2V burst decodes it with that burst's ESS_A. After a
 * carrier boundary, a 2V burst that comes before any 4V burst would decode the carrier left's ESS_B, recover the old
 * ALG/KID/MI and apply it to the new carrier's call. The weak 2V bursts here are the worst case: their ESS_A fits the
 * ESS_B it must not be read with, so only the collection's state keeps the decoder from it. And a decode that leaned on
 * soft erasures spent part of the code's check, so it cannot prove the descrambling seed.
 */

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/fec/p25p2_fec.h>
#include <dsd-neo/protocol/dmr/dmr_utf8_text.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_xcch.h>
#include <dsd-neo/protocol/p25/p25p2_frame.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25p2_frame_internal.h"

extern int ess_a[2][168];
extern int16_t ess_a_llr[2][168];

/* The vocoder and GPS objects the Phase 2 frame pulls in reach the NXDN scrambler and the DMR text decoder, which this
   case never runs. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
LFSRN(const char* buffer_in, char* buffer_out, dsd_state* state) {
    (void)buffer_in;
    (void)buffer_out;
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
utf8_to_text(dsd_state* state, uint8_t wr, uint16_t len, const uint8_t* input) {
    (void)state;
    (void)wr;
    (void)len;
    (void)input;
}

/* Access notes to the signal search (issue #802), and the Phase 2 NAC a call read when the latest one came. */
static int g_access_notes;
static long long g_access_read;

static void
capture_access(const dsd_state* state, const dsd_signal_search_access_note* note) {
    /* A P25 proof carries no code: the decoder holds it. */
    (void)note;
    ++g_access_notes;
    uint16_t value = 0U;
    g_access_read = dsd_access_code_current(state, DSD_SYNC_P25P2_POS, 0U, 0U, NULL, &value) ? (long long)value : -1;
}

static int
expect_int(const char* tag, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %lld want %lld\n", tag, got, want);
        return 1;
    }
    return 0;
}

/* A site whose descrambling seed is in force, and a buffer descrambled with it. */
static void
seed_site(dsd_opts* opts, dsd_state* state, unsigned long long nac) {
    p25_p2_frame_reset();
    state->p2_wacn = 1;
    state->p2_sysid = 1;
    state->p2_cc = nac;
    p25p2_process_frame_scramble(opts, state);
}

/* Slot 0's ESS_B, received well: every 6-bit symbol 0x21, so no hard decode can snap it to the all-zero codeword. As the
   slot's 4V bursts leave a collection: fresh for the next 2V. */
static void
receive_ess_b(dsd_state* state) {
    for (int i = 0; i < 96; i++) {
        state->ess_b[0][i] = ((i % 6) == 0 || (i % 6) == 5) ? 1 : 0;
        state->ess_b_llr[0][i] = 1000;
    }
    state->p25_p2_ess_b_stale[0] = 0U;
}

enum {
    ESS_A_SYMBOLS = 28,
    ESS_A_KNOWN = 22, /* the parity symbols a SACCH sends of the 28 */
};

/* Slot 0's ESS_A for the ESS_B @p ess_b, the first @p garbled parity symbols and the last 6 wrong or unknown and every
   other symbol right. The ESS and the SACCH are the same RS(63,35) code, shortened, so the SACCH encoder gives the
   first 22 parity symbols of an ESS_B behind 14 zero symbols. The garbled ones and the last 6 are the weakest of the
   word. */
static void
receive_ess_a(const int ess_b[96], int garbled) {
    int payload[180] = {0};
    int parity[132];
    for (int i = 0; i < 96; i++) {
        payload[84 + i] = ess_b[i];
    }
    p25p2_rs_sacch_encode(payload, parity);
    for (int symbol = 0; symbol < ESS_A_SYMBOLS; symbol++) {
        const int weak = symbol < garbled || symbol >= ESS_A_KNOWN;
        for (int bit = 0; bit < 6; bit++) {
            const int i = (symbol * 6) + bit;
            const int sent = symbol < ESS_A_KNOWN ? parity[i] : 0;
            ess_a[0][i] = symbol < garbled && bit == 0 ? !sent : sent;
            ess_a_llr[0][i] = weak ? 1 : 1000;
        }
    }
}

/* Slot 0's ESS_A from a 2V burst received weakly, sent with the ESS_B @p ess_b: 16 symbols wrong at least, past the 14 a
   hard decode corrects, and within the soft-erasure retry's reach. */
static void
receive_weak_ess_a(const int ess_b[96]) {
    receive_ess_a(ess_b, 16);
}

static void
reset_session(dsd_opts* opts, dsd_state* state) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    state->currentslot = 0;
    dsd_state_forget_p2_proof(state);
    // A trunk machine a trunked case left tuned would judge the next case's MAC PDUs.
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
    g_access_notes = 0;
    g_access_read = -1;
}

/* Slot 0's ESS received well: an all-zero ESS_B and ESS_A, which a hard decode checks against all 28 parity symbols. The
   ESS_B as the slot's 4V bursts leave a collection: fresh for the next 2V. */
static void
receive_strong_ess(dsd_state* state) {
    for (int i = 0; i < 96; i++) {
        state->ess_b[0][i] = 0;
        state->ess_b_llr[0][i] = 1000;
    }
    for (int i = 0; i < 168; i++) {
        ess_a[0][i] = 0;
        ess_a_llr[0][i] = 1000;
    }
    state->p25_p2_ess_b_stale[0] = 0U;
}

/* Issue #802 B7: the ESS that proves the seed may be a transmission's last evidence (a final 2V burst): its proof tells
   the signal search at once, so the detection reads the NAC it proved. A repeat, or a decode that proves nothing, tells
   it nothing. And the latest proof wins: a seed a burst proves after a network status named another NAC is the NAC the
   carrier reads (issue #802 B8). */
static int
test_ess_proof_notes_the_search(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    reset_session(opts, state);
    seed_site(opts, state, 0x456ULL);
    receive_strong_ess(state);
    p25p2_process_ess(opts, state, 0);
    rc |= expect_int("ess proof: one note", g_access_notes, 1);
    rc |= expect_int("ess proof: the note reads the seed's NAC", g_access_read, 0x456);
    receive_strong_ess(state);
    p25p2_process_ess(opts, state, 0);
    rc |= expect_int("ess proof: the repeated proof decoded", (long long)state->p25_p2_rs_ess_ok, 2);
    rc |= expect_int("ess proof: a repeated proof notes nothing", g_access_notes, 1);

    /* A decode that leaned on soft erasures proves nothing and notes nothing. */
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    receive_ess_b(state);
    receive_weak_ess_a(state->ess_b[0]);
    p25p2_process_ess(opts, state, 0);
    rc |= expect_int("soft ess: decoded", (long long)state->p25_p2_rs_ess_ok, 1);
    rc |= expect_int("soft ess: no note", g_access_notes, 0);
    rc |= expect_int("soft ess: no proven NAC", state->p2_proven_nac, -1);

    /* A network status named 0x293 on this carrier first; then a burst descrambled with the seed 0x456 passes. */
    reset_session(opts, state);
    seed_site(opts, state, 0x456ULL);
    (void)dsd_state_note_p2_proven_nac(state, 0x293ULL);
    receive_strong_ess(state);
    p25p2_process_ess(opts, state, 0);
    rc |= expect_int("latest proof: the seed's NAC", state->p2_proven_nac, 0x456);
    rc |= expect_int("latest proof: one note", g_access_notes, 1);
    rc |= expect_int("latest proof: the note reads it", g_access_read, 0x456);
    return rc;
}

/* A call on slot 0 heard on a carrier whose seed 0x456 is in force and proven, the latest proof having named
   @p proven_nac; its row is rendered. */
static const Event_History*
open_call_under_proof(dsd_opts* opts, dsd_state* state, Event_History_I history[2], unsigned long long proven_nac,
                      uint64_t target) {
    seed_site(opts, state, 0x456ULL);
    state->p2_cc_verified = 1U;
    (void)dsd_state_note_p2_proven_nac(state, proven_nac);
    DSD_MEMSET(history, 0, 2 * sizeof(history[0]));
    init_event_history(&history[0], 0, 255);
    init_event_history(&history[1], 0, 255);
    state->event_history_s = history;
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = target + 1U,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    dsd_event_sync_slot(opts, state, 0U);
    return &history[0].Event_History_Items[0];
}

static int
slot0_call_phase(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 ? (int)call.phase : -1;
}

/* Issue #802: the slots are rendered again when a burst's proof changes the proven NAC, even with the seed's proof
   already standing, before the burst's MAC PDU is dispatched. A seed proven by a network status naming it (0x456),
   then a co-channel broadcast naming 0x293 that a call was heard under, then a burst descrambled with the seed: the
   call's received NAC changed, so the render ends it as the receive identity's change ends any call (issue #637), with
   its row reading the NAC it was heard with, and the call the burst's MAC PDU opens reads the seed's. With the proven
   NAC unchanged, the same burst renders nothing new and the call goes on. */
static int
test_ess_proof_renders_the_slots_again(dsd_opts* opts, dsd_state* state) {
    static Event_History_I history[2];
    int rc = 0;

    reset_session(opts, state);
    const Event_History* row = open_call_under_proof(opts, state, history, 0x456ULL, 4100U);
    rc |= expect_int("same NAC: the row reads it", row->access_code, 0x456);
    receive_strong_ess(state);
    p25p2_process_ess(opts, state, 0);
    rc |= expect_int("same NAC: the call goes on", slot0_call_phase(state), DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("same NAC: the row still reads it", row->access_code, 0x456);
    state->event_history_s = NULL;

    reset_session(opts, state);
    row = open_call_under_proof(opts, state, history, 0x293ULL, 4200U);
    rc |= expect_int("co-channel NAC: the row reads it", row->access_code, 0x293);
    receive_strong_ess(state);
    p25p2_process_ess(opts, state, 0);
    rc |= expect_int("the burst's proof ends the call", slot0_call_phase(state), DSD_CALL_PHASE_ENDED);
    const Event_History* committed = &history[0].Event_History_Items[1];
    rc |= expect_int("the ended call's row is committed", (long long)committed->target_id, 4200);
    rc |= expect_int("the ended call's row reads the NAC it was heard with", committed->access_code, 0x293);
    const dsd_call_observation next = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 4300U,
        .policy_target_id = 4300U,
        .ota_source_id = 4301U,
    };
    (void)dsd_call_state_observe(state, &next, DSD_CALL_BOUNDARY_BEGIN);
    dsd_event_sync_slot(opts, state, 0U);
    rc |= expect_int("the next call's row is a NAC", row->access_code_kind, DSD_ACCESS_CODE_NAC);
    rc |= expect_int("the next call's row reads the seed's NAC", row->access_code, 0x456);
    state->event_history_s = NULL;
    return rc;
}

/* ---- ESS-B fragments belong to the transmission that sent them ---- */

/* The previous call's ESS-B (every 6-bit symbol 0x21: ALG 0x86) and a new transmission's (all zero). */
static void
ess_b_bits(int bits[96], int previous_call) {
    for (int i = 0; i < 96; i++) {
        bits[i] = previous_call && ((i % 6) == 0 || (i % 6) == 5) ? 1 : 0;
    }
}

/* A later transmission's ESS-B, told apart from both (every 6-bit symbol 0x22: ALG 0x8A, KID 0x28A2). */
static void
later_call_bits(int bits[96]) {
    for (int i = 0; i < 96; i++) {
        bits[i] = (i % 6) == 0 || (i % 6) == 4 ? 1 : 0;
    }
}

/* One 4V burst of slot 0 through the frame's own ESS-B collection: fragment @p index (0-3) of @p bits, received well. */
static void
take_4v(dsd_state* state, const int bits[96], int index) {
    int fragment[24];
    int16_t llr[24];
    for (int i = 0; i < 24; i++) {
        fragment[i] = bits[(index * 24) + i];
        llr[i] = 1000;
    }
    state->currentslot = 0;
    p25p2_ess_b_take_fragment(state, fragment, llr);
}

/* A weak 2V burst of slot 0 whose ESS_A fits the ESS_B @p ess_b: its ESS decode against what the collection holds. */
static void
weak_2v(dsd_opts* opts, dsd_state* state, const int ess_b[96]) {
    state->currentslot = 0;
    receive_weak_ess_a(ess_b);
    p25p2_process_ess(opts, state, 0);
}

/* A later transmission's four 4Vs and their weak 2V on slot 0: whether the 2V decoded them, its own ESS (ALG 0x8A, KID
   0x28A2) as one more accepted decode, with the collection fresh before it. */
static int
later_call_superframe_decodes(dsd_opts* opts, dsd_state* state) {
    int bits[96];
    later_call_bits(bits);
    for (int k = 0; k < 4; k++) {
        take_4v(state, bits, k);
    }
    const int fresh = state->p25_p2_ess_b_stale[0] == DSD_P25P2_ESS_B_FRESH;
    const unsigned int ok_before = state->p25_p2_rs_ess_ok;
    weak_2v(opts, state, bits);
    return fresh && state->p25_p2_rs_ess_ok == ok_before + 1U && state->payload_algid == 0x8A
           && state->payload_keyid == 0x28A2;
}

/* The previous call's whole superframe on slot 0: four 4Vs and the 2V that decodes them (ALG 0x86). */
static void
previous_call_superframe(dsd_opts* opts, dsd_state* state) {
    int bits[96];
    ess_b_bits(bits, 1);
    for (int k = 0; k < 4; k++) {
        take_4v(state, bits, k);
    }
    weak_2v(opts, state, bits);
}

/* A weak 2V burst of slot 0 with the previous call's ESS_A: it decodes that call's ESS if its ESS-B is still there. */
static void
previous_call_2v(dsd_opts* opts, dsd_state* state) {
    int bits[96];
    ess_b_bits(bits, 1);
    weak_2v(opts, state, bits);
}

/* A 2V burst of slot 0 whose ESS_A fits a collection of the previous call's first two fragments, the other two never
   received: it decodes if they are still there. The 8 symbols of the missing fragments are the retry's first erasures,
   so the ESS_A has fewer wrong ones than weak_2v()'s. */
static void
partial_collection_2v(dsd_opts* opts, dsd_state* state) {
    int bits[96];
    ess_b_bits(bits, 1);
    for (int i = 48; i < 96; i++) {
        bits[i] = 0;
    }
    state->currentslot = 0;
    receive_ess_a(bits, 10);
    p25p2_process_ess(opts, state, 0);
}

/* A CRC-valid FACCH MAC PDU (@p mac, 18 octets before the CRC-12) of slot 0, through the real handler. */
static void
facch(dsd_opts* opts, dsd_state* state, const uint8_t mac[18]) {
    int payload[180] = {0};
    for (int i = 0; i < 144; i++) {
        payload[i] = (mac[i / 8] >> (7 - (i % 8))) & 1;
    }
    for (int crc = 0; crc < 4096; crc++) {
        for (int i = 0; i < 12; i++) {
            payload[144 + i] = (crc >> (11 - i)) & 1;
        }
        if (crc12_xb_bridge(payload, 144) == 0) {
            break;
        }
    }
    state->currentslot = 0;
    process_FACCH_MAC_PDU(opts, state, payload);
}

/* A CRC-valid SACCH MAC PDU (@p mac, 21 octets before the CRC-12) for voice slot 0, through the real handler (a SACCH
   burst carries the other slot's signalling). */
static void
sacch(dsd_opts* opts, dsd_state* state, const uint8_t mac[21]) {
    int payload[180] = {0};
    for (int i = 0; i < 168; i++) {
        payload[i] = (mac[i / 8] >> (7 - (i % 8))) & 1;
    }
    for (int crc = 0; crc < 4096; crc++) {
        for (int i = 0; i < 12; i++) {
            payload[168 + i] = (crc >> (11 - i)) & 1;
        }
        if (crc12_xb_bridge(payload, 168) == 0) {
            break;
        }
    }
    state->currentslot = 1;
    process_SACCH_MAC_PDU(opts, state, payload);
    state->currentslot = 0;
}

/* The tuner answers every tune and return. */
static dsd_trunk_tune_result
tune_ok(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)ted_sps;
    (void)request_id;
    return freq > 0 ? DSD_TRUNK_TUNE_RESULT_OK : DSD_TRUNK_TUNE_RESULT_FAILED;
}

static dsd_trunk_tune_result
return_ok(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

/* Trunked decoding: the trunk machine's grant of talkgroup @p tg on TDMA channel 0x1234 (slot 0) or 0x1235 (slot 1) of
   852 MHz, which tunes the receiver there. */
static void
trunked_grant(dsd_opts* opts, dsd_state* state, int slot, int tg) {
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    state->p25_cc_freq = 851000000;
    state->trunk_chan_map[0x1234] = 852000000;
    state->trunk_chan_map[0x1235] = 852000000;
    state->p25_chan_tdma_explicit[1] = 2;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    const p25_sm_event_t grant = p25_sm_ev_group_grant(slot ? 0x1235 : 0x1234, 852000000, tg, 258, 0);
    p25_sm_event(p25_sm_get_ctx(), opts, state, &grant);
}

/* A MAC_END_PTT from the network address for talkgroup 4100, with the site's color code 0x123, in @p mac. */
static void
end_mac(uint8_t* mac) {
    mac[0] = 0x40;
    mac[1] = 0x01;
    mac[2] = 0x23;
    mac[13] = mac[14] = mac[15] = 0xFF;
    mac[16] = 0x10;
    mac[17] = 0x04;
}

/* An encrypted MAC_PTT (ALG 0x81, KID 0x1234, MI 0x1122334455667788) of talker 258 on talkgroup 4101, in @p mac. */
static void
encrypted_ptt_mac(uint8_t* mac) {
    static const uint8_t mi[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    mac[0] = 0x20;
    for (int i = 0; i < 8; i++) {
        mac[1 + i] = mi[i];
    }
    mac[10] = 0x81;
    mac[11] = 0x12;
    mac[12] = 0x34;
    mac[13] = 0x00;
    mac[14] = 0x01;
    mac[15] = 0x02;
    mac[16] = 0x10;
    mac[17] = 0x05;
}

/* A clear MAC_PTT (ALG 0x80) of talker 258 on talkgroup 4101, in @p mac. */
static void
clear_ptt_mac(uint8_t* mac) {
    mac[0] = 0x20;
    mac[10] = 0x80;
    mac[13] = 0x00;
    mac[14] = 0x01;
    mac[15] = 0x02;
    mac[16] = 0x10;
    mac[17] = 0x05;
}

/* H10: the previous call's last superframe decoded, its FACCH MAC_END_PTT, the next call's clear FACCH MAC_PTT, and that
   call's first voice burst a weak 2V (its 4Vs lost). The 2V must not decode the previous call's ESS-B: the clear call
   the checked MAC_PTT named would be muted under the old ALG. Conventional decoding (no trunking). */
static int
test_ess_b_new_call_first_2v(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    previous_call_superframe(opts, state);
    rc |= expect_int("new call: the previous call's ESS decoded", state->payload_algid, 0x86);
    uint8_t end[18] = {0};
    end_mac(end);
    facch(opts, state, end);
    uint8_t ptt[18] = {0};
    clear_ptt_mac(ptt);
    facch(opts, state, ptt);
    rc |= expect_int("new call: its MAC_PTT names it clear", state->payload_algid, 0x80);
    previous_call_2v(opts, state);
    rc |= expect_int("new call: the first 2V keeps the clear ALG", state->payload_algid, 0x80);
    rc |= expect_int("new call: the call stays clear", (long long)state->p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    return rc;
}

/* Two 2Vs with no 4V between: the second decodes nothing of the first's collection, and the next superframe's 4Vs
   decode again. */
static int
test_ess_b_two_2vs(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    previous_call_superframe(opts, state);
    rc |= expect_int("two 2Vs: the first decodes", state->payload_algid, 0x86);
    rc |= expect_int("two 2Vs: the 2V used the collection", state->p25_p2_ess_b_stale[0], DSD_P25P2_ESS_B_EMPTY);
    p25_crypto_reset_slot(state, 0);
    previous_call_2v(opts, state);
    rc |= expect_int("two 2Vs: the second decodes nothing", state->payload_algid, 0);
    rc |= expect_int("two 2Vs: the next superframe decodes", later_call_superframe_decodes(opts, state), 1);
    return rc;
}

enum {
    CLOSE_BY_FACCH_END = 0,
    CLOSE_BY_SACCH_END,
    CLOSE_BY_FACCH_IDLE,
    CLOSE_BY_SACCH_IDLE,
    CLOSE_BY_HANGTIME,
    CLOSE_BY_MAC_RELEASE,
    CLOSE_COUNT
};

/* Each PDU that closes a transmission, after a partial collection (two 4Vs of the previous call, no 2V): the collection
   is empty with its count at 0 right after it, so a 2V then decodes nothing and counts a failed decode (its crypto sync
   steps). One 4V of the next transmission starts a collection of its own: it holds that 4V's fragment first and
   nothing of the old one (whose first fragment carries the old ALG and KID), and with the other three the next 2V
   decodes that transmission's ESS. */
static int
test_ess_b_closing_pdu(dsd_opts* opts, dsd_state* state, int how) {
    static const char* names[CLOSE_COUNT] = {"FACCH END",  "SACCH END", "FACCH IDLE",
                                             "SACCH IDLE", "HANGTIME",  "MAC Release"};
    int rc = 0;
    char tag[96];
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    uint32_t grant_seq = 0U;
    if (how == CLOSE_BY_SACCH_IDLE) {
        // Trunked and tuned for slot 0's talkgroup 4100, so the IDLE's own grant update keeps the assignment.
        trunked_grant(opts, state, 0, 4100);
        grant_seq = p25_sm_slot_grant_seq(0);
    }
    int old_bits[96];
    ess_b_bits(old_bits, 1);
    take_4v(state, old_bits, 0);
    take_4v(state, old_bits, 1);
    uint8_t f[18] = {0};
    uint8_t sa[21] = {0};
    if (how == CLOSE_BY_FACCH_END) {
        end_mac(f);
        facch(opts, state, f);
    } else if (how == CLOSE_BY_SACCH_END) {
        end_mac(sa);
        sacch(opts, state, sa);
    } else if (how == CLOSE_BY_FACCH_IDLE) {
        f[0] = 0x60;
        facch(opts, state, f);
    } else if (how == CLOSE_BY_SACCH_IDLE) {
        sa[0] = 0x60;
        // Its own grant update (Group Voice Channel Grant Update - Implicit), as an IDLE that keeps the slot's grant.
        sa[1] = 0x42;
        sa[2] = sa[6] = 0x12;
        sa[3] = sa[7] = 0x34;
        sa[4] = sa[8] = 0x10;
        sa[5] = sa[9] = 0x04;
        sacch(opts, state, sa);
        rc |= expect_int("SACCH IDLE: its grant update kept the assignment",
                         p25_sm_get_ctx()->state == P25_SM_TUNED && p25_sm_slot_grant_since(0, grant_seq), 1);
    } else if (how == CLOSE_BY_HANGTIME) {
        f[0] = 0xC0;
        facch(opts, state, f);
    } else {
        f[0] = 0x80; // MAC_ACTIVE carrying an own-system MAC Release
        const uint8_t release[] = {0x31, 0x80, 0x00, 0x00, 0x7B, 0x01, 0x23};
        for (size_t i = 0; i < sizeof release; i++) {
            f[i + 1U] = release[i];
        }
        facch(opts, state, f);
    }
    DSD_SNPRINTF(tag, sizeof tag, "%s: the collection is empty right after it", names[how]);
    rc |= expect_int(tag, state->p25_p2_ess_b_stale[0], DSD_P25P2_ESS_B_EMPTY);
    DSD_SNPRINTF(tag, sizeof tag, "%s: the count starts over", names[how]);
    rc |= expect_int(tag, state->fourv_counter[0], 0);
    const unsigned int ok_before = state->p25_p2_rs_ess_ok;
    const unsigned int err_before = state->p25_p2_rs_ess_err;
    partial_collection_2v(opts, state);
    DSD_SNPRINTF(tag, sizeof tag, "%s: a 2V then decodes nothing and counts a failed decode", names[how]);
    rc |= expect_int(tag, state->p25_p2_rs_ess_ok == ok_before && state->p25_p2_rs_ess_err == err_before + 1U, 1);
    int new_bits[96];
    later_call_bits(new_bits);
    take_4v(state, new_bits, 0);
    int foreign_bits = 0;
    for (int i = 0; i < 96; i++) {
        foreign_bits += state->ess_b[0][i] != (i < 24 ? new_bits[i] : 0);
    }
    DSD_SNPRINTF(tag, sizeof tag, "%s: the next transmission's collection holds its fragment and none of the old bits",
                 names[how]);
    rc |= expect_int(tag, foreign_bits, 0);
    for (int k = 1; k < 4; k++) {
        take_4v(state, new_bits, k);
    }
    const unsigned int ok_next = state->p25_p2_rs_ess_ok;
    weak_2v(opts, state, new_bits);
    DSD_SNPRINTF(tag, sizeof tag, "%s: the next transmission's 2V decodes", names[how]);
    rc |= expect_int(tag, (long long)state->p25_p2_rs_ess_ok, (long long)ok_next + 1);
    // The trunked slot is under encryption lockout with a grant naming clear service options: one ESS naming encryption
    // is quarantined there until another repeats it (p25_crypto_p2_reconcile_clear_conflict()), so only its decode
    // shows.
    if (how != CLOSE_BY_SACCH_IDLE) {
        DSD_SNPRINTF(tag, sizeof tag, "%s: the next transmission's ESS names its ALG", names[how]);
        rc |= expect_int(tag, state->payload_algid, 0x8A);
    }
    return rc;
}

/* After the previous call's END, an encrypted transmission's checked MAC_PTT (ALG 0x81, its MI) and then its first
   voice burst a weak 2V with every 4V lost: the 2V decodes none of the previous call's fragments and steps the MI the
   MAC_PTT set, as a failed decode does. Conventional decoding. */
static int
test_ess_b_first_2v_after_an_end_steps_the_sync(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    previous_call_superframe(opts, state);
    uint8_t end[18] = {0};
    end_mac(end);
    facch(opts, state, end);
    uint8_t ptt[18] = {0};
    encrypted_ptt_mac(ptt);
    facch(opts, state, ptt);
    const unsigned long long int ptt_mi = 0x1122334455667788ULL;
    rc |= expect_int("first 2V after an END: the MAC_PTT set its ALG, KID and MI",
                     state->payload_algid == 0x81 && state->payload_keyid == 0x1234 && state->payload_miP == ptt_mi, 1);
    const unsigned int ok_before = state->p25_p2_rs_ess_ok;
    const unsigned int err_before = state->p25_p2_rs_ess_err;
    previous_call_2v(opts, state);
    rc |= expect_int("first 2V after an END: decodes nothing and counts a failed decode",
                     state->p25_p2_rs_ess_ok == ok_before && state->p25_p2_rs_ess_err == err_before + 1U, 1);
    rc |= expect_int("first 2V after an END: keeps the MAC_PTT's ALG and KID",
                     state->payload_algid == 0x81 && state->payload_keyid == 0x1234, 1);
    rc |= expect_int("first 2V after an END: steps the MAC_PTT's MI",
                     state->payload_miP != ptt_mi && state->payload_miP != 0ULL, 1);
    return rc;
}

/* A carrier change, then a closing PDU on the new carrier before its first 4V (a FACCH MAC_IDLE): the collection stays
   stale (issue #575), so the first 2V decodes and counts nothing. */
static int
test_ess_b_closing_pdu_after_a_carrier_change(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    previous_call_superframe(opts, state);
    p25p2_frame_forget_carrier(state);
    seed_site(opts, state, 0x456ULL);
    uint8_t idle[18] = {0};
    idle[0] = 0x60;
    facch(opts, state, idle);
    rc |= expect_int("carrier change, then an IDLE: the collection stays stale", state->p25_p2_ess_b_stale[0],
                     DSD_P25P2_ESS_B_STALE);
    const unsigned int counted = state->p25_p2_rs_ess_ok + state->p25_p2_rs_ess_err;
    previous_call_2v(opts, state);
    rc |= expect_int("carrier change, then an IDLE: the first 2V counts no decode",
                     (long long)state->p25_p2_rs_ess_ok + (long long)state->p25_p2_rs_ess_err, (long long)counted);
    return rc;
}

/* A transmission the trunk machine does not follow (its slot never assigned, or locked out) still ends with its own
   MAC_END_PTT, which the machine refuses for a slot it holds no assignment for: the END closes that transmission's
   ESS-B all the same, through FACCH (@p via_sacch 0) or SACCH (1). Then slot 0's grant, its call's clear MAC_PTT and a
   weak first 2V with its 4Vs lost: the clear call stays clear. */
static int
test_ess_b_refused_end(dsd_opts* opts, dsd_state* state, int via_sacch) {
    int rc = 0;
    char tag[96];
    const char* via = via_sacch ? "SACCH" : "FACCH";
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    trunked_grant(opts, state, 1, 2000);
    DSD_SNPRINTF(tag, sizeof tag, "refused %s END: tuned for slot 1's call alone", via);
    rc |= expect_int(tag, p25_sm_get_ctx()->state == P25_SM_TUNED && !p25_sm_get_ctx()->slots[0].grant_active, 1);
    int old_bits[96];
    ess_b_bits(old_bits, 1);
    for (int k = 0; k < 4; k++) {
        take_4v(state, old_bits, k);
    }
    if (via_sacch) {
        uint8_t sa[21] = {0};
        end_mac(sa);
        sacch(opts, state, sa);
    } else {
        uint8_t f[18] = {0};
        end_mac(f);
        facch(opts, state, f);
    }
    DSD_SNPRINTF(tag, sizeof tag, "refused %s END: the collection is empty", via);
    rc |= expect_int(tag, state->p25_p2_ess_b_stale[0], DSD_P25P2_ESS_B_EMPTY);
    trunked_grant(opts, state, 0, 4101);
    uint8_t ptt[18] = {0};
    clear_ptt_mac(ptt);
    facch(opts, state, ptt);
    weak_2v(opts, state, old_bits);
    DSD_SNPRINTF(tag, sizeof tag, "refused %s END: the next call's first 2V keeps it clear", via);
    rc |= expect_int(tag, state->payload_algid, 0x80);
    return rc;
}

/* Controls: what a transmission's own collection decodes stays as it was. */
static int
test_ess_b_controls(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    int old_bits[96];
    int new_bits[96];
    ess_b_bits(old_bits, 1);
    ess_b_bits(new_bits, 0);

    // A five-burst superframe decodes.
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    previous_call_superframe(opts, state);
    rc |= expect_int("control: a superframe decodes", state->payload_algid, 0x86);

    // A partial collection no PDU closed: its 2V decodes, so what refuses it after a closing PDU is the closing.
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    take_4v(state, old_bits, 0);
    take_4v(state, old_bits, 1);
    partial_collection_2v(opts, state);
    rc |= expect_int("control: a partial collection's 2V decodes", (long long)state->p25_p2_rs_ess_ok, 1);

    // A lost close after two 4Vs, a new MAC_PTT, all four new 4Vs and their 2V: the new collection alone decodes.
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    take_4v(state, old_bits, 0);
    take_4v(state, old_bits, 1);
    uint8_t ptt[18] = {0};
    clear_ptt_mac(ptt);
    facch(opts, state, ptt);
    rc |= expect_int("control: a new transmission decodes its own fragments",
                     later_call_superframe_decodes(opts, state), 1);

    // A service-options change on a SACCH MAC_ACTIVE between the 4Vs and the 2V keeps the transmission's collection.
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    for (int k = 0; k < 4; k++) {
        take_4v(state, old_bits, k);
    }
    uint8_t active[21] = {0};
    active[0] = 0x80;
    active[1] = 0x01; // Group Voice Channel User, priority 1
    active[2] = 0x01;
    active[3] = 0x10;
    active[4] = 0x05;
    active[7] = 0x02;
    sacch(opts, state, active);
    weak_2v(opts, state, old_bits);
    rc |= expect_int("control: a service-options change keeps the decode", state->payload_algid, 0x86);

    // A retransmitted MAC_PTT in the middle of a collection restarts its count, as before.
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    facch(opts, state, ptt);
    take_4v(state, new_bits, 0);
    take_4v(state, new_bits, 1);
    facch(opts, state, ptt);
    rc |= expect_int("control: a retransmitted MAC_PTT restarts the count", state->fourv_counter[0], 0);

    // All four 4Vs, a retransmitted MAC_PTT, then their 2V: the retransmission leaves the whole collection to the 2V.
    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    facch(opts, state, ptt);
    int later_bits[96];
    later_call_bits(later_bits);
    for (int k = 0; k < 4; k++) {
        take_4v(state, later_bits, k);
    }
    facch(opts, state, ptt);
    weak_2v(opts, state, later_bits);
    rc |= expect_int("control: a MAC_PTT retransmitted before the 2V leaves it the collection", state->payload_algid,
                     0x8A);
    return rc;
}

/* The soft-erasure retry's reach: 20 erasures, all on the weakest symbols, and 4 errors past them. The errors come next
   in the ranking, weak too, so a higher ceiling would erase them: one more is refused. So is an ESS_A that does not
   belong to the ESS_B, however weak its symbols are. */
static int
test_ess_soft_retry_reach(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    for (int further = 4; further <= 5; further++) {
        reset_session(opts, state);
        seed_site(opts, state, 0x123ULL);
        receive_ess_b(state);
        receive_ess_a(state->ess_b[0], 14); // with the last 6, the 20 weakest symbols
        for (int symbol = 0; symbol < further; symbol++) {
            const int bit = 24 + (symbol * 6) + 1;
            state->ess_b[0][bit] ^= 1;
            state->ess_b_llr[0][bit] = 2; // the other weak ones have 1
        }
        p25p2_process_ess(opts, state, 0);
        const int decodes = further == 4;
        rc |= expect_int(decodes ? "soft retry: 20 weakest and 4 further errors decode"
                                 : "soft retry: a fifth further error is refused",
                         (long long)state->p25_p2_rs_ess_ok, decodes);
        rc |= expect_int(decodes ? "soft retry: the ESS sent" : "soft retry: no ALG of a refused ESS",
                         state->payload_algid, decodes ? 0x86 : 0);
    }

    reset_session(opts, state);
    seed_site(opts, state, 0x123ULL);
    receive_ess_b(state);
    for (int i = 0; i < 168; i++) {
        ess_a[0][i] = 0;
        ess_a_llr[0][i] = 1;
    }
    p25p2_process_ess(opts, state, 0);
    rc |= expect_int("a foreign weak ESS_A: no decode", (long long)state->p25_p2_rs_ess_ok, 0);
    rc |= expect_int("a foreign weak ESS_A: one failed decode", (long long)state->p25_p2_rs_ess_err, 1);
    rc |= expect_int("a foreign weak ESS_A: no ALG", state->payload_algid, 0);
    return rc;
}

/* Random ESS words, every symbol weak, name no algorithm: the retry's ladder passes about 7 in 10,000 of them. */
static int
test_ess_random_words_fail(dsd_opts* opts, dsd_state* state) {
    enum { WORDS = 1000, MAX_ACCEPTED = 5 };

    uint32_t lfsr = 0x5EED1234U;
    int accepted = 0;
    for (int word = 0; word < WORDS; word++) {
        reset_session(opts, state);
        seed_site(opts, state, 0x123ULL);
        for (int i = 0; i < 96 + 168; i++) {
            lfsr = (lfsr >> 1) ^ ((lfsr & 1U) ? 0xA3000000U : 0U);
            const int bit = (int)(lfsr & 1U);
            const int16_t llr = (int16_t)(1 + ((lfsr >> 8) % 60U));
            if (i < 96) {
                state->ess_b[0][i] = bit;
                state->ess_b_llr[0][i] = llr;
            } else {
                ess_a[0][i - 96] = bit;
                ess_a_llr[0][i - 96] = llr;
            }
        }
        state->p25_p2_ess_b_stale[0] = 0U;
        p25p2_process_ess(opts, state, 0);
        accepted += state->p25_p2_rs_ess_ok != 0U;
    }
    if (accepted > MAX_ACCEPTED) {
        DSD_FPRINTF(stderr, "random ESS words: %d of %d accepted, want at most %d\n", accepted, (int)WORDS,
                    (int)MAX_ACCEPTED);
        return 1;
    }
    return 0;
}

int
main(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = tune_ok,
        .tune_to_cc_request = tune_ok,
        .return_to_cc_request = return_ok,
    });

    /* Control: on one carrier, the weak 2V burst's ESS decodes only with soft erasures. It decodes, but proves no
       seed. */
    reset_session(&opts, &state);
    seed_site(&opts, &state, 0x123ULL);
    receive_ess_b(&state);
    receive_weak_ess_a(state.ess_b[0]);
    p25p2_process_ess(&opts, &state, 0);
    rc |= expect_int("one carrier: the soft decode yields the ESS", state.payload_algid, 0x86);
    rc |= expect_int("one carrier: a soft decode proves no seed", state.p2_cc_verified, 0);
    rc |= expect_int("one carrier: a soft decode notes no identity", state.rx_id.valid, 0);

    /* A carrier boundary, then the new carrier's first voice burst is a 2V: the ESS_B left is not decoded. */
    reset_session(&opts, &state);
    seed_site(&opts, &state, 0x123ULL);
    receive_ess_b(&state);
    p25p2_frame_forget_carrier(&state);
    seed_site(&opts, &state, 0x456ULL);
    receive_weak_ess_a(state.ess_b[0]);
    p25p2_process_ess(&opts, &state, 0);
    rc |= expect_int("2V first after the boundary: no ALG of the carrier left", state.payload_algid, 0);
    rc |= expect_int("2V first after the boundary: no KID of the carrier left", state.payload_keyid, 0);
    rc |= expect_int("2V first after the boundary: no MI of the carrier left", (long long)state.payload_miP, 0);
    rc |= expect_int("2V first after the boundary: the new carrier's seed is not proven", state.p2_cc_verified, 0);
    rc |= expect_int("2V first after the boundary: no decode is counted",
                     (long long)state.p25_p2_rs_ess_ok + (long long)state.p25_p2_rs_ess_err, 0);
    rc |= expect_int("after the boundary: the new carrier's first superframe decodes",
                     later_call_superframe_decodes(&opts, &state), 1);

    /* A hard decode, which checks all 28 parity symbols, still proves the seed: a well-received all-zero ESS. */
    reset_session(&opts, &state);
    seed_site(&opts, &state, 0x456ULL);
    for (int i = 0; i < 96; i++) {
        state.ess_b[0][i] = 0;
        state.ess_b_llr[0][i] = 1000;
    }
    for (int i = 0; i < 168; i++) {
        ess_a[0][i] = 0;
        ess_a_llr[0][i] = 1000;
    }
    p25p2_process_ess(&opts, &state, 0);
    rc |= expect_int("a hard-decoded ESS proves the seed", state.p2_cc_verified, 1);
    rc |= expect_int("a hard-decoded ESS proves the seed's NAC", state.p2_proven_nac, 0x456);
    /* The proven seed is what the carrier sends: its WACN, SYSID and NAC are the received identity. */
    rc |= expect_int("the proven seed notes its parts", state.rx_id.valid,
                     DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_ACCESS);
    rc |= expect_int("the proven seed's network", (long long)state.rx_id.p25_wacn * 0x1000 + state.rx_id.p25_sysid,
                     0x1001);
    rc |= expect_int("the proven seed's NAC", state.rx_id.access, 0x456);

    /* Another system shared the carrier before (another NAC): the proven seed's NAC drops it, its network stays. */
    reset_session(&opts, &state);
    seed_site(&opts, &state, 0x456ULL);
    dsd_rxid_note_access(&state, DSD_RXID_FAMILY_P25, DSD_ACCESS_CODE_NAC, 0x111U);
    dsd_rxid_note_p25_network(&state, 0xAAAAAU, 0x222U);
    for (int i = 0; i < 96; i++) {
        state.ess_b[0][i] = 0;
        state.ess_b_llr[0][i] = 1000;
    }
    for (int i = 0; i < 168; i++) {
        ess_a[0][i] = 0;
        ess_a_llr[0][i] = 1000;
    }
    p25p2_process_ess(&opts, &state, 0);
    rc |= expect_int("co-channel: the proven seed's parts", state.rx_id.valid,
                     DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_ACCESS);
    rc |= expect_int("co-channel: the proven seed's network",
                     (long long)state.rx_id.p25_wacn * 0x1000 + state.rx_id.p25_sysid, 0x1001);
    rc |= expect_int("co-channel: the proven seed's NAC", state.rx_id.access, 0x456);

    /* A burst whose slot is out of range has no ESS_B, ESS_A or counters to read: the ESS path checks the slot once and
       decodes nothing, rather than indexing the slots' arrays with it. */
    static const int bad_slots[] = {-1, 2};
    for (size_t k = 0; k < sizeof bad_slots / sizeof bad_slots[0]; k++) {
        char tag[96];
        reset_session(&opts, &state);
        seed_site(&opts, &state, 0x456ULL);
        state.currentslot = bad_slots[k];
        p25p2_process_ess(&opts, &state, 0);
        DSD_SNPRINTF(tag, sizeof tag, "slot %d: no ESS decode is counted", bad_slots[k]);
        rc |= expect_int(tag, (long long)state.p25_p2_rs_ess_ok + (long long)state.p25_p2_rs_ess_err, 0);
        DSD_SNPRINTF(tag, sizeof tag, "slot %d: the seed is not proven", bad_slots[k]);
        rc |= expect_int(tag, state.p2_cc_verified, 0);
    }

    rc |= test_ess_b_new_call_first_2v(&opts, &state);
    rc |= test_ess_b_two_2vs(&opts, &state);
    for (int how = 0; how < CLOSE_COUNT; how++) {
        rc |= test_ess_b_closing_pdu(&opts, &state, how);
    }
    rc |= test_ess_b_controls(&opts, &state);
    rc |= test_ess_b_first_2v_after_an_end_steps_the_sync(&opts, &state);
    rc |= test_ess_b_closing_pdu_after_a_carrier_change(&opts, &state);
    rc |= test_ess_b_refused_end(&opts, &state, 0);
    rc |= test_ess_b_refused_end(&opts, &state, 1);

    rc |= test_ess_soft_retry_reach(&opts, &state);
    rc |= test_ess_random_words_fail(&opts, &state);

    dsd_signal_search_access_set(capture_access);
    rc |= test_ess_proof_notes_the_search(&opts, &state);
    rc |= test_ess_proof_renders_the_slots_again(&opts, &state);
    dsd_signal_search_access_set(NULL);

    dsd_state_ext_free_all(&state);
    if (rc == 0) {
        printf("P25_P2_ESS_CARRIER: OK\n");
    }
    return rc;
}
