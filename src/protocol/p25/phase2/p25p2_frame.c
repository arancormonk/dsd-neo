// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
 * p25p2_frame.c
 * Phase 2 TDMA Frame Processing
 *
 * original copyrights for portions used below (OP25 DUID table, MAC len table)
 *
 * LWVMOBILE
 * 2022-09 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/dsp/p25p2_sync_anchor.h>
#include <dsd-neo/fec/ez.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_lfsr.h>
#include <dsd-neo/protocol/p25/p25_traffic_activity.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_xcch.h>
#include <dsd-neo/protocol/p25/p25p2_frame.h>
#include <dsd-neo/protocol/p25/p25p2_soft.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/telemetry.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include "../p25_heard_tg.h"
#include "../p25_search_site.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/secret_redaction.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "p25p2_frame_internal.h"
#include "p25p2_seed_recover.h"
#include "p25p2_window_verdict.h"

extern int p2bit[4320];
extern int16_t p2llr[1400];
extern int16_t p2xllr[1400];
extern int ess_a[2][168];
extern int16_t ess_a_llr[2][168];

/* The voice burst being decoded, for the playout's per-burst verdict, and the policy verdict the decode gate already
   evaluated for it, if any (issue #651): the playout then needs no second policy evaluation. */
static uint32_t s_burst_serial = 0U;

static struct {
    uint32_t serial;
    int slot;
    int valid;
    dsd_p25p2_burst_decision decision;
} s_burst_verdict;

static void
p25p2_note_burst_verdict(int slot, const dsd_p25p2_burst_decision* decision) {
    s_burst_verdict.valid = decision != NULL;
    s_burst_verdict.serial = s_burst_serial;
    s_burst_verdict.slot = slot;
    if (decision) {
        s_burst_verdict.decision = *decision;
    }
}

static const dsd_p25p2_burst_decision*
p25p2_burst_verdict_for(int slot) {
    if (s_burst_verdict.valid && s_burst_verdict.serial == s_burst_serial && s_burst_verdict.slot == slot) {
        return &s_burst_verdict.decision;
    }
    return NULL;
}

// Clear per-slot audio gates, small audio rings, encryption indicators, and
// UI call banners for both logical slots. Intended for use on call teardown
// before returning to the control channel.
void
p25p2_teardown_call(dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return;
    }
    // Play what both slots still hold before the gates and crypto go: each queued frame carries the verdict it was
    // decoded with, so the tail of a short call plays in either output format (issue #651).
    if (opts) {
        dsd_p25p2_playout_drain(opts, state);
    }

    state->p25_p2_audio_allowed[0] = 0;
    state->p25_p2_audio_allowed[1] = 0;
    state->p25_p2_media_rejected[0] = 0;
    p25_sm_clear_rejected_slot(state, 0);
    state->p25_p2_media_rejected[1] = 0;
    p25_sm_clear_rejected_slot(state, 1);
    p25_crypto_reset_slot(state, 0);
    p25_crypto_reset_slot(state, 1);
    dsd_p25p2_playout_reset(state, -1);
    state->p25_p2_last_mac_active[0] = 0;
    state->p25_p2_last_mac_active[1] = 0;
    state->p25_p2_last_end_ptt[0] = 0;
    state->p25_p2_last_end_ptt[1] = 0;
    state->dmr_so = 0;
    state->dmr_soR = 0;
    state->payload_algid = 0;
    state->payload_keyid = 0;
    state->payload_miP = 0ULL;
    state->payload_algidR = 0;
    state->payload_keyidR = 0;
    state->payload_miN = 0ULL;
}

//DUID Look Up Table from OP25
static const int16_t duid_lookup[256] = {
    //128 triggers false 4V on bad signal
    0,  0,  0,  -1, 0,  -1, -1, 1,  0,  -1, -1, 4,  -1, 8,  2,  -1, 0,  -1, -1, 1,  -1, 1,  1,  1,  -1, 3,  9,  -1, 5,
    -1, -1, 1,  0,  -1, -1, 10, -1, 6,  2,  -1, -1, 3,  2,  -1, 2,  -1, 2,  2,  -1, 3,  7,  -1, 11, -1, -1, 1,  3,  3,
    -1, 3,  -1, 3,  2,  -1, 0,  -1, -1, 4,  -1, 6,  12, -1, -1, 4,  4,  4,  5,  -1, -1, 4,  -1, 13, 7,  -1, 5,  -1, -1,
    1,  5,  -1, -1, 4,  5,  5,  5,  -1, -1, 6,  7,  -1, 6,  6,  -1, 6,  14, -1, -1, 4,  -1, 6,  2,  -1, 7,  -1, 7,  7,
    -1, 6,  7,  -1, -1, 3,  7,  -1, 5,  -1, -1, 15, -1, -1, -1, 10, -1, 8,  12, -1, -1, 8,  9,  -1, 8,  8,  -1, 8,  -1,
    13, 9,  -1, 11, -1, -1, 1,  9,  -1, 9,  9,  -1, 8,  9,  -1, -1, 10, 10, 10, 11, -1, -1, 10, 14, -1, -1, 10, -1, 8,
    2,  -1, 11, -1, -1, 10, 11, 11, 11, -1, -1, 3,  9,  -1, 11, -1, -1, 15, -1, 13, 12, -1, 12, -1, 12, 12, 14, -1, -1,
    4,  -1, 8,  12, -1, 13, 13, -1, 13, -1, 13, 12, -1, -1, 13, 9,  -1, 5,  -1, -1, 15, 14, -1, -1, 10, -1, 6,  12, -1,
    14, 14, 14, -1, 14, -1, -1, 15, -1, 13, 7,  -1, 11, -1, -1, 15, 14, -1, -1, 15, -1, 15, 15, 15,
};

static const uint8_t duid_canonical[16] = {
    0x00U, 0x17U, 0x2EU, 0x39U, 0x4BU, 0x5CU, 0x65U, 0x72U, 0x8DU, 0x9AU, 0xA3U, 0xB4U, 0xC6U, 0xD1U, 0xE8U, 0xFFU,
};

static int
p25p2_duid_is_exact(uint8_t received, int decoded) {
    return decoded >= 0 && decoded < 16 && received == duid_canonical[decoded];
}

static int
p25p2_duid_080_soft_allowed(const uint8_t reliab8[8], int threshold) {
    if (reliab8 == NULL || (int)reliab8[0] >= threshold) {
        return 0;
    }
    for (int i = 1; i < 8; i++) {
        if ((int)reliab8[i] < threshold) {
            return 0;
        }
    }
    return 1;
}

static int
p25p2_duid_hamming8(uint8_t a, uint8_t b) {
    uint8_t diff = (uint8_t)(a ^ b);
    int count = 0;
    for (int i = 0; i < 8; i++) {
        count += (diff >> i) & 1U;
    }
    return count;
}

static int
p25p2_duid_flip_cost(uint8_t received, uint8_t candidate, const uint8_t reliab8[8], int threshold) {
    int cost = 0;
    for (int i = 0; i < 8; i++) {
        uint8_t mask = (uint8_t)(1U << (7 - i));
        if ((received & mask) != (candidate & mask)) {
            if ((int)reliab8[i] >= threshold) {
                return 999999;
            }
            cost += (int)reliab8[i];
        }
    }
    return cost;
}

int
p25p2_duid_lookup_soft(uint8_t received, const uint8_t* reliab8) {
    int hard = duid_lookup[received];
    if (reliab8 == NULL || p25p2_duid_is_exact(received, hard)) {
        return hard;
    }

    int thresh = p25p2_soft_erasure_threshold();
    if (received == 0x80U && !p25p2_duid_080_soft_allowed(reliab8, thresh)) {
        return hard;
    }

    int best_decoded = hard;
    int best_cost = 999999;
    int tied_best = 0;
    for (int decoded = 0; decoded < 16; decoded++) {
        uint8_t candidate = duid_canonical[decoded];
        int distance = p25p2_duid_hamming8(received, candidate);
        if (distance < 1 || distance > 2) {
            continue;
        }
        if (received == 0x80U && decoded != 0) {
            continue;
        }
        int cost = p25p2_duid_flip_cost(received, candidate, reliab8, thresh);
        if (cost >= 999999) {
            continue;
        }
        if (cost < best_cost) {
            best_cost = cost;
            best_decoded = decoded;
            tied_best = 0;
        } else if (cost == best_cost && decoded != best_decoded) {
            tied_best = 1;
        }
    }
    if (tied_best) {
        return hard;
    }
    return best_decoded;
}

//4V and 2V deinterleave schedule
static const int c0[25] = {23, 5, 22, 4, 21, 3, 20, 2, 19, 1, 18, 0, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6};

static const int c1[24] = {10, 9, 8, 7, 6, 5, 22, 4, 21, 3, 20, 2, 19, 1, 18, 0, 17, 16, 15, 14, 13, 12, 11};

static const int c2[12] = {3, 2, 1, 0, 10, 9, 8, 7, 6, 5, 4};

static const int c3[15] = {13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};

static const int csubset[73] = {0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 3, 0, 0, 1, 3,
                                0, 1, 1, 3, 0, 1, 1, 3, 0, 1, 1, 3, 0, 1, 1, 3, 0, 1, 1, 3, 0, 1, 2, 3,
                                0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3};

static const int* w;

static char ambe_fr1[4][24] = {0};
static char ambe_fr2[4][24] = {0};
static char ambe_fr3[4][24] = {0};
static char ambe_fr4[4][24] = {0};

/* The timeslot being dispatched within the four a processP2() call collects (0-3). It is not a superframe position:
   that is (p2_scramble_offset + ts_counter) % 12. */
static int ts_counter = 0;
int p2bit[4320] = {0};             //4320
static uint8_t p2lbit[8640] = {0}; //bits generated by LFSR scrambler, doubling up for offset roll-over
static int p2xbit[4320] = {0};     //bits xored from p2bit and p2lbit

/* The seed p25p2_process_frame_scramble() descrambled the buffered superframe with (issue #575). Its bursts are then
   decoded one after another, and a network status broadcast in an earlier one may replace the seed in force before a
   later one decodes (only one that passed its CRC: under -F a failed one still reaches the VPDU decoder, which changes
   no seed from it, p25p2_vpdu_system_tables_writable()). */
static struct {
    uint64_t wacn;
    uint64_t sysid;
    uint64_t nac;
    int valid;
} s_descramble_seed;

/* The carrier count (state->carrier_seq) the last superframe was collected on, once one was (issue #575). */
static struct {
    uint32_t seq;
    int valid;
} s_superframe_carrier;

/* Per-bit soft metrics for captured 700 dibits (1400 bits). */
int16_t p2llr[1400] = {0};  /* bit LLRs before descramble */
int16_t p2xllr[1400] = {0}; /* bit LLRs after descramble */

static int dibit = 0;
static int vc_counter = 0;
static int framing_counter = 0;

static int isch_decoded = -1;
static uint8_t p2_duid[8] = {0};
/* p2_duid as one byte, MSB first, as p25p2_duid_read() assembled it for its lookup. */
static uint8_t p2_duid_received = 0U;
static int16_t duid_decoded = -1;
/* 1 only while the DUID dispatch runs a voice burst (p25p2_duid_dispatch_voice()): a burst run outside it carries no
   DUID verdict. Such a burst whose DUID bits were its codeword exactly, with no hard or soft correction, is the only
   traffic that proves a voice user's group (issue #903). */
static int s_voice_dispatched = 0;

static int ess_b[2][96] = {0}; //96 bits for 4 - 24 bit ESS_B fields starting bit 168 (RS 44,16,29)
int ess_a[2][168] = {0};       //ESS_A 1 (96 bit) and 2 (72 bit) fields, starting at bit 168 and bit 266 (RS Parity)
int16_t ess_a_llr[2][168] = {0};

static int facch[2][156] = {0};
static int facch_rs[2][114] = {0};

static int sacch[2][180] = {0};
static int sacch_rs[2][132] = {0};

static dsd_vocoder_soft_bit
p25p2_soft_bit_from_abs_bit(int abs_bit) {
    if (abs_bit < 0 || abs_bit >= 1400) {
        return dsd_vocoder_soft_bit_from_hard_llr(0, 0);
    }
    return dsd_vocoder_soft_bit_from_hard_llr(p2xbit[abs_bit], p2xllr[abs_bit]);
}

/* The token taken when p25p2_process_duid() began dispatching the collected superframe. */
static p25p2_retune_token s_window_token;

/* Window continuity (issue #651). A window is the four timeslots processP2() collects after a 20-dibit sync; the next
   one starts 4 timeslots later unless a missed sync skipped some, which the symbol count measures (180 dibits a
   timeslot). */
enum {
    P25P2_SYNC_DIBITS = 20,
    P25P2_TIMESLOT_DIBITS = 180,
    P25P2_WINDOW_DIBITS = 700,
};

static struct {
    int valid;
    uint32_t carrier_seq;
    p25p2_retune_token token;
    int start;           /* superframe timeslot of the window's timeslot 0 */
    uint32_t end_symbol; /* dsd_state::symbolcnt after its last dibit */
} s_prev_window;

/* A channel-1 I-ISCH in the window being collected set p2_scramble_offset. */
static int s_isch_located = 0;

/* The start (0-11) the channel-0 I-ISCHs of the window being collected name (p25p2_window_isch_ch0_start()), kept apart
   from channel 1's: P25P2_CH0_NONE, or P25P2_CH0_CONFLICT once two of them name different ones. */
enum {
    P25P2_CH0_NONE = -1,
    P25P2_CH0_CONFLICT = -2,
};

static int s_isch_ch0_start = P25P2_CH0_NONE;

/* The window being dispatched proved the carrier P25: a MAC PDU of it passed its CRC, or a tolerant sync opened it and
   its verdict passed. Reported to the CQPSK timing loop when the window is done (p25p2_window_done()). */
static int s_window_proves_p25 = 0;

// Reset all P25P2 frame processing global state variables.
// This must be called when tuning to a new P25P2 voice channel to clear stale
// data from the previous channel that would otherwise cause decode failures.
// The issue manifests as: first P25P2 tune works, but subsequent voice channel
// grants fail to lock with tanking EVM/SNR until retune to P25P1 control channel.
//
// A tune accepted while a superframe is dispatched runs this from inside the dispatch loop, whose loop variable is
// ts_counter: the token change it makes is what stops that loop (issue #651).
void
p25_p2_frame_reset(void) {
    p25p2_retune_note_frame_reset();
    s_prev_window.valid = 0;
    s_isch_located = 0;
    s_isch_ch0_start = P25P2_CH0_NONE;
    // Reset counters
    ts_counter = 0;
    vc_counter = 0;
    framing_counter = 0;
    dibit = 0;

    // Reset bit buffers (stale data from previous channel causes decode failures)
    DSD_MEMSET(p2bit, 0, sizeof(p2bit));
    DSD_MEMSET(p2lbit, 0, sizeof(p2lbit));
    DSD_MEMSET(p2xbit, 0, sizeof(p2xbit));

    // Reset soft-decision buffers
    DSD_MEMSET(p2llr, 0, sizeof(p2llr));
    DSD_MEMSET(p2xllr, 0, sizeof(p2xllr));

    // Reset decoded state
    isch_decoded = -1;
    DSD_MEMSET(p2_duid, 0, sizeof(p2_duid));
    p2_duid_received = 0U;
    duid_decoded = -1;

    // Nothing in the buffers was descrambled with any seed now, or collected on any carrier (issue #575).
    DSD_MEMSET(&s_descramble_seed, 0, sizeof(s_descramble_seed));
    DSD_MEMSET(&s_superframe_carrier, 0, sizeof(s_superframe_carrier));

    // Reset ESS buffers (stale ESS_A/ESS_B from previous channel corrupts new channel)
    DSD_MEMSET(ess_a, 0, sizeof(ess_a));
    DSD_MEMSET(ess_b, 0, sizeof(ess_b));
    DSD_MEMSET(ess_a_llr, 0, sizeof(ess_a_llr));

    // Reset FACCH/SACCH buffers
    DSD_MEMSET(facch, 0, sizeof(facch));
    DSD_MEMSET(facch_rs, 0, sizeof(facch_rs));
    DSD_MEMSET(sacch, 0, sizeof(sacch));
    DSD_MEMSET(sacch_rs, 0, sizeof(sacch_rs));

    // Reset AMBE frame buffers
    DSD_MEMSET(ambe_fr1, 0, sizeof(ambe_fr1));
    DSD_MEMSET(ambe_fr2, 0, sizeof(ambe_fr2));
    DSD_MEMSET(ambe_fr3, 0, sizeof(ambe_fr3));
    DSD_MEMSET(ambe_fr4, 0, sizeof(ambe_fr4));
}

//store an entire p2 superframe worth of dibits into a bit buffer
static void
p2_dibit_buffer(dsd_opts* opts, dsd_state* state) {
    for (int i = 0; i < 700; i++) //4 Timeslots minus sync
    {
        dsd_dibit_soft_t soft;

        /* Capture hard dibits and per-bit soft metrics in parallel. */
        dibit = getDibitSoft(opts, state, &soft);

        //dibit inversion is handled internally when the sync type is inverted
        p2bit[((size_t)i * 2)] = (dibit >> 1) & 1;
        p2bit[((size_t)i * 2) + 1] = (dibit & 1);

        /* Store signed reliability for each hard-decision bit. */
        p2llr[(i * 2) + 0] = soft.llr[0];
        p2llr[(i * 2) + 1] = soft.llr[1];
    }
}

/* A burst descrambled with the seed (WACN, SYSID, p2_cc) passed its checks, which bits descrambled with a wrong seed
   fail: p2_cc is the NAC this carrier runs on (issue #575). An ESS needs its Reed-Solomon check (RS(44,16,29)); a
   FACCH, SACCH or LCCH needs its MAC checksum as well (issue #804: the FACCH code alone let a wrong seed through about
   once in a thousand bursts). It proves the seed the buffer was descrambled with, so the seed in force is proven only
   while it is still that one.

   The seed's NAC is the carrier's proven NAC from here, the latest proof winning (issue #802): a network status naming
   another NAC may have proven that one before. A call's row reads the live NAC only while the call is active, and the
   burst that proves the seed may carry the MAC_END_PTT that ends it, dispatched right after: the slots are rendered
   when the seed is newly verified or the proven NAC changes, before the burst's MAC PDU, so the row of the call that
   burst ends keeps the NAC it proved. A change ends a call heard under the NAC before it, as any change of a call's
   received identity does, with its row reading that NAC; the burst's MAC PDU then opens the next call under the new
   one. */
static void
p25p2_note_seed_proven(dsd_opts* opts, dsd_state* state) {
    if (s_descramble_seed.valid && s_descramble_seed.wacn == state->p2_wacn
        && s_descramble_seed.sysid == state->p2_sysid && s_descramble_seed.nac == state->p2_cc) {
        const int newly_verified = state->p2_cc_verified == 0U;
        state->p2_cc_verified = 1U;
        const int newly_proven = p25_search_note_proven_nac(state, s_descramble_seed.nac) || newly_verified;
        /* The burst decoded under the whole seed, so the carrier sends with this WACN, SYSID and NAC: the received
           identity, however the seed was set. The NAC first: another NAC drops the old system, not this one. */
        if (s_descramble_seed.nac != 0U && s_descramble_seed.nac < 0xFFFU) {
            dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC,
                                 (uint16_t)s_descramble_seed.nac);
        }
        dsd_rxid_note_p25_network(state, (uint32_t)s_descramble_seed.wacn, (uint16_t)s_descramble_seed.sysid);
        p25p2_seed_recover_note_proven(state, ((uint64_t)s_descramble_seed.wacn << 24)
                                                  | ((uint64_t)s_descramble_seed.sysid << 12)
                                                  | (uint64_t)s_descramble_seed.nac);
        if (newly_proven) {
            dsd_event_sync_slot(opts, state, 0U);
            dsd_event_sync_slot(opts, state, 1U);
        }
    }
}

/* A Reed-Solomon block of the window decoded with its parity check kept (no soft erasures, which can use all of it up),
   and a FACCH, SACCH or LCCH passed its MAC checksum too: noise passing a sync word does not get here, so the carrier
   is P25 Phase 2, two-slot TDMA (dsd_state::tdma_carrier).
   processP2() drops a window a carrier boundary split or an input interruption cut before any block decodes. */
static void
p25p2_note_tdma_carrier(dsd_state* state) {
    state->tdma_carrier = 1U;
}

void
p25p2_process_frame_scramble(dsd_opts* opts, const dsd_state* state) {
    UNUSED(opts);

    //The bits of the scramble sequence corresponding to signal bits that are not scrambled or not used are discarded.
    //descramble frame scrambled by LFSR of WACN, SysID, and CC(NAC)
    p25p2_generate_scramble_bits(state->p2_wacn, state->p2_sysid, state->p2_cc, p2lbit, 4320U);
    DSD_MEMCPY(p2lbit + 4320, p2lbit, 4320U * sizeof(p2lbit[0]));
    s_descramble_seed.wacn = state->p2_wacn;
    s_descramble_seed.sysid = state->p2_sysid;
    s_descramble_seed.nac = state->p2_cc;
    s_descramble_seed.valid = 1;

    for (int i = 0; i < 4300; i++) {
        //offset by 20 for sync, then 360 for each ts frame off from start of superframe
        p2xbit[i] = p2bit[i] ^ p2lbit[i + 20 + (360 * state->p2_scramble_offset)];
    }

    /* Descrambling preserves confidence magnitude but flips LLR sign when the
       scramble bit inverts the hard bit. Only the captured 1400 bits have
       valid soft metrics. */
    DSD_MEMSET(p2xllr, 0, sizeof(p2xllr));
    for (int i = 0; i < 1400; i++) {
        p2xllr[i] = p2lbit[i + 20 + (360 * state->p2_scramble_offset)] ? (int16_t)-p2llr[i] : p2llr[i];
    }
}

/* The soft-erasure ceilings: how many sent symbols, besides the punctured ones, the retry ladder may erase (issue #804).
   With e extra erasures a random word passes the shortened code's bounded-distance decode with probability
     P_RS(e) ~ sum_{i <= floor(r_e / 2)} C(n', i) * 63^i / 64^r_e,
   n' = 45 - e and r_e = 19 - e unerased sent symbols and check symbols for FACCH, 52 - e and 22 - e for SACCH. The
   ladder tries e = 0, 1, 2, ... in turn, so a burst passes RS somewhere on it with at most the sum over its rungs; the
   largest ceiling that keeps that sum within 1e-6 per burst is 4 for FACCH (sum to e = 4: 4.85e-7; e = 5 would add
   3.81e-6) and 6 for SACCH (sum to e = 6: 9.27e-7; e = 7 would add 1.45e-7, past 1e-6). The MAC CRC's further 2^-12
   holds for a random payload only: under a wrong seed the verdict is fixed per (seed, superframe slot), so the bound is
   per (seed, slot), not per repeated burst. */
enum {
    P25P2_RS_ERASURE_CAPACITY = 28,
    P25P2_FACCH_FIXED_ERASURES_COUNT = 9,
    P25P2_SACCH_FIXED_ERASURES_COUNT = 6,
    P25P2_FACCH_MAX_SOFT_ERASURES = 4,
    P25P2_SACCH_MAX_SOFT_ERASURES = 6,
    P25P2_ACCH_MAX_PAYLOAD_BITS = 180,
};

/* The punctured RS(63,35) parity symbols, never sent. The shortened symbols (FACCH 0..8, SACCH 0..4) are known
   zeros, not erasures: erasing them as well cost FACCH 4 of its 9 correctable errors and SACCH 3 of 11. */
static const int P25P2_FACCH_FIXED_ERASURES[P25P2_FACCH_FIXED_ERASURES_COUNT] = {
    54, 55, 56, 57, 58, 59, 60, 61, 62,
};
static const int P25P2_SACCH_FIXED_ERASURES[P25P2_SACCH_FIXED_ERASURES_COUNT] = {
    57, 58, 59, 60, 61, 62,
};

/* One Reed-Solomon format of the retry ladder: FACCH, or SACCH (which an LCCH shares). */
typedef struct {
    int payload_bits;
    const int* fixed_erasures;
    int n_fixed;
    int max_soft;
    int (*decode)(int* payload, int* parity, const int* erasures, int n_erasures);
    int (*rank)(int ts_counter, int scrambled, int* erasures, int n_fixed, int max_add);
} p25p2_acch_code;

static const p25p2_acch_code P25P2_FACCH_CODE = {
    .payload_bits = 156,
    .fixed_erasures = P25P2_FACCH_FIXED_ERASURES,
    .n_fixed = P25P2_FACCH_FIXED_ERASURES_COUNT,
    .max_soft = P25P2_FACCH_MAX_SOFT_ERASURES,
    .decode = ez_rs28_facch,
    .rank = p25p2_facch_soft_erasures,
};
static const p25p2_acch_code P25P2_SACCH_CODE = {
    .payload_bits = 180,
    .fixed_erasures = P25P2_SACCH_FIXED_ERASURES,
    .n_fixed = P25P2_SACCH_FIXED_ERASURES_COUNT,
    .max_soft = P25P2_SACCH_MAX_SOFT_ERASURES,
    .decode = ez_rs28_sacch,
    .rank = p25p2_sacch_soft_erasures,
};

int
p25p2_acch_checksum_ok(p25p2_acch_kind kind, const int* payload) {
    if (payload == NULL) {
        return 0;
    }
    switch (kind) {
        case P25P2_ACCH_FACCH: return crc12_xb_bridge(payload, 156 - 12) == 0;
        case P25P2_ACCH_SACCH: return crc12_xb_bridge(payload, 180 - 12) == 0;
        case P25P2_ACCH_LCCH: return crc16_lb_bridge(payload, 164) == 0;
        default: return 0;
    }
}

/* The first word of the ladder that passed RS but failed its checksum: what the burst dispatches when no rung passes
   both, as it did before the checksum was part of the ladder, so the MAC PDU's own CRC check (and -F's fallback for a
   MAC_SIGNAL) sees the word it always saw. */
typedef struct {
    int found;
    int ec;
    int soft_erasures;
    int payload[P25P2_ACCH_MAX_PAYLOAD_BITS];
} p25p2_acch_rs_only;

/* One rung: the received payload decoded with the first @p n_erasures erasures. Returns the decode's correction count
   when it passed RS and the checksum, -1 otherwise (a word that passed RS alone is kept in @p rs_only, the first one
   only). */
static int
p25p2_acch_rung(const p25p2_acch_code* code, p25p2_acch_kind kind, const int* received, int* payload, int* parity,
                const int* erasures, int n_erasures, p25p2_acch_rs_only* rs_only) {
    const size_t payload_size = (size_t)code->payload_bits * sizeof(payload[0]);
    DSD_MEMCPY(payload, received, payload_size);
    const int ec = code->decode(payload, parity, erasures, n_erasures);
    if (ec < 0) {
        return -1;
    }
    if (p25p2_acch_checksum_ok(kind, payload)) {
        return ec;
    }
    if (!rs_only->found) {
        rs_only->found = 1;
        rs_only->ec = ec;
        rs_only->soft_erasures = n_erasures - code->n_fixed;
        DSD_MEMCPY(rs_only->payload, payload, payload_size);
    }
    return -1;
}

/* The retry ladder (issue #804): the punctured symbols erased, then one more of the least reliable sent symbols at a
   time, up to the format's ceiling. The first rung whose word passes RS and its checksum is the burst; a
   miscorrection whose checksum fails no longer stops the ladder before a later rung recovers what was sent. Returns
   the correction count (>= 0) of the word left in @p payload, with @p verdict saying what it passed; < 0 with the
   received payload kept when no rung passed RS. Computed before anything acts on the burst. */
static int
p25p2_acch_decode_ranked(const p25p2_acch_code* code, p25p2_acch_kind kind, int scrambled, int* payload, int* parity,
                         p25p2_acch_verdict* verdict) {
    int received[P25P2_ACCH_MAX_PAYLOAD_BITS];
    const size_t payload_size = (size_t)code->payload_bits * sizeof(payload[0]);
    DSD_MEMCPY(received, payload, payload_size);
    p25p2_acch_rs_only rs_only = {0};
    *verdict = (p25p2_acch_verdict){.kind = kind};

    int erasures[P25P2_RS_ERASURE_CAPACITY] = {0};
    DSD_MEMCPY(erasures, code->fixed_erasures, (size_t)code->n_fixed * sizeof(erasures[0]));
    int ec = p25p2_acch_rung(code, kind, received, payload, parity, erasures, code->n_fixed, &rs_only);
    int soft_erasures = 0;
    /* A received word that is already a codeword (rung 0 changed nothing) decodes to itself on every later rung, so
       its failed checksum stays failed: no rung is worth trying. */
    const int received_is_codeword = rs_only.found && rs_only.ec == 0;
    if (ec < 0 && !received_is_codeword) {
        const int n_erasures = code->rank(ts_counter, scrambled, erasures, code->n_fixed, code->max_soft);
        for (int n = code->n_fixed + 1; n <= n_erasures && ec < 0; n++) {
            ec = p25p2_acch_rung(code, kind, received, payload, parity, erasures, n, &rs_only);
            soft_erasures = n - code->n_fixed;
        }
    }
    if (ec >= 0) {
        verdict->rs_ok = 1;
        verdict->soft_erasures = soft_erasures;
        verdict->checksum_ok = 1;
        return ec;
    }
    if (rs_only.found) {
        DSD_MEMCPY(payload, rs_only.payload, payload_size);
        verdict->rs_ok = 1;
        verdict->soft_erasures = rs_only.soft_erasures;
        return rs_only.ec;
    }
    DSD_MEMCPY(payload, received, payload_size);
    return -1;
}

/* A burst whose RS decode kept its parity check and whose MAC checksum passed: noise passing a sync word does not get
   here, so the carrier is two-slot TDMA, and a scrambled one proves the seed it was descrambled with. Runs before the
   burst's MAC PDU (which may end the call the proof belongs to), never from a checksum -F relaxed. */
static void
p25p2_acch_note_verdict(dsd_opts* opts, dsd_state* state, const p25p2_acch_verdict* verdict, int scrambled) {
    if (!verdict->rs_ok || verdict->soft_erasures != 0 || !verdict->checksum_ok) {
        return;
    }
    if (scrambled) {
        p25p2_note_seed_proven(opts, state);
    }
    p25p2_note_tdma_carrier(state);
}

/* A FACCH or SACCH whose real checksum passed is CRC-checked P25 traffic, whatever MAC it carries: Signal search
   evidence for the voice slot its MAC belongs to (issue #804), a decode that leaned on soft erasures included, never a
   word -F let through. Before the MAC PDU, which may move the receiver elsewhere. An LCCH is control channel signalling
   and reports itself as that (p25_sm_note_validated_cc() at its CRC-16). */
static void
p25p2_acch_note_evidence(const dsd_opts* opts, dsd_state* state, const p25p2_acch_verdict* verdict, int mac_slot) {
    if (verdict->checksum_ok && verdict->kind != P25P2_ACCH_LCCH) {
        p25_sm_note_traffic_activity(state, mac_slot);
    }
    /* Any of them, an LCCH too, is P25 on the carrier: proof for the CQPSK timing loop, and activity to a scan quiet
       check (issue #834). */
    if (verdict->checksum_ok) {
        s_window_proves_p25 = 1;
        dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
    }
}

/* FACCH bits of window timeslot ts_counter, from p2bit (unscrambled, S-OEMI) or p2xbit (descrambled). */
static void
p25p2_gather_facch(const int* bits, int slot) {
    const int base = ts_counter * 360;
    for (int i = 0; i < 72; i++) {
        facch[slot][i] = bits[i + 2 + base];
    }
    //skip DUID 1
    for (int i = 0; i < 62; i++) {
        facch[slot][i + 72] = bits[i + 76 + base];
    }
    //skip sync
    for (int i = 0; i < 22; i++) {
        facch[slot][i + 134] = bits[i + 180 + base];
    }
    //gather FACCH RS parity bits
    for (int i = 0; i < 42; i++) {
        facch_rs[slot][i] = bits[i + 202 + base];
    }
    //skip DUID 3
    for (int i = 0; i < 72; i++) {
        facch_rs[slot][i + 42] = bits[i + 246 + base];
    }
}

/* SACCH (or LCCH) bits of window timeslot ts_counter, from p2bit (I-OEMI) or p2xbit (descrambled). */
static void
p25p2_gather_sacch(const int* bits, int slot) {
    const int base = ts_counter * 360;
    for (int i = 0; i < 72; i++) {
        sacch[slot][i] = bits[i + 2 + base];
    }
    //skip DUID 1
    for (int i = 0; i < 108; i++) {
        sacch[slot][i + 72] = bits[i + 76 + base];
    }
    //start collecting parity
    for (int i = 0; i < 60; i++) {
        sacch_rs[slot][i] = bits[i + 184 + base];
    }
    //skip DUID 3
    for (int i = 0; i < 72; i++) {
        sacch_rs[slot][i + 60] = bits[i + 246 + base];
    }
}

/* A FACCH of window timeslot ts_counter: its MAC belongs to the burst's own slot. */
static void
p25p2_process_facch(dsd_opts* opts, dsd_state* state, int scrambled) {
    const int slot = state->currentslot;
    p25p2_gather_facch(scrambled ? p2xbit : p2bit, slot);

    p25p2_acch_verdict verdict;
    const int ec =
        p25p2_acch_decode_ranked(&P25P2_FACCH_CODE, P25P2_ACCH_FACCH, scrambled, facch[slot], facch_rs[slot], &verdict);
    if (verdict.soft_erasures > 0) {
        state->p25_p2_soft_erasure_ok++;
    }

    if (ec >= 0) {
        state->p25_p2_rs_facch_ok++;
        state->p25_p2_rs_facch_corr += (unsigned int)ec;
        p25p2_acch_note_verdict(opts, state, &verdict, scrambled);
        p25p2_acch_note_evidence(opts, state, &verdict, slot);
        /* Feedback: RS OK */
#ifdef USE_RADIO
        dsd_rtl_stream_metrics_hook_p25p2_err_update(slot, 1, 0, 0, 0, 0);
#endif
        state->p2_is_lcch = 0;
        state->p2_mac_scrambled = (uint8_t)(scrambled != 0);
        process_FACCH_MAC_PDU(opts, state, facch[slot]);
        state->p2_mac_scrambled = 0U;
    } else {
        state->p25_p2_rs_facch_err++;
        DSD_FPRINTF(stderr, "%s", scrambled ? " R-S ERR Fs" : " R-S ERR Fc");
        /* Feedback: RS ERR */
#ifdef USE_RADIO
        dsd_rtl_stream_metrics_hook_p25p2_err_update(slot, 0, 1, 0, 0, 0);
#endif
    }
}

/* Whether the timeslot being dispatched was an LCCH whose CRC-16 passed: the only burst that keeps its logical channel's
   multi-fragment assembly going. */
static int s_ts_lcch_checked = 0;

/* A burst of logical channel @p lch was lost, failed or was no LCCH with a good CRC-16: the multi-fragment message an
   LCCH on that channel was assembling cannot continue, since its fragments come in consecutive bursts of the channel
   (TIA-102.BBAD-A §3). The VPDU keeps one assembly per logical channel. */
static void
p25p2_lcch_stream_break(dsd_state* state, int lch) {
    DSD_MEMSET(&state->p25_mac_frag[lch & 1], 0, sizeof(state->p25_mac_frag[0]));
}

/* A SACCH or LCCH of window timeslot ts_counter (a SACCH's MAC belongs to the other slot). The burst's kind holds for
   its MAC PDU only: p2_is_lcch is set for that PDU and cleared after it, so an LCCH whose decode failed cannot make
   the next burst of the window an LCCH (issue #804). Its transport (p2_mac_scrambled) is set and cleared the same way,
   as for a FACCH. */
static void
p25p2_process_sacch(dsd_opts* opts, dsd_state* state, int scrambled, p25p2_acch_kind kind) {
    const int slot = state->currentslot;
    p25p2_gather_sacch(scrambled ? p2xbit : p2bit, slot);

    p25p2_acch_verdict verdict;
    const int ec = p25p2_acch_decode_ranked(&P25P2_SACCH_CODE, kind, scrambled, sacch[slot], sacch_rs[slot], &verdict);
    if (verdict.soft_erasures > 0) {
        state->p25_p2_soft_erasure_ok++;
    }

    if (ec >= 0) {
        state->p25_p2_rs_sacch_ok++;
        state->p25_p2_rs_sacch_corr += (unsigned int)ec;
        p25p2_acch_note_verdict(opts, state, &verdict, scrambled);
        p25p2_acch_note_evidence(opts, state, &verdict, p25_sacch_to_voice_slot(slot));
        /* Feedback: RS OK */
#ifdef USE_RADIO
        dsd_rtl_stream_metrics_hook_p25p2_err_update(slot, 0, 0, 1, 0, 0);
#endif
        state->p2_is_lcch = kind == P25P2_ACCH_LCCH;
        s_ts_lcch_checked = kind == P25P2_ACCH_LCCH && verdict.checksum_ok;
        state->p2_mac_scrambled = (uint8_t)(scrambled != 0);
        process_SACCH_MAC_PDU(opts, state, sacch[slot]);
        state->p2_mac_scrambled = 0U;
        state->p2_is_lcch = 0;
    } else {
        state->p25_p2_rs_sacch_err++;
        DSD_FPRINTF(stderr, "%s", scrambled ? " R-S ERR Ss" : " R-S ERR Sc");
        /* Feedback: RS ERR */
#ifdef USE_RADIO
        dsd_rtl_stream_metrics_hook_p25p2_err_update(slot, 0, 0, 0, 1, 0);
#endif
    }
}

void
p25p2_process_facchc(dsd_opts* opts, dsd_state* state, int timeslot_index) {
    ts_counter = timeslot_index;
    p25p2_process_facch(opts, state, 0);
}

void
p25p2_process_sacchc(dsd_opts* opts, dsd_state* state, int timeslot_index) {
    ts_counter = timeslot_index;
    p25p2_process_sacch(opts, state, 0, P25P2_ACCH_SACCH);
}

/* Collected ISCH @p framing_index (0-2) of the window in p2bit: a decoded I-ISCH sets the channel number, a channel-1
   one the descrambler offset, and a channel-0 one the start p25p2_window_position() may fall back on. A window collects
   only the ISCHs after its timeslots 0-2 (the fourth is the next sync, which processP2() does not read), so any other
   index changes nothing. A decoded I-ISCH, a codeword of the distance-14 code, is activity to a scan quiet check
   (issue #834); the S-ISCH, the sync word itself, is not. */
void
p25p2_process_isch(const dsd_opts* opts, dsd_state* state, int framing_index) {
    framing_counter = framing_index;

    // -2 for the S-ISCH word or nothing decoded
    isch_decoded = p25p2_window_isch_soft_decode(p2bit, p2llr, framing_counter);
    if (isch_decoded > -1) {
        dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
        state->p2_vch_chan_num = (isch_decoded >> 5) & 0x3;
        //relative position to the only chan 1 we should see
        const int offset = p25p2_window_isch_offset(isch_decoded, framing_counter);
        if (offset >= 0) {
            state->p2_scramble_offset = offset;
            s_isch_located = 1;
        }
        const int ch0_start = p25p2_window_isch_ch0_start(isch_decoded, framing_counter);
        if (ch0_start >= 0) {
            const int agrees = s_isch_ch0_start == P25P2_CH0_NONE || s_isch_ch0_start == ch0_start;
            s_isch_ch0_start = agrees ? ch0_start : P25P2_CH0_CONFLICT;
        }
    }

    isch_decoded = -1; //reset to bad value after running
}

static void DSD_ATTR_USED
p25p2_emit_voice_activity(dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return;
    }
    int slot = state->currentslot & 1;
    if (opts && opts->trunk_tune_enc_calls == 0 && p25_crypto_companion_suppressed(state, slot)) {
        return;
    }
    p25_sm_emit_active(opts, state, slot);
    /* Traffic whose DUID matched exactly proves the group a voice user of its call named (issue #903). Asked only while
       one waits on the slot: a burst otherwise costs this field check. */
    if (s_voice_dispatched && state->p25_p2_heard_vu_epoch[slot] != 0U
        && p25p2_duid_is_exact(p2_duid_received, duid_decoded)) {
        p25p2_heard_tg_traffic(opts, state, (uint8_t)slot);
    }
    /* Only traffic the receive policy admits holds the voice channel (issue #637). */
    if (dsd_receive_allows(opts, state, DSD_SYNC_P25P2_POS, slot)) {
        state->last_vc_sync_time = dsd_decode_time();
        state->last_vc_sync_time_m = dsd_decode_now_mono_s();
    }
}

static int
p25p2_voice_crypto_is_authoritatively_clear(const dsd_state* state, int slot) {
    if (!state || slot < 0 || slot > 1) {
        return 0;
    }

    const int algid = (slot == 0) ? state->payload_algid : state->payload_algidR;
    if (algid == 0x80) {
        return 1;
    }

    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.kind == DSD_CALL_KIND_PRIVATE_VOICE || call.ota_target_id > INT_MAX) {
        return 0;
    }
    const int talkgroup = (int)call.ota_target_id;
    return p25_patch_tg_key_is_clear(state, talkgroup) || p25_patch_sg_key_is_clear(state, talkgroup);
}

static int
p25p2_active_target(const dsd_state* state, uint8_t slot) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.ota_target_id > INT_MAX) {
        return 0;
    }
    return (int)call.ota_target_id;
}

// Diagnostic trace of decode-side audio gate transitions into the --p25-sm-log
// stream. The gate decides whether a slot's vocoder output lands in the
// playback buffers at all, so a flip between mixer passes is invisible to the
// mixer trace except as silence; this catches it at the decode chokepoints
// with the state that drove it. Logged only on change. Function-local
// statics: single instance, decoder thread only, like the decode path.
static void
p25p2_audio_gate_diag(dsd_opts* opts, const dsd_state* state, const char* at) {
    if (!dsd_p25_sm_log_enabled(opts)) {
        return;
    }
    static int prev[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    const int cur[8] = {state->p25_p2_audio_allowed[0],  state->p25_p2_audio_allowed[1],
                        (int)state->p25_crypto_state[0], (int)state->p25_crypto_state[1],
                        state->p25_p2_media_rejected[0], state->p25_p2_media_rejected[1],
                        (int)state->dmrburstL,           (int)state->dmrburstR};
    int changed = 0;
    for (int i = 0; i < 8; i++) {
        if (prev[i] != cur[i]) {
            changed = 1;
            prev[i] = cur[i];
        }
    }
    if (!changed) {
        return;
    }
    dsd_p25_sm_logf(opts, "event=audio_gate at=%s allowed=%d/%d crypto=%d/%d rejected=%d/%d burst=%d/%d", at, cur[0],
                    cur[1], cur[2], cur[3], cur[4], cur[5], cur[6], cur[7]);
}

/* Per slot: its voice decodes, muted, while the receive policy is still checking it (p25p2_prepare_voice_crypto()). */
static int s_receive_pending_decode[2] = {0, 0};

/* The slot's audio gate for this burst from its crypto, talkgroup and receive policy. */
static void
p25p2_take_voice_verdict(const dsd_opts* opts, dsd_state* state, int slot) {
    const int alg = (slot == 0) ? state->payload_algid : state->payload_algidR;
    dsd_p25p2_burst_decision decision;
    int decision_valid = 0;
    const dsd_receive_verdict receive = dsd_receive_status(opts, state, DSD_SYNC_P25P2_POS, slot);
    const int admitted = receive == DSD_RECEIVE_OFF || receive == DSD_RECEIVE_ALLOWED;
    const int allowed = dsd_p25p2_decode_policy_verdict(opts, state, slot, alg, &decision, &decision_valid);
    state->p25_p2_audio_allowed[slot] = allowed && admitted;
    /* Checking voice keeps decoding, muted, so the cipher positions it consumes stay in step for the frames admitted
       once its NAC is proven (issue #637). */
    s_receive_pending_decode[slot] = allowed && receive == DSD_RECEIVE_CHECKING;
    p25p2_note_burst_verdict(slot, decision_valid && admitted ? &decision : NULL);
}

static void
p25p2_prepare_voice_crypto(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    const int slot = state->currentslot;
    if (slot < 0 || slot > 1) {
        return;
    }
    s_receive_pending_decode[slot] = 0;
    p25_sm_touch_rejected_slot_skip(opts, state, slot);
    if (state->p25_p2_media_rejected[slot]) {
        state->p25_p2_audio_allowed[slot] = 0;
        p25p2_audio_gate_diag(opts, state, "prepare-rejected");
        return;
    }
    const int svc = (slot == 0) ? state->dmr_so : state->dmr_soR;
    if ((svc & 0x40) != 0 && !p25p2_voice_crypto_is_authoritatively_clear(state, slot)) {
        p25_sm_emit_crypto_pending(opts, state, slot);
    }
    if (p25_crypto_audio_permitted(opts, state, slot)) {
        p25p2_take_voice_verdict(opts, state, slot);
    }
    p25p2_audio_gate_diag(opts, state, "prepare-voice");
}

static int
p25p2_deinterleave_index(int ww, int* q, int* r, int* s, int* t) {
    if (ww == 0) {
        return c0[(*q)++];
    }
    if (ww == 1) {
        return c1[(*r)++];
    }
    if (ww == 2) {
        return c2[(*s)++];
    }
    if (ww == 3) {
        return c3[(*t)++];
    }
    return -1;
}

static void
p25p2_unpack_voice_frames(int frame_count, dsd_vocoder_soft_bit ambe_soft[4][4][24]) {
    static const int bit_offsets[4] = {2, 76, 172, 246};
    w = csubset;
    int q = 0;
    int r = 0;
    int s = 0;
    int t = 0;
    for (int x = 0; x < 72; x++) {
        int ww = *w++;
        int b = p25p2_deinterleave_index(ww, &q, &r, &s, &t);
        if (ww < 0 || ww >= 4 || b < 0 || b >= 24) {
            continue;
        }
        if (frame_count >= 1) {
            int bit = x + bit_offsets[0] + vc_counter;
            ambe_fr1[ww][b] = p2xbit[bit];
            ambe_soft[0][ww][b] = p25p2_soft_bit_from_abs_bit(bit);
        }
        if (frame_count >= 2) {
            int bit = x + bit_offsets[1] + vc_counter;
            ambe_fr2[ww][b] = p2xbit[bit];
            ambe_soft[1][ww][b] = p25p2_soft_bit_from_abs_bit(bit);
        }
        if (frame_count >= 3) {
            int bit = x + bit_offsets[2] + vc_counter;
            ambe_fr3[ww][b] = p2xbit[bit];
            ambe_soft[2][ww][b] = p25p2_soft_bit_from_abs_bit(bit);
        }
        if (frame_count >= 4) {
            int bit = x + bit_offsets[3] + vc_counter;
            ambe_fr4[ww][b] = p2xbit[bit];
            ambe_soft[3][ww][b] = p25p2_soft_bit_from_abs_bit(bit);
        }
    }
}

static void p25p2_increment_fourv_counter(dsd_state* state);

void
p25p2_ess_b_take_fragment(dsd_state* state, const int bits[24], const int16_t llr[24]) {
    int slot = state->currentslot;
    if (state->fourv_counter[slot] == 0) {
        DSD_MEMSET(state->ess_b[slot], 0, sizeof(state->ess_b[slot]));
        DSD_MEMSET(state->ess_b_llr[slot], 0, sizeof(state->ess_b_llr[slot]));
    }
    state->p25_p2_ess_b_stale[slot] = DSD_P25P2_ESS_B_FRESH;
    for (int i = 0; i < 24; i++) {
        int out = i + (state->fourv_counter[slot] * 24);
        state->ess_b[slot][out] = bits[i];
        state->ess_b_llr[slot][out] = llr[i];
    }
    p25p2_increment_fourv_counter(state);
}

static void
p25p2_collect_ess_b_fragment(dsd_state* state) {
    p25p2_ess_b_take_fragment(state, &p2xbit[148 + vc_counter], &p2xllr[148 + vc_counter]);
}

static void
p25p2_increment_fourv_counter(dsd_state* state) {
    int slot = state->currentslot;
    state->fourv_counter[slot]++;
    if (state->fourv_counter[slot] > 3) {
        state->fourv_counter[slot] = 0;
    }
}

/* The superframe pair (0-5) of the timeslot being dispatched: (p2_scramble_offset + ts_counter) % 12 is its
   superframe timeslot, and a pair is the two slots' timeslots 2b and 2b+1. Pairs 0-4 carry voice, pair 5 the SACCH. */
static int
p25p2_pair_index(const dsd_state* state) {
    const int timeslot = (((state->p2_scramble_offset % 12) + 12) + ts_counter) % 12;
    return timeslot / 2;
}

// Synthesize one frame of the burst and queue it for the slot's playout, or note the gated frame, which closes the
// slot's stream: a muted slot plays nothing and fills nothing (issue #651).
static void
p25p2_decode_and_store_voice_frame(dsd_opts* opts, dsd_state* state, dsd_vocoder_soft_bit ambe_soft[4][24]) {
    int slot = state->currentslot;
    if (slot != 0 && slot != 1) {
        return;
    }
    if (!p25_crypto_audio_permitted(opts, state, slot) || !state->p25_p2_audio_allowed[slot]) {
        if (s_receive_pending_decode[slot] && p25_crypto_audio_permitted(opts, state, slot)) {
            /* Decoded for its vocoder and cipher state only: the vocoder mutes traffic the policy has not admitted
               (mbe_frame_slot_muted()), and nothing is queued to play. */
            processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_P25P2, NULL, ambe_soft, NULL);
        } else {
            dsd_mbe_log_ambe_soft_frame(opts, state, ambe_soft);
        }
        dsd_p25p2_playout_note_muted(state, slot);
        return;
    }
    processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_P25P2, NULL, ambe_soft, NULL);
    dsd_p25p2_playout_stage_decided(opts, state, slot, p25p2_pair_index(state), s_burst_serial,
                                    p25p2_burst_verdict_for(slot));
}

/* What the timeslot being dispatched carried for its slot, for dsd_p25p2_playout_burst_done(). */
static dsd_p25p2_burst_kind s_ts_kind = DSD_P25P2_BURST_LOST;

static void
process_4V(dsd_opts* opts, dsd_state* state) {
    dsd_vocoder_soft_bit ambe_soft[4][4][24] = {{{{0}}}};

    s_burst_serial++;
    s_ts_kind = DSD_P25P2_BURST_4V;
    p25p2_prepare_voice_crypto(opts, state);
    p25p2_emit_voice_activity(opts, state);
    p25p2_unpack_voice_frames(4, ambe_soft);
    p25p2_collect_ess_b_fragment(state);

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n");
    }

    for (int frame = 0; frame < 4; frame++) {
        p25p2_decode_and_store_voice_frame(opts, state, ambe_soft[frame]);
    }
}

/* The ESS helpers take the burst's slot, which p25p2_process_ess() checked once (0 or 1), and never re-read
   state->currentslot. */
static void
p25p2_ess_load_payload_and_parity(const dsd_state* state, int slot, int payload[96], int parity[168]) {
    for (int i = 0; i < 96; i++) {
        payload[i] = state->ess_b[slot][i];
    }
    for (int i = 0; i < 168; i++) {
        parity[i] = ess_a[slot][i];
    }
}

/* Returns 1 when the ESS decodes, with @p soft_depth the soft erasures the decode needed (0 for a hard decode). */
static int
p25p2_ess_decode_with_soft_erasures(dsd_state* state, int slot, int payload[96], int parity[168], int* ec,
                                    int* soft_depth) {
    *soft_depth = 0;
    *ec = ez_rs28_ess(payload, parity, NULL, 0);
    if (*ec >= 0 && *ec < 15) {
        return 1;
    }

    int original_payload[96];
    int original_parity[168];
    p25p2_ess_load_payload_and_parity(state, slot, payload, parity);
    DSD_MEMCPY(original_payload, payload, sizeof(original_payload));
    DSD_MEMCPY(original_parity, parity, sizeof(original_parity));

    int erasures[44];
    int n_erasures = p25p2_ess_soft_erasures_ranked(state->ess_b_llr[slot], ess_a_llr[slot], erasures, 28);
    for (int n = 1; n <= n_erasures; n++) {
        DSD_MEMCPY(payload, original_payload, sizeof(original_payload));
        DSD_MEMCPY(parity, original_parity, sizeof(original_parity));
        *ec = ez_rs28_ess(payload, parity, erasures, n);
        if (*ec >= 0) {
            *soft_depth = n;
            state->p25_p2_soft_ess_ok++;
            if ((unsigned int)n > state->p25_p2_soft_ess_max_depth) {
                state->p25_p2_soft_ess_max_depth = (unsigned int)n;
            }
            return 1;
        }
    }

    DSD_MEMCPY(payload, original_payload, sizeof(original_payload));
    DSD_MEMCPY(parity, original_parity, sizeof(original_parity));
    return 0;
}

static int
p25p2_ess_algid_from_payload(const int payload[96]) {
    int algid = 0;
    for (short i = 0; i < 8; i++) {
        algid = algid << 1;
        algid = algid | payload[i];
    }
    return algid;
}

static void
p25p2_ess_payload_to_hex(const int payload[96], unsigned long long int* essb_hex1, unsigned long long int* essb_hex2) {
    *essb_hex1 = 0;
    *essb_hex2 = 0;
    for (int i = 0; i < 32; i++) {
        *essb_hex1 = (*essb_hex1 << 1) | (unsigned long long int)payload[i];
    }
    for (int i = 0; i < 64; i++) {
        *essb_hex2 = (*essb_hex2 << 1) | (unsigned long long int)payload[i + 32];
    }
}

typedef struct {
    unsigned long long int essb_hex1;
    unsigned long long int essb_hex2;
    uint64_t mi;
    int algid;
    int keyid;
    int corrections;
    int accepted;
    /* Soft erasures the decode needed; 0 for a hard decode, which checked every parity symbol. */
    int soft_depth;
} p25p2_ess_result;

static p25p2_ess_result
p25p2_ess_decode(dsd_state* state, int slot) {
    int payload[96] = {0};
    int parity[168] = {0};
    p25p2_ess_load_payload_and_parity(state, slot, payload, parity);

    p25p2_ess_result result = {.corrections = 69};
    result.accepted =
        p25p2_ess_decode_with_soft_erasures(state, slot, payload, parity, &result.corrections, &result.soft_depth);
    result.algid = p25p2_ess_algid_from_payload(payload);
    p25p2_ess_payload_to_hex(payload, &result.essb_hex1, &result.essb_hex2);
    result.keyid = (int)((result.essb_hex1 >> 8) & 0xFFFF);
    result.mi = ((result.essb_hex1 & 0xFF) << 56) | ((result.essb_hex2 & 0xFFFFFFFFFFFFFF00) >> 8);
    return result;
}

static double
p25p2_frame_mac_hold_s(double fallback) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->p25_mac_hold_is_set) {
        return cfg->p25_mac_hold_s;
    }
    return fallback;
}

static double
p25p2_frame_vc_grace_s(double fallback) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->p25_vc_grace_is_set) {
        return cfg->p25_vc_grace_s;
    }
    return fallback;
}

// Re-open a slot's audio gate once its ESS resolves the classification the
// gate was waiting on. The canonical call state -- not the slot's burst hint,
// which only records the last MAC PDU decoded -- decides whether the slot is
// in a call: dsd_p25p2_decode_audio_allowed() requires an ACTIVE epoch, and
// MAC_END/MAC_IDLE run p25_crypto_reset_slot(), which drops the classification
// p25_crypto_audio_permitted() checks just above, so post-transmission states
// stay closed. The media-rejection latch keeps a denied identity closed here.
static void
p25p2_ess_maybe_enable_audio_slot(const dsd_opts* opts, dsd_state* state, int slot, int alg) {
    if (state->p25_p2_media_rejected[slot]) {
        state->p25_p2_audio_allowed[slot] = 0;
        return;
    }
    if (!p25_crypto_audio_permitted(opts, state, slot)) {
        state->p25_p2_audio_allowed[slot] = 0;
        return;
    }
    if (state->p25_p2_audio_allowed[slot] != 0) {
        return;
    }
    // Only a resolved classification re-opens the gate: under follow mode the
    // encrypted-audio unmute override makes p25_crypto_audio_permitted() above
    // answer yes for UNKNOWN/ENCRYPTED_PENDING, but that override exists for
    // audio whose classification is settled, not for an unresolved probe.
    const dsd_p25_crypto_state crypto = state->p25_crypto_state[slot];
    if (crypto == DSD_P25_CRYPTO_UNKNOWN || crypto == DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        return;
    }
    dsd_p25p2_burst_decision decision;
    int decision_valid = 0;
    if (dsd_p25p2_decode_audio_allowed_verdict(opts, state, slot, alg, &decision, &decision_valid)) {
        state->p25_p2_audio_allowed[slot] = 1;
    }
    if (decision_valid) {
        p25p2_note_burst_verdict(slot, &decision);
    }
}

static void
p25p2_ess_apply_slot0(dsd_opts* opts, dsd_state* state, const p25p2_ess_result* result) {
    (void)p25_crypto_resolve_checked(opts, state, DSD_P25_CRYPTO_PHASE2, 0, result->algid, result->keyid, result->mi,
                                     p25p2_active_target(state, 0U), result->soft_depth == 0);
    p25p2_ess_maybe_enable_audio_slot(opts, state, 0, state->payload_algid);
    p25p2_audio_gate_diag(opts, state, "ess-slot0");

    if (state->payload_algid == 0x80 || state->payload_algid == 0x0) {
        return;
    }

    DSD_FPRINTF(stderr, "\n");
    DSD_FPRINTF(stderr, " VCH 1 -");
    DSD_FPRINTF(stderr, " ALG ID: 0x%02X", state->payload_algid);
    DSD_FPRINTF(stderr, " KEY ID: 0x%04X", state->payload_keyid);
    DSD_FPRINTF(stderr, " MI: 0x%016llX", state->payload_miP);
    DSD_FPRINTF(stderr, " ESSB");

    if (dsd_key_scalar_present(state, 0) && state->payload_algid == 0xAA) {
        char key_text[19];
        DSD_FPRINTF(stderr, " Key %s",
                    dsd_secret_format_hex(key_text, sizeof key_text, opts->show_keys, state->R, 10U, 1));
    }
    if (dsd_key_scalar_present(state, 0) && state->payload_algid == 0x81) {
        char key_text[19];
        DSD_FPRINTF(stderr, " Key %s",
                    dsd_secret_format_hex(key_text, sizeof key_text, opts->show_keys, state->R, 16U, 1));
    }
    if ((state->payload_algid == 0x84 || state->payload_algid == 0x89) && state->aes_key_loaded[0] == 1) {
        DSD_FPRINTF(stderr, "\n ");
        const unsigned long long segments[4] = {state->A1[0], state->A2[0], state->A3[0], state->A4[0]};
        char key_text[68];
        DSD_FPRINTF(stderr, "Key: %s ",
                    dsd_secret_format_u64_segments(key_text, sizeof key_text, opts->show_keys, segments,
                                                   (state->payload_algid == 0x84) ? 4U : 2U));
    }

    if (state->payload_algid == 0x84 || state->payload_algid == 0x89) {
        p25_lfsr128_slot(state, 0);
    }
}

static void
p25p2_ess_apply_slot1(dsd_opts* opts, dsd_state* state, const p25p2_ess_result* result) {
    (void)p25_crypto_resolve_checked(opts, state, DSD_P25_CRYPTO_PHASE2, 1, result->algid, result->keyid, result->mi,
                                     p25p2_active_target(state, 1U), result->soft_depth == 0);
    p25p2_ess_maybe_enable_audio_slot(opts, state, 1, state->payload_algidR);
    p25p2_audio_gate_diag(opts, state, "ess-slot1");

    if (state->payload_algidR == 0x80 || state->payload_algidR == 0x0) {
        return;
    }

    DSD_FPRINTF(stderr, "\n");
    DSD_FPRINTF(stderr, " VCH 2 -");
    DSD_FPRINTF(stderr, " ALG ID: 0x%02X", state->payload_algidR);
    DSD_FPRINTF(stderr, " KEY ID: 0x%04X", state->payload_keyidR);
    DSD_FPRINTF(stderr, " MI: 0x%016llX", state->payload_miN);
    DSD_FPRINTF(stderr, " ESSB");

    if (dsd_key_scalar_present(state, 1) && state->payload_algidR == 0xAA) {
        char key_text[19];
        DSD_FPRINTF(stderr, " Key %s",
                    dsd_secret_format_hex(key_text, sizeof key_text, opts->show_keys, state->RR, 10U, 1));
    }
    if (dsd_key_scalar_present(state, 1) && state->payload_algidR == 0x81) {
        char key_text[19];
        DSD_FPRINTF(stderr, " Key %s",
                    dsd_secret_format_hex(key_text, sizeof key_text, opts->show_keys, state->RR, 16U, 1));
    }
    if ((state->payload_algidR == 0x84 || state->payload_algidR == 0x89) && state->aes_key_loaded[1] == 1) {
        DSD_FPRINTF(stderr, "\n ");
        const unsigned long long segments[4] = {state->A1[1], state->A2[1], state->A3[1], state->A4[1]};
        char key_text[68];
        DSD_FPRINTF(stderr, "Key: %s ",
                    dsd_secret_format_u64_segments(key_text, sizeof key_text, opts->show_keys, segments,
                                                   (state->payload_algidR == 0x84) ? 4U : 2U));
    }

    if (state->payload_algidR == 0x84 || state->payload_algidR == 0x89) {
        p25_lfsr128_slot(state, 1);
    }
}

static void
p25p2_ess_handle_decode_failure(dsd_state* state, int slot) {
    state->p25_p2_rs_ess_err++;

    if (slot == 0 && state->payload_algid != 0x80 && state->payload_keyid != 0 && state->payload_miP != 0) {
        LFSRP(state);
    }
    if (slot == 1 && state->payload_algidR != 0x80 && state->payload_keyidR != 0 && state->payload_miN != 0) {
        LFSRP(state);
    }
    if (slot == 0 && (state->payload_algid == 0x84 || state->payload_algid == 0x89)) {
        p25_lfsr128_slot(state, 0);
    }
    if (slot == 1 && (state->payload_algidR == 0x84 || state->payload_algidR == 0x89)) {
        p25_lfsr128_slot(state, 1);
    }
}

static int
p25p2_ess_stage_rekey(dsd_state* state, int slot, const p25p2_ess_result* result) {
    if (result->algid == 0 || state->p25_crypto_state[slot] != DSD_P25_CRYPTO_DECRYPTABLE) {
        return 0;
    }

    const int current_algid = slot == 0 ? state->payload_algid : state->payload_algidR;
    const int current_keyid = slot == 0 ? state->payload_keyid : state->payload_keyidR;
    if (current_algid == result->algid && current_keyid == result->keyid) {
        return 0;
    }

    state->p25_p2_rekey[slot].algid = (uint8_t)result->algid;
    state->p25_p2_rekey[slot].keyid = (uint16_t)result->keyid;
    state->p25_p2_rekey[slot].mi = result->mi;
    state->p25_p2_rekey[slot].parity_checked = (uint8_t)(result->soft_depth == 0);
    state->p25_p2_rekey[slot].pending = 1U;
    return 1;
}

static void
p25p2_ess_apply_result(dsd_opts* opts, dsd_state* state, int slot, const p25p2_ess_result* result) {
    if (slot < 0 || slot > 1) {
        return;
    }
    DSD_MEMSET(&state->p25_p2_rekey[slot], 0, sizeof(state->p25_p2_rekey[slot]));
    if (slot == 0) {
        p25p2_ess_apply_slot0(opts, state, result);
    } else {
        p25p2_ess_apply_slot1(opts, state, result);
    }
}

static void
p25p2_commit_deferred_rekeys(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    for (int slot = 0; slot < 2; slot++) {
        const dsd_p25_p2_rekey_state rekey = state->p25_p2_rekey[slot];
        if (!rekey.pending) {
            continue;
        }
        const p25p2_ess_result result = {
            .mi = rekey.mi,
            .algid = rekey.algid,
            .keyid = rekey.keyid,
            .accepted = 1,
            /* The staged decode's own verdict: an erasure-assisted ESS stays unchecked when it commits. */
            .soft_depth = rekey.parity_checked ? 0 : 1,
        };
        DSD_FPRINTF(stderr, "%s", KYEL);
        p25p2_ess_apply_result(opts, state, slot, &result);
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
}

static int
p25p2_has_deferred_rekeys(const dsd_state* state) {
    return state && (state->p25_p2_rekey[0].pending || state->p25_p2_rekey[1].pending);
}

/* Timeslots that passed without being dispatched (the rest of a window a second DUID error aborted, or a window a
   missed sync skipped) retire as lost: each slot's open stream fills its missed voice burst in place and every
   completed pair plays, so the two slots stay on the air timeline (issue #651). As after a dispatched pair, a deferred
   rekey is promoted once its pair has played, before the next voice burst decodes. @p first is a superframe
   timeslot. */
static void
p25p2_retire_timeslots(dsd_opts* opts, dsd_state* state, int first, int count) {
    for (int i = 0; i < count; i++) {
        const int timeslot = ((first + i) % 12 + 12) % 12;
        const int slot = timeslot & 1;
        p25p2_lcch_stream_break(state, slot);
        dsd_p25p2_playout_burst_done(opts, state, slot, timeslot / 2, DSD_P25P2_BURST_LOST);
        if (slot == 1) {
            dsd_p25p2_playout_pair_done(opts, state);
            p25p2_commit_deferred_rekeys(opts, state);
        }
    }
}

/* A rekey whose pair will not complete (an abort, or a window that broke continuity) is promoted at once: the pairs
   before the boundary already played or stay queued as PCM, and applying the identity purges the abandoned old-key
   vocoder state before subsequent voice decodes. */
static void
p25p2_resolve_deferred_rekeys(dsd_opts* opts, dsd_state* state) {
    if (!p25p2_has_deferred_rekeys(state)) {
        return;
    }
    p25p2_commit_deferred_rekeys(opts, state);
}

void
p25p2_process_ess(dsd_opts* opts, dsd_state* state, int defer_rekey) {
    /* The burst's slot, checked once: every ESS helper below indexes the slots' arrays with it. A slot out of range
       has no ESS to decode. */
    const int slot = state->currentslot;
    if (slot < 0 || slot > 1) {
        return;
    }
    /* The slot's ESS_B belongs to the carrier left (p25p2_frame_forget_carrier(), issue #575): nothing to decode until
       a 4V burst on this carrier collects a fragment. */
    if (state->p25_p2_ess_b_stale[slot] == DSD_P25P2_ESS_B_STALE) {
        return;
    }
    /* The previous 2V used the collection, or a MAC PDU closed a transmission, and every 4V since was lost: none of the
       old fragments is this superframe's, but this 2V is a transmission's voice, so its crypto sync steps the
       superframe as for a failed decode. */
    if (state->p25_p2_ess_b_stale[slot] == DSD_P25P2_ESS_B_EMPTY) {
        p25p2_ess_handle_decode_failure(state, slot);
        return;
    }
    const p25p2_ess_result result = p25p2_ess_decode(state, slot);

    DSD_FPRINTF(stderr, "%s", KYEL);
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " VCH %d - ESS_B %08llX%016llX ERR = %02d", slot + 1, result.essb_hex1, result.essb_hex2,
                    result.corrections);
    }

    if (result.accepted) {
        state->p25_p2_rs_ess_ok++;
        state->p25_p2_rs_ess_corr += (unsigned int)result.corrections;
        /* The ESS is read from the descrambled 4V/2V bits, so a decode that checked its parity proves the seed. One
           that leaned on soft erasures did not check it: erasing all 28 parity symbols always succeeds, whatever seed
           the bits were descrambled with (issue #575). */
        if (result.soft_depth == 0) {
            p25p2_note_seed_proven(opts, state);
            p25p2_note_tdma_carrier(state);
        }
        if (!defer_rekey || !p25p2_ess_stage_rekey(state, slot, &result)) {
            p25p2_ess_apply_result(opts, state, slot, &result);
        }
    } else {
        p25p2_ess_handle_decode_failure(state, slot);
    }

    DSD_FPRINTF(stderr, "%s", KNRM);
    // The superframe's collection is used, decoded or not: the next 2V decodes only from 4Vs that follow this one (a
    // failed decode starts again with the next superframe, BBAC-A 5.6.5.1).
    state->p25_p2_ess_b_stale[slot] = DSD_P25P2_ESS_B_EMPTY;
    state->fourv_counter[slot] = 0;
}

static void
p25p2_collect_ess_a(const dsd_state* state) {
    for (short i = 0; i < 96; i++) {
        int in = i + 148 + vc_counter;
        ess_a[state->currentslot][i] = p2xbit[in];
        ess_a_llr[state->currentslot][i] = p2xllr[in];
    }
    for (short i = 0; i < 72; i++) {
        int in = i + 246 + vc_counter;
        ess_a[state->currentslot][i + 96] = p2xbit[in];
        ess_a_llr[state->currentslot][i + 96] = p2xllr[in];
    }
}

static void
p25p2_post_2v_reset_crypto_state(dsd_state* state) {
    if (state->currentslot == 0 && state->payload_algid == 0xAA) {
        state->dropL = 256;
    }
    if (state->currentslot == 1 && state->payload_algidR == 0xAA) {
        state->dropR = 256;
    }
    if (state->currentslot == 0
        && (state->payload_algid == 0x81 || state->payload_algid == 0x84 || state->payload_algid == 0x89)) {
        state->DMRvcL = 0;
    }
    if (state->currentslot == 1
        && (state->payload_algidR == 0x81 || state->payload_algidR == 0x84 || state->payload_algidR == 0x89)) {
        state->DMRvcR = 0;
    }
}

void
process_2V(dsd_opts* opts, dsd_state* state) {
    dsd_vocoder_soft_bit ambe_soft[4][4][24] = {{{{0}}}};

    s_burst_serial++;
    s_ts_kind = DSD_P25P2_BURST_2V;
    p25p2_prepare_voice_crypto(opts, state);
    p25p2_emit_voice_activity(opts, state);
    p25p2_unpack_voice_frames(2, ambe_soft);
    p25p2_collect_ess_a(state);

    p25p2_process_ess(opts, state, 1);
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n");
    }

    p25p2_decode_and_store_voice_frame(opts, state, ambe_soft[0]);
    p25p2_decode_and_store_voice_frame(opts, state, ambe_soft[1]);
    p25p2_post_2v_reset_crypto_state(state);
}

//P2 Data Unit ID
static int
p25p2_duid_has_valid_site(const dsd_state* state) {
    return state->p2_wacn != 0 && state->p2_cc != 0 && state->p2_sysid != 0 && state->p2_wacn != 0xFFFFF
           && state->p2_cc != 0xFFF && state->p2_sysid != 0xFFF;
}

/* The DUID bits of window timeslot @p timeslot_index (0-3) in @p bits and as one byte (MSB first) in @p received, their
   reliabilities in @p reliab8, and its soft lookup. */
static int
p25p2_duid_read(int timeslot_index, uint8_t bits[8], uint8_t reliab8[8], uint8_t* received) {
    static const int duid_offsets[8] = {0, 1, 74, 75, 244, 245, 318, 319};
    int complete = 0;
    for (int i = 0; i < 8; i++) {
        int abs_bit = duid_offsets[i] + (timeslot_index * 360);
        bits[i] = (uint8_t)p2bit[abs_bit];
        reliab8[i] = p25p2_llr_reliability(p2llr, abs_bit);
        complete = (complete << 1) | bits[i];
    }
    *received = (uint8_t)complete;
    return p25p2_duid_lookup_soft((uint8_t)complete, reliab8);
}

int
p25p2_window_duid(int timeslot_index) {
    if (timeslot_index < 0 || timeslot_index >= 4) {
        return -1;
    }
    uint8_t bits[8];
    uint8_t reliab8[8];
    uint8_t received = 0U;
    return p25p2_duid_read(timeslot_index, bits, reliab8, &received);
}

static void
p25p2_duid_collect_and_decode(int timeslot_index) {
    uint8_t p2_duid_reliab[8];
    if (timeslot_index < 0 || timeslot_index >= 4) {
        DSD_MEMSET(p2_duid, 0, sizeof(p2_duid));
        p2_duid_received = 0U;
        duid_decoded = -1;
        return;
    }
    duid_decoded = (int16_t)p25p2_duid_read(timeslot_index, p2_duid, p2_duid_reliab, &p2_duid_received);
}

static void
p25p2_duid_print_frame_header(void) {
    char timestr[9];
    (void)dsd_format_local_datetime(dsd_decode_time(), DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    DSD_FPRINTF(stderr, "\n%s        P25p2 ", timestr);
}

static int
p25p2_duid_is_lch_data_unit(void) {
    return duid_decoded != 3 && duid_decoded != 12 && duid_decoded != 13 && duid_decoded != 4;
}

static int
p25p2_duid_set_channel_label_and_sacch(dsd_opts* opts, dsd_state* state) {
    if (p25p2_duid_is_lch_data_unit()) {
        if (state->currentslot == 0) {
            DSD_FPRINTF(stderr, "LCH 0 ");
            return 0;
        }
        if (state->currentslot == 1) {
            DSD_FPRINTF(stderr, "LCH 1 ");
            return 0;
        }
    }

    if (duid_decoded == 13) {
        DSD_FPRINTF(stderr, "LCCH  ");
        if (opts->trunk_is_tuned == 0) {
            rotate_symbol_out_file(opts, state);
        }
        return 0;
    }
    if (duid_decoded == 4) {
        DSD_FPRINTF(stderr, "LCCHs ");
        return 0;
    }
    DSD_FPRINTF(stderr, "SACCH ");
    return 1;
}

// Whether an LCCH burst on a tuned carrier has outlived its voice: the hangtime passed with no voice, the carrier is
// past its tune grace, and (trunking) neither slot's MAC signalling is fresh.
static int
p25p2_duid_lcch_idle_past_hangtime(const dsd_opts* opts, const dsd_state* state, time_t now) {
    if (duid_decoded != 13 || opts->trunk_is_tuned != 1 || ((now - state->last_vc_sync_time) <= opts->trunk_hangtime)) {
        return 0;
    }
    double vc_grace = p25p2_frame_vc_grace_s(0.75);
    double dt_since_tune = (state->p25_last_vc_tune_time != 0) ? (double)(now - state->p25_last_vc_tune_time) : 1e9;
    return dt_since_tune >= vc_grace;
}

// The trunking LCCH release verdict: idle past the hangtime with neither slot's MAC signalling fresh. Pure, so the
// LCCH branch can ask it again once the burst's MAC PDU has run (issue #651).
static int
p25p2_duid_lcch_release_due(const dsd_opts* opts, const dsd_state* state, time_t now) {
    if (opts->trunk_enable != 1 || !p25p2_duid_lcch_idle_past_hangtime(opts, state, now)) {
        return 0;
    }
    double mac_hold = p25p2_frame_mac_hold_s(0.75);
    int left_mac_active = (state->p25_p2_last_mac_active_m[0] > 0.0)
                          && (dsd_decode_now_mono_s() - state->p25_p2_last_mac_active_m[0]) <= mac_hold;
    int right_mac_active = (state->p25_p2_last_mac_active_m[1] > 0.0)
                           && (dsd_decode_now_mono_s() - state->p25_p2_last_mac_active_m[1]) <= mac_hold;
    return !(left_mac_active || right_mac_active);
}

static int
p25p2_duid_compute_pending_release(dsd_opts* opts, dsd_state* state, time_t now) {
    if (!p25p2_duid_lcch_idle_past_hangtime(opts, state, now)) {
        return 0;
    }
    if (opts->trunk_enable == 1) {
        return p25p2_duid_lcch_release_due(opts, state, now);
    }

    const double ended_m = dsd_decode_now_mono_s();
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        if (dsd_call_state_end(state, (uint8_t)slot, ended_m) > 0) {
            dsd_event_sync_slot(opts, state, (uint8_t)slot);
        }
    }
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
    (void)dsd_recent_activity_clear_all(state);
    dsd_p25p2_playout_discard(opts, state);
    opts->trunk_is_tuned = 0;
    return 0;
}

static void
p25p2_duid_clear_idle_state(const dsd_opts* opts, dsd_state* state, time_t now) {
    UNUSED(now);
    if (duid_decoded == 13 && opts->trunk_is_tuned == 0
        && dsd_recent_activity_expire(state, 0U, DSD_RECENT_ACTIVITY_TTL_MS) > 0) {
        dsd_p25p2_playout_reset(state, -1);
    }
}

static void
p25p2_duid_refresh_recent_voice(const dsd_opts* opts, dsd_state* state, time_t now) {
    if ((state->p25_p2_audio_allowed[state->currentslot] || opts->trunk_tune_enc_calls == 1)
        && dsd_receive_allows(opts, state, DSD_SYNC_P25P2_POS, state->currentslot & 1)) {
        state->last_vc_sync_time = now;
        state->last_vc_sync_time_m = dsd_decode_now_mono_s();
    }
}

/* Whether the window being dispatched knows its superframe position: an I-ISCH decoded in it, or its symbol
   distance from the previous window proved where it starts (issue #651). Without it the slot parity and the
   descrambler offset are guesses, and no slot-attributed burst may act. */
static int s_window_proven = 1;

// A voice burst (DUID 0: 4V, 6: 2V), decoded only on a site whose descrambler seed is set.
static void
p25p2_duid_dispatch_voice(dsd_opts* opts, dsd_state* state, time_t now, int valid_site) {
    if (duid_decoded == 0) {
        DSD_FPRINTF(stderr, " 4V %d", state->fourv_counter[state->currentslot] + 1);
    } else {
        DSD_FPRINTF(stderr, " 2V");
    }
    if (!valid_site) {
        return;
    }
    p25p2_duid_refresh_recent_voice(opts, state, now);
    s_voice_dispatched = 1;
    if (duid_decoded == 0) {
        process_4V(opts, state);
    } else {
        process_2V(opts, state);
    }
    s_voice_dispatched = 0;
}

// Return to the control channel, and tear the call down only once the receiver has left the voice channel: a return
// the tuner refuses or defers (or a reacquire the state machine holds the channel for) keeps the channel, and with it
// the slots' gates, crypto and queued voice (issue #651).
static void
p25p2_release_then_teardown(dsd_opts* opts, dsd_state* state, const char* reason) {
    p25_sm_release(NULL, opts, state, reason);
    if (opts->trunk_is_tuned == 1 && p25_sm_get_state(p25_sm_get_ctx()) == P25_SM_TUNED) {
        return;
    }
    p25p2_teardown_call(opts, state);
}

// An LCCH (DUID 13). The verdict computed before the burst is stale once its MAC PDU ran: a retune it accepted moved
// the receiver (the token), and an assignment it accepted on this carrier refreshed the voice and tune times the
// verdict reads. Release only if it still holds (issue #651).
static void
p25p2_duid_dispatch_lcch(dsd_opts* opts, dsd_state* state, time_t now, int p2_pending_release) {
    s_ts_kind = DSD_P25P2_BURST_OTHER;
    p25p2_process_sacch(opts, state, 0, P25P2_ACCH_LCCH);
    if (p2_pending_release && !p25p2_retune_token_changed(&s_window_token)
        && p25p2_duid_lcch_release_due(opts, state, now)) {
        p25p2_release_then_teardown(opts, state, "p2-lcch-timeout");
    }
}

// A scrambled SACCH (DUID 3), FACCH (9) or LCCH (4), decoded only on a site whose descrambler seed is set.
static void
p25p2_duid_dispatch_scrambled_acch(dsd_opts* opts, dsd_state* state, int valid_site) {
    s_ts_kind = duid_decoded == 3 ? DSD_P25P2_BURST_SACCH : DSD_P25P2_BURST_OTHER;
    if (!valid_site) {
        return;
    }
    if (duid_decoded == 9) {
        p25p2_process_facch(opts, state, 1);
    } else {
        p25p2_process_sacch(opts, state, 1, duid_decoded == 4 ? P25P2_ACCH_LCCH : P25P2_ACCH_SACCH);
    }
}

static void DSD_ATTR_USED
p25p2_duid_dispatch(dsd_opts* opts, dsd_state* state, time_t now, int p2_pending_release, int* err_counter) {
    int valid_site = p25p2_duid_has_valid_site(state);
    s_ts_kind = DSD_P25P2_BURST_LOST;
    if (!s_window_proven && duid_decoded != 13 && duid_decoded != 4) {
        // Voice, FACCH and SACCH name their slot by the timeslot parity this window cannot prove: a CRC proves a MAC
        // payload, not which slot it belongs to.
        DSD_FPRINTF(stderr, " (unaligned)");
        return;
    }
    // One predicate says which DUIDs dispatch, for this switch and for the verdict on a window a tolerant sync opened:
    // a window that passed it cannot reach the abort below midway.
    if (!p25p2_window_duid_dispatches(duid_decoded)) {
        DSD_FPRINTF(stderr, " DUID ERR %d", duid_decoded);
        (*err_counter)++;
        return;
    }
    switch (duid_decoded) {
        case 0:
        case 6: p25p2_duid_dispatch_voice(opts, state, now, valid_site); break;
        case 3:
        case 9:
        case 4: p25p2_duid_dispatch_scrambled_acch(opts, state, valid_site); break;
        case 12:
            s_ts_kind = DSD_P25P2_BURST_SACCH;
            p25p2_process_sacchc(opts, state, ts_counter);
            break;
        case 15:
            s_ts_kind = DSD_P25P2_BURST_OTHER;
            p25p2_process_facchc(opts, state, ts_counter);
            break;
        case 13: p25p2_duid_dispatch_lcch(opts, state, now, p2_pending_release); break;
        case 10:
            // A scrambled data channel burst (DATCH), which this decoder does not read: a known burst, not a DUID
            // error, so it does not count toward aborting the window (issue #804).
            s_ts_kind = DSD_P25P2_BURST_OTHER;
            DSD_FPRINTF(stderr, " DATCH");
            break;
        default: break;
    }
}

static int
p25p2_duid_should_abort(dsd_opts* opts, dsd_state* state, int err_counter) {
    if (err_counter <= 1) {
        return 0;
    }

    // The aborting timeslot and the rest of the window pass undispatched: they retire as lost.
    p25p2_retire_timeslots(opts, state, state->p2_scramble_offset + ts_counter, 4 - ts_counter);
    p25p2_resolve_deferred_rekeys(opts, state);
    state->p2_is_lcch = 0;
    state->fourv_counter[0] = 0;
    state->fourv_counter[1] = 0;
    return 1;
}

void
p25p2_duid_post_timeslot(dsd_opts* opts, dsd_state* state, int timeslot_index, int sacch_status) {
    ts_counter = timeslot_index;
    UNUSED(sacch_status);

    dsd_event_sync_slot(opts, state, 0);
    dsd_event_sync_slot(opts, state, 1);

    if (dsd_telemetry_is_active()) {
        dsd_telemetry_publish_both_and_redraw(opts, state);
    }

    vc_counter = vc_counter + 360;

    // The playout learns what this timeslot carried for its slot; after slot 2's timeslot the pair is complete and
    // plays (issue #651).
    const int slot = state->currentslot;
    if (slot == 0 || slot == 1) {
        dsd_p25p2_playout_burst_done(opts, state, slot, p25p2_pair_index(state), s_ts_kind);
        if (!s_ts_lcch_checked) {
            p25p2_lcch_stream_break(state, slot);
        }
    }
    s_ts_lcch_checked = 0;
    if (slot == 1) {
        dsd_p25p2_playout_pair_done(opts, state);
        // The pair's frames have played: promote any ESS identity change only now, so its purge cannot reach the
        // audio decoded under the old one. Every pair commits, whatever the output format or rate.
        p25p2_commit_deferred_rekeys(opts, state);
    }
    s_ts_kind = DSD_P25P2_BURST_LOST;

    if (state->currentslot == 0) {
        state->currentslot = 1;
    } else {
        state->currentslot = 0;
    }
}

// A slot still occupies the carrier when its gate is open, its MAC signaling
// is fresh inside the hold window, or the trunk machine holds it for a crypto
// classification in flight. The audio gate
// alone cannot say "idle": an encryption-lockout-suppressed transmission
// keeps its gate closed for its whole life while MAC_PTT/ACTIVE repeats prove
// the site is still transmitting on the slot -- the same signals the LCCH
// pending-release check consumes. Latching p25_sm_force_release on a slot the
// SM is deliberately holding (classification in flight, companion bridging)
// would bypass every guard the SM applies, because the forced-release tick
// runs unguarded. A classifying slot's MAC stamps can be old (its MAC PDU was a
// MAC Release, or none arrived), so the machine is asked.
static int
p25p2_frame_slot_recently_occupied(const dsd_state* state, int slot, double mac_hold_s) {
    if (state->p25_p2_audio_allowed[slot] || p25_sm_slot_classification_holds_carrier(state, slot)) {
        return 1;
    }
    return (state->p25_p2_last_mac_active_m[slot] > 0.0)
           && (dsd_decode_now_mono_s() - state->p25_p2_last_mac_active_m[slot]) <= mac_hold_s;
}

static void DSD_ATTR_USED
p25p2_duid_fallback_release(dsd_opts* opts, dsd_state* state) {
    if (opts->trunk_enable != 1 || opts->trunk_is_tuned != 1) {
        return;
    }

    time_t now2 = dsd_decode_time();
    int no_recent_voice = (state->last_vc_sync_time != 0) && ((now2 - state->last_vc_sync_time) > opts->trunk_hangtime);
    double mac_hold = p25p2_frame_mac_hold_s(0.75);
    int both_slots_idle = !p25p2_frame_slot_recently_occupied(state, 0, mac_hold)
                          && !p25p2_frame_slot_recently_occupied(state, 1, mac_hold);
    double dt_since_tune = (state->p25_last_vc_tune_time != 0) ? (double)(now2 - state->p25_last_vc_tune_time) : 1e9;
    double vc_grace = p25p2_frame_vc_grace_s(0.75);
    if (no_recent_voice && both_slots_idle && dt_since_tune >= vc_grace) {
        state->p25_sm_force_release = 1;
        p25p2_release_then_teardown(opts, state, "p2-duid-timeout");
    }
}

void
p25p2_process_duid(dsd_opts* opts, dsd_state* state) {
    vc_counter = 0;
    int err_counter = 0;
    const time_t now = dsd_decode_time();
    s_window_token = p25p2_retune_token_now();

    for (ts_counter = 0; ts_counter < 4; ts_counter++) {
        duid_decoded = -2;
        s_ts_lcch_checked = 0;
        p25p2_duid_collect_and_decode(ts_counter);

        p25p2_duid_print_frame_header();
        int sacch_status = p25p2_duid_set_channel_label_and_sacch(opts, state);
        int p2_pending_release = p25p2_duid_compute_pending_release(opts, state, now);
        p25p2_duid_clear_idle_state(opts, state, now);
        p25p2_duid_dispatch(opts, state, now, p2_pending_release, &err_counter);
        // A retune accepted by this burst (a grant, a return to the control channel) left the channel these bursts
        // were collected on; p25_p2_frame_reset() may also have zeroed the loop variable and the bit buffers, which
        // would otherwise replay the remaining timeslots as phantom 4V bursts (issue #651).
        if (p25p2_retune_token_changed(&s_window_token)) {
            return;
        }
        if (p25p2_duid_should_abort(opts, state, err_counter)) {
            return;
        }

        p25p2_duid_post_timeslot(opts, state, ts_counter, sacch_status);
        // A deferred rekey committed after the timeslot can lock the call out and return to the control channel.
        if (p25p2_retune_token_changed(&s_window_token)) {
            return;
        }
    }

    p25p2_duid_fallback_release(opts, state);
}

void
p25p2_frame_forget_carrier(dsd_state* state) {
    if (!state) {
        return;
    }
    state->p2_is_lcch = 0;
    // A multi-fragment message's fragments are one carrier's.
    DSD_MEMSET(state->p25_mac_frag, 0, sizeof(state->p25_mac_frag));
    // What the playout still holds was decoded on the carrier left; the engine's carrier boundary has drained it.
    dsd_p25p2_playout_reset(state, -1);
    // A scrambling code candidate from the carrier left waits for no confirmation here.
    p25p2_seed_recover_forget(state);
    for (int slot = 0; slot < 2; slot++) {
        state->fourv_counter[slot] = 0;
        DSD_MEMSET(&state->p25_p2_rekey[slot], 0, sizeof(state->p25_p2_rekey[slot]));
        /* With weak ESS_A symbols a 2V burst's decode erases all of the parity and returns whatever ESS_B it holds, so
           the carrier left's would come back as the new carrier's ALG/KID/MI: it goes, and stays unread until a 4V
           burst on the new carrier collects a fragment. */
        DSD_MEMSET(state->ess_b[slot], 0, sizeof(state->ess_b[slot]));
        DSD_MEMSET(state->ess_b_llr[slot], 0, sizeof(state->ess_b_llr[slot]));
        state->p25_p2_ess_b_stale[slot] = DSD_P25P2_ESS_B_STALE;
    }
}

/* Whether a previous window on this carrier, with no retune or frame reset since, can say where the window just
   collected starts and what was missed before it. Pure. */
static int
p25p2_window_has_reference(const dsd_state* state) {
    return s_prev_window.valid && s_prev_window.carrier_seq == state->carrier_seq
           && !p25p2_retune_token_changed(&s_prev_window.token);
}

/* Where the window just collected sits in the superframe, as p25p2_window_position() places it. */
typedef struct {
    int proven;       /* the position is known */
    int located;      /* an I-ISCH of the window's own says so, not continuity alone */
    int contradicted; /* the window's own I-ISCH and continuity name different starts: one of them is wrong */
    int broken;       /* the playout's timeline broke: the pair a deferred rekey waits for will not complete */
    int retire_first; /* the skipped timeslots to retire: the first one's superframe timeslot, and how many */
    int retire_count;
} p25p2_window_placement;

/* The superframe timeslot the previous window on this carrier predicts for the window just collected, by their symbol
   distance: 4 timeslots on, plus the ones a missed sync skipped, which @p out retires unless they are a superframe or
   more. -1 when there is no such window or no whole number of timeslots explains the distance. @p out also learns
   whether the playout's timeline breaks. */
static int
p25p2_window_expected_start(const dsd_state* state, uint32_t entry_symbol, p25p2_window_placement* out) {
    if (!p25p2_window_has_reference(state)) {
        return -1;
    }
    const uint32_t delta = entry_symbol - s_prev_window.end_symbol;
    const int next = p25p2_timeslot_mod12(s_prev_window.start + 4);
    if (delta == P25P2_SYNC_DIBITS) {
        return next;
    }
    if (delta < P25P2_SYNC_DIBITS || ((delta - P25P2_SYNC_DIBITS) % P25P2_TIMESLOT_DIBITS) != 0U) {
        out->broken = 1;
        return -1;
    }
    const uint32_t skipped = (delta - P25P2_SYNC_DIBITS) / P25P2_TIMESLOT_DIBITS;
    if (skipped >= 12U) {
        out->broken = 1;
    } else {
        out->retire_first = next;
        out->retire_count = (int)skipped;
    }
    return p25p2_timeslot_mod12(next + (int)(skipped % 12U));
}

/* The start the window's channel-0 I-ISCH names, when it may count: no channel-1 I-ISCH located the window, and none
   of the collected ISCHs contradicts that start. One word misread would otherwise move the window to the other slot
   against its own S-ISCH. -1 otherwise. Pure. */
static int
p25p2_window_ch0_start(void) {
    if (s_isch_located || s_isch_ch0_start < 0) {
        return -1;
    }
    p25p2_window_evidence evidence;
    p25p2_window_isch_evidence(p2bit, s_isch_ch0_start, &evidence);
    return evidence.contradictions == 0 ? s_isch_ch0_start : -1;
}

/* Where the window just collected sits in the superframe (issue #651). Its symbol distance from the previous window
   on this carrier says whether a missed sync skipped timeslots, and how many; a decoded I-ISCH says where it starts.
   The position is proven by a channel-1 I-ISCH; without one by continuity; without either by a channel-0 I-ISCH
   (p25p2_window_ch0_start()). The last two set the descrambler offset, which would otherwise stay the last window's.
   A displacement nothing explains, or a channel-1 start that contradicts continuity, breaks the playout's timeline
   (both streams close, so nothing fills across the gap, and what follows starts a later pair). An I-ISCH start of
   either channel that contradicts continuity says one of the two positions is wrong, and scrambling code recovery uses
   neither (issue #804); channel 0's leaves the window and its playout where continuity has them. */
static void
p25p2_window_position(dsd_state* state, uint32_t entry_symbol, p25p2_window_placement* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    const int expected = p25p2_window_expected_start(state, entry_symbol, out);
    const int ch0_start = p25p2_window_ch0_start();
    if (s_isch_located) {
        out->proven = 1;
        out->located = 1;
        if (expected >= 0 && p25p2_timeslot_mod12(state->p2_scramble_offset) != expected) {
            out->contradicted = 1;
            out->broken = 1;
        }
    } else if (expected >= 0) {
        state->p2_scramble_offset = expected;
        out->proven = 1;
        out->located = ch0_start == expected;
        out->contradicted = ch0_start >= 0 && ch0_start != expected;
    } else if (ch0_start >= 0) {
        state->p2_scramble_offset = ch0_start;
        out->proven = 1;
        out->located = 1;
    } else {
        out->broken = 1;
    }
    if (out->broken) {
        out->retire_count = 0;
        dsd_p25p2_playout_break(state);
    }
}

/* Where continuity alone places the window just collected: the start the previous window predicts when this window's
   sync came right after it (20 dibits) on the same carrier, with no retune since; -1 otherwise. Pure. */
static int
p25p2_window_continuity_start(const dsd_state* state, uint32_t entry_symbol) {
    if (!p25p2_window_has_reference(state) || entry_symbol - s_prev_window.end_symbol != P25P2_SYNC_DIBITS) {
        return -1;
    }
    return p25p2_timeslot_mod12(s_prev_window.start + 4);
}

/* The verdict on the window just collected, which a tolerant sync opened predicting superframe timeslot @p start
   (dsd_p25p2_sync_anchor): the stream must still be the one the anchor measured and continuity predict the same start,
   and the window's own ISCHs and DUIDs agree with it (p25p2_tolerant_window_verdict()). Pure: it decides before any of
   the window takes effect. */
static p25p2_window_verdict
p25p2_judge_tolerant_window(const dsd_state* state, uint32_t entry_symbol, int start) {
    const int context_holds =
        dsd_frame_sync_p25p2_window_context_holds(state) && p25p2_window_continuity_start(state, entry_symbol) == start;
    int duids[4];
    for (int ts = 0; ts < 4; ts++) {
        duids[ts] = p25p2_window_duid(ts);
    }
    return p25p2_tolerant_window_verdict(p2bit, p2llr, start, context_holds, duids);
}

/* A window a tolerant sync opened failed its verdict: it may be no window at all, or one read a few symbols off. Nothing
   of it takes effect (no ISCH, position, playout, descrambling, burst or continuity), as when the exact hunt misses a
   sync: the next window's continuity retires its timeslots as lost. */
static void
p25p2_reject_tolerant_window(dsd_opts* opts, dsd_state* state, p25p2_window_verdict verdict, int entry_stereo) {
    state->dmr_stereo = entry_stereo;
    unsigned int bit_errors = 0U;
    (void)dsd_frame_sync_p25p2_tolerant_start(state, &bit_errors);
    dsd_frame_sync_p25p2_window_dropped(opts, state);
    dsd_frame_sync_p25p2_window_decoded(state, 0, -1);
    DSD_FPRINTF(stderr, " P25p2 ~sync rejected");
    if (opts->verbose > 1) {
        DSD_FPRINTF(stderr, " [%u bit errors, verdict %d]", bit_errors, (int)verdict);
    }
    DSD_FPRINTF(stderr, "\n");
}

/* The superframe timeslot the window just positioned may anchor the next window's sync at (dsd_p25p2_sync_anchor):
   its position proven and not contradicted, a start at timeslot 2 or 3 of a group of four (the next sync is then an
   S-ISCH 20 dibits on), and a received I-ISCH of its own matching that start with no ISCH contradicting it. -1
   otherwise, or when its sync-time context is gone. Pure. */
static int
p25p2_window_anchor_start(const dsd_state* state, int contradicted) {
    if (!s_window_proven || contradicted || !dsd_frame_sync_p25p2_window_context_holds(state)) {
        return -1;
    }
    const int start = p25p2_timeslot_mod12(state->p2_scramble_offset);
    if ((start & 3) < 2) {
        return -1;
    }
    p25p2_window_evidence evidence;
    p25p2_window_isch_evidence(p2bit, start, &evidence);
    return (evidence.i_isch_matches > 0 && evidence.contradictions == 0) ? start : -1;
}

/* Read the window behind a P25p2 sync into p2bit/p2llr. Returns 0 when a carrier boundary or an input interruption cut
   it: then none of its bursts dispatches, dmr_stereo is 0, the frame sync is told so (the window's context is spent,
   the anchor cleared), and a carrier boundary also forgets what the slots gathered on the carrier left
   (p25p2_frame_forget_carrier()). The same whichever sync opened the window: a tolerant one's verdict is not reached.
   Behind a @p tolerant sync the input's end cuts the window too (dsd_state_note_input_end()): the verdict would judge
   the reader's stand-ins past it. An exact window's bursts read before the end decode, each past its own FEC. */
static int
p25p2_collect_window(dsd_opts* opts, dsd_state* state, int tolerant) {
    /* A superframe belongs to one carrier (issue #575). What the slots gathered over superframes of a carrier the
       receiver has since left goes before this one is collected; a superframe the carrier boundary split while it was
       collected (a replay read adopting a recorded retune) is dropped whole, as on a sync loss: its bursts read before
       the boundary would otherwise decode after it, reopening the calls it ended and proving the seed on the carrier
       the receiver moved to. */
    if (s_superframe_carrier.valid && s_superframe_carrier.seq != state->carrier_seq) {
        p25p2_frame_forget_carrier(state);
    }
    const uint32_t carrier_seq = state->carrier_seq;
    p2_dibit_buffer(opts, state);
    s_superframe_carrier.seq = state->carrier_seq;
    s_superframe_carrier.valid = 1;
    if (state->carrier_seq != carrier_seq) {
        p25p2_frame_forget_carrier(state);
        state->dmr_stereo = 0;
        dsd_frame_sync_p25p2_window_dropped(opts, state);
        dsd_frame_sync_p25p2_window_decoded(state, 0, -1);
        DSD_FPRINTF(stderr, "\n");
        return 0;
    }
    /* An input interruption cut the window (a Signal search left it, a live read gave up on a stalled input, or the
       input ended behind a tolerant sync): the rest is erasures the reader stood in, so none of its bursts dispatches,
       as when a sync loss misses a window. The
       receiver is still on the carrier, so what the slots gathered, and the frames the playout holds, stay; the next
       window finds this one missing from its continuity. */
    if (tolerant) {
        dsd_state_note_input_end(state, dsd_exitflag_load() == 1);
    }
    if (state->input_interrupted) {
        state->dmr_stereo = 0;
        dsd_frame_sync_p25p2_window_dropped(opts, state);
        dsd_frame_sync_p25p2_window_decoded(state, 0, -1);
        DSD_FPRINTF(stderr, "\n");
        return 0;
    }
    return 1;
}

/* Whether the window just collected may dispatch: always behind an exact sync. A window a tolerant sync opened
   predicting superframe timeslot @p tolerant_start is judged whole before anything of it takes effect; one that passes
   runs as an exact one does, with the channel activity its sync did not note, and one that fails has no effect. */
static int
p25p2_admit_window(dsd_opts* opts, dsd_state* state, uint32_t entry_symbol, int tolerant_start, int entry_stereo) {
    if (tolerant_start < 0) {
        return 1;
    }
    const p25p2_window_verdict verdict = p25p2_judge_tolerant_window(state, entry_symbol, tolerant_start);
    if (verdict != P25P2_WINDOW_PASS) {
        p25p2_reject_tolerant_window(opts, state, verdict, entry_stereo);
        return 0;
    }
    dsd_frame_sync_p25p2_note_sync_activity(opts, state);
    return 1;
}

/* The window just dispatched is done. The next window measures its position from this one, unless this one's position
   was a guess or a retune moved the receiver while it was dispatched (@p window_token); the next window's sync may be
   read within a few bit errors only after a window an I-ISCH of its own placed (@p anchor_start). */
static void
p25p2_window_done(dsd_state* state, uint32_t entry_symbol, const p25p2_retune_token* window_token, int anchor_start) {
    const int retuned = p25p2_retune_token_changed(window_token);
    /* Read before the report spends the window's sync context: a proof stands only on the stream the window's sync was
       accepted on, so a flush while it was collected, which moves no tuning generation, proves nothing either. */
    const int stream_held = dsd_frame_sync_p25p2_window_context_holds(state);
    s_prev_window.valid = s_window_proven && !retuned;
    s_prev_window.carrier_seq = state->carrier_seq;
    s_prev_window.token = *window_token;
    s_prev_window.start = p25p2_timeslot_mod12(state->p2_scramble_offset);
    s_prev_window.end_symbol = entry_symbol + P25P2_WINDOW_DIBITS;
    s_window_proven = 1;
    p25p2_window_set_slot_unproven(0);
    dsd_frame_sync_p25p2_window_decoded(state, 1, retuned ? -1 : anchor_start);
    /* A window that tuned away (a grant) proves nothing about the carrier reached. */
    if (s_window_proves_p25 && !retuned && stream_held) {
        dsd_rtl_stream_metrics_hook_note_p25_proven(window_token->tune_generation);
    }
}

/* Collect the window behind a P25p2 sync (four timeslots and the three ISCHs between them) and dispatch it. Returns
   P25P2_WINDOW_REJECTED for a window a tolerant sync opened whose verdict failed. A window a carrier boundary or an
   input interruption cut returns P25P2_WINDOW_DISPATCHED whichever sync opened it: the cut is the input's, not the
   sync's, so the hunt is charged for it as for any cut window. */
p25p2_window_outcome
processP2(dsd_opts* opts, dsd_state* state) {
    const uint32_t entry_symbol = state->symbolcnt;
    const int entry_stereo = state->dmr_stereo;
    const int tolerant_start = dsd_frame_sync_p25p2_tolerant_start(state, NULL);
    state->dmr_stereo = 1;
    if (!p25p2_collect_window(opts, state, tolerant_start >= 0)) {
        return P25P2_WINDOW_DISPATCHED;
    }
    if (!p25p2_admit_window(opts, state, entry_symbol, tolerant_start, entry_stereo)) {
        return P25P2_WINDOW_REJECTED;
    }
    /* A window a tolerant sync opened has passed its verdict here: P25 on the carrier. An exact one proves it with a
       MAC PDU's CRC. */
    s_window_proves_p25 = tolerant_start >= 0;

    //look at our ISCH values and determine location in superframe before running frame scramble
    s_isch_located = 0;
    s_isch_ch0_start = P25P2_CH0_NONE;
    for (framing_counter = 0; framing_counter < P25P2_WINDOW_ISCHS; framing_counter++) {
        //run ISCH in here so we know when to start descramble offset
        p25p2_process_isch(opts, state, framing_counter);
    }
    const p25p2_retune_token window_token = p25p2_retune_token_now();
    const int has_reference = p25p2_window_has_reference(state);
    p25p2_window_placement placed;
    p25p2_window_position(state, entry_symbol, &placed);
    s_window_proven = placed.proven;
    p25p2_window_set_slot_unproven(!s_window_proven);
    if (!s_window_proven || placed.broken || !has_reference) {
        // A MAC assembly continued from a window whose slot parity is unknown could complete against the wrong
        // slot: none is kept, and the VPDU drops this window's fragments. A window that broke continuity, or that no
        // earlier window on the carrier places (the first after a retune or p25_p2_frame_reset()), may follow bursts
        // nothing retired: the LCCH bursts are not known to be consecutive.
        DSD_MEMSET(state->p25_mac_frag, 0, sizeof(state->p25_mac_frag));
    }
    const int anchor_start = p25p2_window_anchor_start(state, placed.contradicted);

    // On a carrier whose scrambling code is unproven, the window's own scrambled signalling may give the code: once
    // it is confirmed, the window descrambles with it below (issue #804).
    p25p2_seed_recover_window(opts, state, placed.located, placed.contradicted);

    //set initial current slot depending on offset value
    if (state->p2_scramble_offset % 2) {
        state->currentslot = 1;
    } else {
        state->currentslot = 0;
    }

    //frame_scramble runs lfsr and creates an array of unscrambled bits to pull from
    p25p2_process_frame_scramble(opts, state);

    // Timeslots a missed sync skipped play as lost before this window's bursts; after a break in continuity a deferred
    // rekey is promoted before them. A rekey promoted either way can lock the call out and leave the channel, and then
    // nothing of this window dispatches.
    if (placed.broken) {
        p25p2_resolve_deferred_rekeys(opts, state);
    }
    if (placed.retire_count > 0) {
        p25p2_retire_timeslots(opts, state, placed.retire_first, placed.retire_count);
    }

    //process DUID will run through all collected frames and handle them appropriately
    if (!p25p2_retune_token_changed(&window_token)) {
        p25p2_process_duid(opts, state);
    }

    p25p2_window_done(state, entry_symbol, &window_token, anchor_start);

    state->dmr_stereo = 0;
    state->p2_is_lcch = 0;

    DSD_FPRINTF(stderr, "\n");
    return P25P2_WINDOW_DISPATCHED;
}
