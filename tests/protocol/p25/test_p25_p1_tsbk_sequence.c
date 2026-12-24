// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Regression: a P25 Phase 1 TSDU can carry multiple independent TSBKs.
 * processTSBK() must dispatch each CRC-valid TSBK block until the last-block
 * bit, not majority-vote the blocks as if they were repeated copies.
 */

#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/fec/trellis34.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_callsign.h>
#include <dsd-neo/protocol/p25/p25_cc_activity.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_status_symbol.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25_mfid90_utils.h"
#include "p25_patch_test_clock.h"

/* Built the way a SoapySDR-only or Airspy-only build compiles the decoder: the radio stream's BER counters must not
   depend on librtlsdr being present. */
#ifdef USE_RTLSDR
#error "This test must compile p25p1_tsbk.c with USE_RADIO only."
#endif
#ifndef USE_RADIO
#error "This test must compile p25p1_tsbk.c with USE_RADIO."
#endif

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

// CRC-valid reference block for 00 00 00 10 0A 11 11 00 01 01 AE 8E.
static const uint8_t k_group_grant_1111_dibits[98] = {
    0, 2, 0, 2, 0, 2, 0, 2, 0, 2, 2, 1, 3, 2, 3, 2, 0, 2, 3, 2, 3, 1, 2, 2, 2, 1, 0, 2, 0, 2, 0, 2, 3,
    0, 0, 2, 3, 0, 3, 0, 0, 2, 0, 2, 0, 2, 2, 2, 2, 1, 0, 2, 0, 2, 0, 2, 3, 2, 0, 1, 3, 2, 3, 2, 0, 2,
    0, 2, 0, 2, 1, 0, 3, 3, 0, 2, 0, 2, 0, 2, 0, 2, 2, 2, 3, 0, 3, 0, 0, 2, 3, 0, 3, 0, 1, 2, 1, 2,
};

// CRC-valid reference block for 80 00 00 10 0A 22 22 00 02 02 7A 83.
static const uint8_t k_group_grant_2222_dibits[98] = {
    0, 1, 0, 2, 0, 2, 0, 2, 0, 2, 2, 1, 2, 1, 2, 1, 0, 2, 2, 1, 1, 3, 2, 2, 1, 1, 2, 1, 0, 2, 0, 2, 3,
    0, 0, 2, 0, 1, 0, 1, 0, 2, 0, 2, 0, 2, 0, 3, 2, 1, 0, 2, 0, 2, 0, 2, 3, 2, 0, 1, 2, 1, 2, 1, 0, 2,
    0, 2, 0, 2, 1, 2, 0, 2, 0, 2, 0, 2, 0, 2, 0, 2, 2, 2, 0, 1, 0, 1, 0, 2, 0, 1, 0, 1, 2, 2, 3, 3,
};

// CRC-valid reference block for BB 00 00 AB CD E1 23 81 23 00 51 97.
static const uint8_t k_network_status_dibits[98] = {
    0, 1, 1, 1, 0, 2, 0, 1, 2, 0, 0, 3, 3, 2, 1, 2, 3, 2, 1, 1, 3, 0, 3, 1, 1, 1, 1, 0, 0, 2, 0, 2, 2,
    2, 1, 1, 1, 2, 0, 1, 2, 1, 0, 1, 0, 2, 0, 0, 1, 3, 1, 2, 0, 2, 0, 2, 2, 2, 3, 3, 2, 1, 2, 1, 0, 2,
    2, 1, 0, 2, 3, 2, 0, 0, 1, 0, 0, 2, 0, 2, 1, 0, 2, 3, 3, 0, 3, 3, 3, 0, 3, 3, 0, 2, 3, 0, 0, 3,
};

/* Rate-1/2 trellis encoding of one TSBK (12 bytes): the 4-state machine's next state is each data dibit, from state 0
   and closed by a zero flush dibit; each transition's nibble (p25_12.c's dibit-pair table) is two dibits, interleaved as
   the decoder deinterleaves them. */
static void
encode_tsbk_dibits(const uint8_t bytes[12], uint8_t out[98]) {
    static const uint8_t transition[16] = {2, 12, 1, 15, 14, 0, 13, 3, 9, 7, 10, 4, 5, 11, 6, 8};
    uint8_t deinterleaved[98];
    uint8_t state = 0;
    for (size_t i = 0; i < 49; i++) {
        const uint8_t next = i < 48 ? (uint8_t)((bytes[i / 4] >> (6 - 2 * (i % 4))) & 3U) : 0U;
        const uint8_t nibble = transition[(state << 2) | next];
        deinterleaved[2 * i] = (uint8_t)((nibble >> 2) & 3U);
        deinterleaved[2 * i + 1] = (uint8_t)(nibble & 3U);
        state = next;
    }
    for (int i = 0; i < 98; i++) {
        out[i] = deinterleaved[dsd_trellis_interleave_98[i]];
    }
}

/* Give the first ten bytes of @p bytes the CRC-16 crc16_lb_bridge() accepts. */
static int
seal_tsbk_crc(uint8_t bytes[12]) {
    for (uint32_t crc = 0; crc <= 0xFFFFU; crc++) {
        bytes[10] = (uint8_t)(crc >> 8);
        bytes[11] = (uint8_t)crc;
        int bits[96];
        for (int i = 0; i < 96; i++) {
            bits[i] = (bytes[i / 8] >> (7 - (i % 8))) & 1;
        }
        if (crc16_lb_bridge(bits, 80) == 0) {
            return 1;
        }
    }
    return 0;
}

static uint8_t g_stream[3 * 101];
static int g_stream_len = 0;
static int g_stream_pos = 0;
static int g_mac_count = 0;
static int g_mac_group[3] = {0};
static int g_mac_opcode[3] = {0};
static int g_mac_source[3] = {0};
static int g_status_count = 0;
static long g_channel_freq = 0;
/* The read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the interruption there and
   stands erasures in for every symbol after it; -1 for none. The stub goes on handing out the block's real dibits, the
   worst case of erasures the list decoder fits to a CRC. */
static int g_interrupt_at = -1;
/* Signal search evidence the decoded blocks reported, and the protocol named last. */
static int g_evidence = 0;
static char g_evidence_protocol[16];

static void
capture_evidence(const dsd_state* state, const char* protocol, int sync, int slot, uint32_t target, uint32_t source,
                 const char* access) {
    (void)sync;
    (void)slot;
    (void)state;
    (void)target;
    (void)source;
    (void)access;
    g_evidence++;
    DSD_SNPRINTF(g_evidence_protocol, sizeof(g_evidence_protocol), "%s", protocol);
}

/* Issue #834: PROVEN content notes a scan quiet check hears, and the messages dispatched before the first one. */
static int g_proven = 0;
static int g_mac_before_proven = -1;

static void
capture_content_evidence(dsd_state* state, int level, uint32_t hold_ms) {
    (void)state;
    (void)hold_ms;
    if (level == DSD_CONTENT_EVIDENCE_PROVEN) {
        if (g_proven++ == 0) {
            g_mac_before_proven = g_mac_count;
        }
    }
}

/* The status symbol the stream carries at each status position (00 unless a case sets it). */
static uint8_t g_status_dibit = 0U;

static void
append_tsbk_stream_block(const uint8_t dibits[98], int* skipdibit) {
    int valid_idx = 0;
    for (int i = 0; i < 101; i++) {
        if ((*skipdibit / 36) == 0) {
            g_stream[g_stream_len++] = dibits[valid_idx++];
        } else {
            g_stream[g_stream_len++] = g_status_dibit;
            *skipdibit = 0;
        }
        (*skipdibit)++;
    }
}

/* Signal search site notes, and the last one. */
static int g_site_notes = 0;
static dsd_signal_search_site_note g_site_note;

static void
capture_site(const dsd_state* state, const dsd_signal_search_site_note* note) {
    (void)state;
    g_site_notes++;
    g_site_note = *note;
}

/* Signal search scrambling code notes, and the last one. */
static int g_code_notes = 0;
static uint64_t g_code = 0;
static int g_code_source = 0;

static void
capture_code(const dsd_state* state, uint64_t code, int source) {
    (void)state;
    g_code_notes++;
    g_code = code;
    g_code_source = source;
}

static void
reset_decode_counters(void) {
    g_mac_count = 0;
    g_mac_group[0] = 0;
    g_mac_opcode[0] = 0;
    g_mac_group[1] = 0;
    g_mac_group[2] = 0;
    g_mac_source[0] = 0;
    g_mac_source[1] = 0;
    g_mac_source[2] = 0;
    g_status_count = 0;
}

static void
build_two_block_stream(void) {
    int skipdibit = 36 - 14;

    DSD_MEMSET(g_stream, 0, sizeof(g_stream));
    g_stream_len = 0;
    g_stream_pos = 0;

    append_tsbk_stream_block(k_group_grant_1111_dibits, &skipdibit);
    append_tsbk_stream_block(k_group_grant_2222_dibits, &skipdibit);
}

static void
build_stream_of(const uint8_t dibits[98]) {
    int skipdibit = 36 - 14;

    DSD_MEMSET(g_stream, 0, sizeof(g_stream));
    g_stream_len = 0;
    g_stream_pos = 0;

    append_tsbk_stream_block(dibits, &skipdibit);
}

static void
build_network_status_stream(void) {
    int skipdibit = 36 - 14;

    DSD_MEMSET(g_stream, 0, sizeof(g_stream));
    g_stream_len = 0;
    g_stream_pos = 0;

    append_tsbk_stream_block(k_network_status_dibits, &skipdibit);
}

int
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    if (g_stream_pos == g_interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    uint8_t dibit = 0;
    if (g_stream_pos < g_stream_len) {
        dibit = g_stream[g_stream_pos++];
    }
    if (out_soft) {
        out_soft->reliability = 255;
        out_soft->llr[0] = (dibit & 2U) ? 220 : -220;
        out_soft->llr[1] = (dibit & 1U) ? 220 : -220;
    }
    return dibit;
}

void
p25_status_accum_ensure_started(dsd_state* state) {
    (void)state;
}

void
p25_status_accum_add(dsd_state* state, int dibit_value) {
    (void)state;
    (void)dibit_value;
    g_status_count++;
}

void
p25_status_accum_classify(dsd_state* state) {
    (void)state;
}

void
process_MAC_VPDU_bridged_p1(dsd_opts* opts, dsd_state* state, unsigned long long int mac[24]) {
    (void)opts;
    (void)state;
    if (g_mac_count < 3) {
        g_mac_opcode[g_mac_count] = (int)mac[1];
        g_mac_group[g_mac_count] = (int)((mac[5] << 8) | mac[6]);
        g_mac_source[g_mac_count] = (int)((mac[7] << 16) | (mac[8] << 8) | mac[9]);
    }
    g_mac_count++;
}

/* The block phase each lookup and validated-control note ran under (p25_block_phase()), last first. */
static int g_lookup_phase = -1;
static int g_note_phase = -1;

long int
process_channel_to_freq(const dsd_opts* opts, dsd_state* state, int channel) {
    (void)opts;
    (void)channel;
    g_lookup_phase = state ? p25_block_phase() : -1;
    return g_channel_freq;
}

void
p25_format_chan_suffix(const dsd_state* state, uint16_t chan, int slot_hint, char* out, size_t outsz) {
    (void)state;
    (void)chan;
    (void)slot_hint;
    if (out && outsz > 0) {
        out[0] = '\0';
    }
}

void
p25_sm_seed_cc_from_current_tuner_if_unknown(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
p25_sm_note_regroup_grant(p25_sm_ctx_t* ctx, int sg) {
    (void)ctx;
    (void)sg;
}

/* The validated-control helper (issue #703) is the SM's; this harness keeps its activity semantics. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_note_validated_cc(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    g_note_phase = state ? p25_block_phase() : -1;
    p25_sm_note_cc_activity(state);
}

/* The learned control-channel type's setter, as the real one writes it (its change log aside). */
void
p25_sm_set_cc_modulation(const dsd_opts* opts, dsd_state* state, int is_tdma, const char* reason, long advertised_hz) {
    (void)opts;
    (void)reason;
    (void)advertised_hz;
    if (state) {
        state->p25_cc_is_tdma = is_tdma ? 1 : 0;
    }
}

static p25_sm_ctx_t g_sm_ctx;

p25_sm_ctx_t*
p25_sm_get_ctx(void) {
    return &g_sm_ctx;
}

void
p25_sm_event(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const p25_sm_event_t* ev) {
    (void)ctx;
    (void)opts;
    (void)state;
    (void)ev;
}

int
dsd_tg_policy_evaluate_private_call(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst,
                                    int encrypted, int data_call, dsd_tg_policy_decision* out) {
    (void)state;
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->target_id = dst;
    out->source_id = src;
    out->encrypted = encrypted;
    out->data_call = data_call;
    out->tune_allowed = 1;
    out->audio_allowed = 1;
    out->record_allowed = 1;
    out->stream_allowed = 1;
    out->match = DSD_TG_POLICY_MATCH_NONE;
    if (opts && opts->trunk_tune_private_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_PRIVATE_DISABLED;
    }
    if (opts && data_call && opts->trunk_tune_data_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_DATA_DISABLED;
    }
    if (opts && encrypted && opts->trunk_tune_enc_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED;
    }
    if (opts && opts->trunk_use_allow_list == 1) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ALLOWLIST;
    }
    return 0;
}

void
p25_sm_release(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason) {
    (void)ctx;
    (void)opts;
    (void)state;
    (void)reason;
}

int
dsd_state_trunk_lcn_user_list_present(const dsd_opts* opts, const dsd_state* state) {
    (void)state;
    return (opts != NULL && opts->chan_in_file[0] != '\0') ? 1 : 0;
}

/* Row 0 is the only row these paths write; the core helper's revision stamps are covered by CORE_STATE_TRUNK_LCN_AVOID. */
int
dsd_state_trunk_lcn_freq_write(dsd_state* state, int row, long int hz) {
    if (state == NULL || row < 0 || row >= DSD_TRUNK_LCN_EMBEDDED) {
        return -1;
    }
    state->trunk_lcn_freq[row] = hz;
    return 0;
}

void
p25_cc_record_neighbor_frequencies(const dsd_opts* opts, dsd_state* state, const long* freqs, int count) {
    (void)opts;
    (void)state;
    (void)freqs;
    (void)count;
}

void
p25_confirm_idens_for_current_site(dsd_state* state) {
    (void)state;
}

int
p25_update_system_identity(dsd_state* state, unsigned long long wacn, unsigned long long sysid) {
    if (!state || (wacn == 0 && sysid == 0)) {
        return 0;
    }
    if ((state->p2_wacn != 0 || state->p2_sysid != 0) && (state->p2_wacn != wacn || state->p2_sysid != sysid)) {
        DSD_MEMSET(state->p25_iden_fdma, 0, sizeof(state->p25_iden_fdma));
        DSD_MEMSET(state->p25_iden_tdma, 0, sizeof(state->p25_iden_tdma));
        DSD_MEMSET(state->p25_chan_tdma_explicit, 0, sizeof(state->p25_chan_tdma_explicit));
        DSD_MEMSET(state->p25_pending_announcements, 0, sizeof(state->p25_pending_announcements));
        state->p25_pending_announcement_count = 0;
    }
    state->p2_wacn = wacn;
    state->p2_sysid = sysid;
    return 1;
}

void
p25_store_site_lra(dsd_state* state, uint8_t lra) {
    (void)state;
    (void)lra;
}

void
p25_wacn_sysid_to_callsign(uint32_t wacn, uint16_t sysid, char out[7]) {
    (void)wacn;
    (void)sysid;
    if (out) {
        out[0] = '\0';
    }
}

int
p25_mfid90_base_station_id_decode(const uint8_t tsbk_byte[12], char* cwid, size_t cwid_size, uint16_t* channel) {
    (void)tsbk_byte;
    if (cwid && cwid_size > 0) {
        cwid[0] = '\0';
    }
    if (channel) {
        *channel = 0;
    }
    return 0;
}

void
rotate_symbol_out_file(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

static int g_ber_ok;
static int g_ber_err;

static void
capture_p25p1_ber(int ok_delta, int err_delta) {
    g_ber_ok += ok_delta;
    g_ber_err += err_delta;
}

static int
expect_eq_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

/* The CRC-valid standard network status, read in a frame whose NID named @p frame_nac (or no valid NAC), on a decoder
   whose received NAC and seed are an earlier frame's or carrier's: @p corrupt breaks the block's CRC. */
static void
run_network_status_frame(dsd_opts* opts, dsd_state* state, int frame_nac, int corrupt) {
    build_network_status_stream();
    if (corrupt) {
        for (int i = 20; i < 80; i++) {
            g_stream[i] = (uint8_t)(3 - g_stream[i]);
        }
    }
    reset_decode_counters();
    g_channel_freq = 0;
    g_site_notes = 0;
    g_code_notes = 0;
    g_code = 0;
    g_code_source = 0;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    state->p25_frame_nac = (uint16_t)(frame_nac & 0xFFF);
    state->p25_frame_nac_valid = frame_nac >= 0 ? 1U : 0U;
    state->nac = 0x111;
    state->p2_cc = 0x111ULL;
    state->p2_wacn = 0xBEE00ULL;
    state->p2_sysid = 0x1A3ULL;
    state->p2_hardset = 1;
    processTSBK(opts, state);
}

/* Issue #804: a CRC-valid network status gives the Signal search session the Phase 2 scrambling code its own WACN and
   SYSID make with the NAC of this frame's NID, never the received NAC an earlier frame left or the WACN and SYSID the
   seed holds (here a hand-set one, as a Phase 2 carrier visited before could leave). A frame whose NID gave no valid
   NAC pairs nothing, and a block whose CRC failed gives nothing. */
static int
test_network_status_code(void) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_signal_search_p25p2_code_set(capture_code);
    int rc = 0;
    run_network_status_frame(&opts, &state, 0x2C1, 0);
    rc |= expect_eq_int("net-sts notes one code", g_code_notes, 1);
    rc |= expect_eq_int("net-sts code pairs the frame nac",
                        g_code == ((0xABCDEULL << 24) | (0x123ULL << 12) | 0x2C1ULL), 1);
    rc |= expect_eq_int("net-sts code source", g_code_source, DSD_P25P2_CODE_P1_NETWORK);

    run_network_status_frame(&opts, &state, -1, 0);
    rc |= expect_eq_int("net-sts without a frame nac still notes its site", g_site_notes, 1);
    rc |= expect_eq_int("net-sts without a frame nac notes no code", g_code_notes, 0);

    run_network_status_frame(&opts, &state, 0x2C1, 1);
    rc |= expect_eq_int("corrupt net-sts fails its crc", state.p25_p1_fec_err > 0, 1);
    rc |= expect_eq_int("corrupt net-sts notes no code", g_code_notes, 0);
    g_site_notes = 0;
    dsd_signal_search_p25p2_code_set(NULL);
    return rc;
}

/* The span after @p blocks blocks that a TSDU of that many fills with trailing nulls (to its next status symbol:
   TIA-102.BAAA-A 5.1.2, as 8.2.4 has it for a PDU; OP25's TSDU encoder pads so), read on from where the last block
   ended: 21 nulls and a status symbol after one block, 28 and one after two. @p errors of the nulls, from data dibit
   @p first on, read as -3 instead. Status symbols carry 1, which no null check may count. */
static void
append_null_span(int blocks, int first, int errors, int* skipdibit) {
    const int span = (int)p25p1_block_unit_dibits(blocks) - (57 + (101 * blocks));
    int data = 0;
    for (int i = 0; i < span; i++) {
        if ((*skipdibit / 36) == 0) {
            g_stream[g_stream_len++] = (data >= first && data < first + errors) ? 3U : 0U;
            data++;
        } else {
            g_stream[g_stream_len++] = 1U;
            *skipdibit = 0;
        }
        (*skipdibit)++;
    }
}

/* The next frame's sync word (+P25p1, 0x5575F5FF77FF), as dibits. */
static void
append_next_sync(void) {
    static const uint8_t sync[24] = {1, 1, 1, 1, 1, 3, 1, 1, 3, 3, 1, 1, 3, 3, 3, 3, 1, 3, 1, 3, 3, 3, 3, 3};
    for (int i = 0; i < 24 && g_stream_len < (int)sizeof(g_stream); i++) {
        g_stream[g_stream_len++] = sync[i];
    }
}

/* One TSDU of @p blocks blocks in a row, the last of them with its CRC broken but its last-block flag clear, then the
   trailing nulls with @p null_errors misread from data dibit @p first_error on and the next frame's sync; or, when
   @p next_block is given, that block instead. */
static void
build_failed_last_block_stream(int blocks, int first_error, int null_errors, const uint8_t* next_block) {
    /* The 0x1111 grant (flag clear) with two of its payload bytes changed under the old CRC: the block decodes clean
       and fails its CRC. (A changed CRC byte would not do: the list decoder's next candidate repairs a flip that close
       to the trellis's end.) */
    static const uint8_t k_grant_1111_bytes[12] = {0x00, 0x00, 0x00, 0x10, 0x0A, 0x11,
                                                   0x11, 0x00, 0x01, 0x01, 0xAE, 0x8E};
    uint8_t broken_bytes[12];
    DSD_MEMCPY(broken_bytes, k_grant_1111_bytes, sizeof(broken_bytes));
    broken_bytes[4] ^= 0x5AU;
    broken_bytes[6] ^= 0x3CU;
    uint8_t broken[98];
    encode_tsbk_dibits(broken_bytes, broken);

    int skipdibit = 36 - 14;
    DSD_MEMSET(g_stream, 0, sizeof(g_stream));
    g_stream_len = 0;
    g_stream_pos = 0;
    for (int b = 1; b < blocks; b++) {
        append_tsbk_stream_block(k_group_grant_1111_dibits, &skipdibit);
    }
    append_tsbk_stream_block(broken, &skipdibit);
    if (next_block != NULL) {
        append_tsbk_stream_block(next_block, &skipdibit);
        return;
    }
    append_null_span(blocks, first_error, null_errors, &skipdibit);
    append_next_sync();
}

/* processTSBK()'s report: whether a block passed its CRC. */
static int
run_tsdu(dsd_opts* opts, dsd_state* state) {
    reset_decode_counters();
    g_channel_freq = 0;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    return processTSBK(opts, state);
}

/* Behind the failed block, a real block whose data reads almost as nulls where a TSDU that ended would pad: a group
   voice grant on channel 0x5555 to group 0x5555 from 0x555545, flagged last. The trellis sends data dibits 1, 1 (a 0x55
   byte is four of them) as two nulls, so 18 of the 21 data dibits the trailing-null check reads are nulls. A real
   block's first trellis step, from state 0, sends one of four pairs, never two nulls: the TSDU reads on and dispatches
   the grant. */
static int
test_failed_block_then_null_heavy_block(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    uint8_t grant[12] = {0x80, 0x00, 0x01, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x45, 0x00, 0x00};
    rc |= expect_eq_int("null-heavy grant seals its crc", seal_tsbk_crc(grant), 1);
    rc |= expect_eq_int("null-heavy grant crc", (grant[10] << 8) | grant[11], 0x5FB3);
    uint8_t dibits[98];
    encode_tsbk_dibits(grant, dibits);
    int nulls = 0;
    for (int i = 0; i < 21; i++) {
        nulls += dibits[i] == 0U ? 1 : 0;
    }
    rc |= expect_eq_int("null-heavy grant reads 18 nulls of 21", nulls, 18);
    rc |= expect_eq_int("null-heavy grant's first step sends 0 1", (dibits[0] << 2) | dibits[1], 1);

    build_failed_last_block_stream(1, 0, 0, dibits);
    rc |= expect_eq_int("failed block then a null-heavy block reports a crc pass", run_tsdu(&opts, &state), 1);
    rc |= expect_eq_int("failed block then a null-heavy block reads it", g_stream_pos, 202);
    rc |= expect_eq_int("failed block then a null-heavy block dispatches it", g_mac_count, 1);
    rc |= expect_eq_int("null-heavy grant's group", g_mac_group[0], 0x5555);
    rc |= expect_eq_int("null-heavy grant's source", g_mac_source[0], 0x555545);
    rc |= expect_eq_int("failed block then a null-heavy block has its length", (int)state.p25_p1_unit_dibits, 288);

    /* The same behind a failed second block: the third block reads on. */
    build_failed_last_block_stream(2, 0, 0, dibits);
    run_tsdu(&opts, &state);
    rc |= expect_eq_int("failed second block then a null-heavy block reads it", g_stream_pos, 303);
    rc |= expect_eq_int("failed second block then a null-heavy block dispatches both", g_mac_count, 2);
    rc |=
        expect_eq_int("failed second block then a null-heavy block has its length", (int)state.p25_p1_unit_dibits, 360);
    return rc;
}

/* A block whose CRC fails says nothing about whether another follows: its last-block flag is as damaged as the rest.
   Read on behind it, a one-block TSDU took the next frame's sync and NID for its second and third blocks and lost that
   frame, on the air and in the CQPSK fixtures. The span a TSDU ending there pads with trailing nulls says which: nulls
   end the TSDU where its next frame starts; another block's data reads on. */
static int
test_failed_block_trailing_nulls(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    /* One block, then its 21 nulls and status symbol: the read stops at the next frame's sync. */
    build_failed_last_block_stream(1, 0, 0, NULL);
    rc |= expect_eq_int("failed one-block tsdu reports no crc pass", run_tsdu(&opts, &state), 0);
    rc |= expect_eq_int("failed one-block tsdu fails its crc", (int)state.p25_p1_fec_err, 1);
    rc |= expect_eq_int("failed one-block tsdu stops at the next sync", g_stream_pos, 101 + 22);
    rc |= expect_eq_int("failed one-block tsdu reads no further block", (int)state.p25_p1_fec_ok, 0);
    rc |= expect_eq_int("failed one-block tsdu collects the span's status symbol", g_status_count, 3 + 1);
    rc |= expect_eq_int("failed one-block tsdu has no length", (int)state.p25_p1_unit_dibits, 0);

    /* A fifth of the nulls misread (4 of 21) past the first two still ends it, wherever they are; a fifth and one more
       (5) reads on. */
    for (int first = 2; first <= 21 - 4; first += 5) {
        build_failed_last_block_stream(1, first, 4, NULL);
        run_tsdu(&opts, &state);
        rc |= expect_eq_int("nulls with 4 of 21 misread end the tsdu", g_stream_pos, 101 + 22);
    }
    build_failed_last_block_stream(1, 2, 5, NULL);
    run_tsdu(&opts, &state);
    rc |= expect_eq_int("nulls with 5 of 21 misread read on", g_stream_pos > 101 + 22, 1);
    /* The first two, whatever they read, end it only as a pair no real block's first trellis step sends (from state 0:
       0 2, 3 0, 0 1, 3 3): one misread to a pair a block sends reads on, since the span is then no more the nulls' than
       a block's. Read as a pair a block cannot send (a null misread as 1 or 2 first, or as 3 second), it ends. */
    for (int blocks = 1; blocks <= 2; blocks++) {
        const int start = 101 * blocks;
        const int span = blocks == 1 ? 22 : 29;
        for (int pair = 0; pair < 16; pair++) {
            build_failed_last_block_stream(blocks, 0, 0, NULL);
            g_stream[start] = (uint8_t)(pair >> 2);
            g_stream[start + 1] = (uint8_t)(pair & 3);
            run_tsdu(&opts, &state);
            const int block_pair = pair == 2 || pair == 12 || pair == 1 || pair == 15;
            rc |= expect_eq_int(block_pair ? "nulls behind a block's first pair read on"
                                           : "nulls behind a pair no block sends end the tsdu",
                                g_stream_pos == start + span, block_pair ? 0 : 1);
        }
    }

    /* Two blocks, the second failed, then its 28 nulls and status symbol: 5 of them misread still end it. */
    build_failed_last_block_stream(2, 2, 5, NULL);
    run_tsdu(&opts, &state);
    rc |= expect_eq_int("failed two-block tsdu dispatches its first block", g_mac_count, 1);
    rc |= expect_eq_int("failed two-block tsdu stops at the next sync", g_stream_pos, 202 + 29);
    rc |= expect_eq_int("failed two-block tsdu has no length", (int)state.p25_p1_unit_dibits, 0);
    build_failed_last_block_stream(2, 2, 6, NULL);
    run_tsdu(&opts, &state);
    rc |= expect_eq_int("nulls with 6 of 28 misread read on", g_stream_pos > 202 + 29, 1);

    /* The failed block followed by a real block (the 0x2222 grant, flagged last): the TSDU reads on and decodes it. */
    build_failed_last_block_stream(1, 0, 0, k_group_grant_2222_dibits);
    rc |= expect_eq_int("failed block then a real block reports a crc pass", run_tsdu(&opts, &state), 1);
    rc |= expect_eq_int("failed block then a real block reads it", g_stream_pos, 202);
    rc |= expect_eq_int("failed block then a real block dispatches it", g_mac_count, 1);
    rc |= expect_eq_int("failed block then a real block counts both", (int)(state.p25_p1_fec_ok + state.p25_p1_fec_err),
                        2);
    rc |= test_failed_block_then_null_heavy_block();
    return rc;
}

/* One MFID90 TSBK (last block, CRC sealed), read through processTSBK() on @p state as it stands. */
static int
run_mfid90_tsbk(dsd_opts* opts, dsd_state* state, uint8_t opcode, int sg, int ga1, int ga2, int ga3) {
    uint8_t bytes[12] = {0};
    bytes[0] = (uint8_t)(0x80U | (opcode & 0x3FU));
    bytes[1] = 0x90;
    const int ids[4] = {sg, ga1, ga2, ga3};
    for (int i = 0; i < 4; i++) {
        bytes[2 + (2 * i)] = (uint8_t)((ids[i] >> 8) & 0xFF);
        bytes[3 + (2 * i)] = (uint8_t)(ids[i] & 0xFF);
    }
    if (!seal_tsbk_crc(bytes)) {
        return 0;
    }
    uint8_t dibits[98];
    encode_tsbk_dibits(bytes, dibits);
    build_stream_of(dibits);
    reset_decode_counters();
    return processTSBK(opts, state);
}

static int
tsbk_patch_idx(const dsd_state* state, int sg) {
    for (int i = 0; i < state->p25_patch_count && i < DSD_P25_PATCH_MAX; i++) {
        if (state->p25_patch_sgid[i] == (uint16_t)sg) {
            return i;
        }
    }
    return -1;
}

/* MFID90 Group Regroup Add (0x00) / Delete (0x01) TSBKs through the production TSBK path into the real patch table:
   the SG listed as a member is ignored, the trailing SG-only refresh does not keep members current while a repeated
   Add does, and a Delete listing the SG ends the patch. */
static int
test_mfid90_regroup_tsbk(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    rc |= expect_eq_int("regroup add crc", run_mfid90_tsbk(&opts, &state, 0x00, 1400, 1401, 1400, 1402), 1);
    const int idx = tsbk_patch_idx(&state, 1400);
    if (idx < 0) {
        DSD_FPRINTF(stderr, "regroup add created no patch\n");
        return 1;
    }
    rc |= expect_eq_int("regroup add stores the real members", state.p25_patch_wgid_count[idx], 2);
    rc |= expect_eq_int("regroup add first member", state.p25_patch_wgid[idx][0], 1401);
    rc |= expect_eq_int("regroup add second member", state.p25_patch_wgid[idx][1], 1402);

    p25_patch_test_listen_for(&state, 10.0);
    p25_patch_update(&state, 1400, 1, 1); // a grant naming the SG
    p25_patch_test_listen_for(&state, 11.0);
    rc |= expect_eq_int("sg-only refresh lets members age", dsd_p25_patch_members_current(&state, idx), 0);

    rc |= expect_eq_int("repeated add crc", run_mfid90_tsbk(&opts, &state, 0x00, 1400, 1401, 0, 0), 1);
    p25_patch_test_listen_for(&state, 15.0);
    rc |= expect_eq_int("repeated add keeps members current", dsd_p25_patch_members_current(&state, idx), 1);
    rc |= expect_eq_int("repeated add replaces the expired list", state.p25_patch_wgid_count[idx], 1);

    rc |= expect_eq_int("regroup delete crc", run_mfid90_tsbk(&opts, &state, 0x01, 1400, 1400, 0, 0), 1);
    rc |= expect_eq_int("delete listing the SG ends the patch", state.p25_patch_active[idx], 0);
    rc |= expect_eq_int("delete listing the SG clears members", state.p25_patch_wgid_count[idx], 0);
    return rc;
}

/* One MFID90 TSBK of @p opcode with @p payload in octets 2..9 (last block, CRC sealed), read through processTSBK() on
   @p state as it stands: @p corrupt breaks the block's CRC after sealing. */
static int
run_mfid90_payload_tsbk(dsd_opts* opts, dsd_state* state, uint8_t opcode, const uint8_t payload[8], int corrupt) {
    uint8_t bytes[12] = {0};
    bytes[0] = (uint8_t)(0x80U | (opcode & 0x3FU));
    bytes[1] = 0x90;
    DSD_MEMCPY(bytes + 2, payload, 8);
    if (!seal_tsbk_crc(bytes)) {
        return -1;
    }
    uint8_t dibits[98];
    encode_tsbk_dibits(bytes, dibits);
    build_stream_of(dibits);
    if (corrupt) {
        for (int i = 20; i < 80; i++) {
            g_stream[i] = (uint8_t)(3 - g_stream[i]);
        }
    }
    reset_decode_counters();
    return processTSBK(opts, state);
}

/* MFID90 Group Regroup Channel Grant (0x02): SVC, CHAN, SG, SRC. */
static int
run_mfid90_regroup_grant(dsd_opts* opts, dsd_state* state, int sg, int corrupt) {
    const uint8_t payload[8] = {0x00, 0x00, 0x01, (uint8_t)((sg >> 8) & 0xFF), (uint8_t)(sg & 0xFF), 0x00, 0x01, 0x02};
    return run_mfid90_payload_tsbk(opts, state, 0x02, payload, corrupt);
}

/* MFID90 Group Regroup Channel Grant Update (0x03): CH1, SG1, CH2, SG2. */
static int
run_mfid90_regroup_grant_update(dsd_opts* opts, dsd_state* state, int ch1, int sg1, int ch2, int sg2) {
    const uint8_t payload[8] = {
        (uint8_t)((ch1 >> 8) & 0xFF), (uint8_t)(ch1 & 0xFF), (uint8_t)((sg1 >> 8) & 0xFF), (uint8_t)(sg1 & 0xFF),
        (uint8_t)((ch2 >> 8) & 0xFF), (uint8_t)(ch2 & 0xFF), (uint8_t)((sg2 >> 8) & 0xFF), (uint8_t)(sg2 & 0xFF)};
    return run_mfid90_payload_tsbk(opts, state, 0x03, payload, 0);
}

static int
expect_near(const char* tag, double got, double want) {
    if (fabs(got - want) > 1e-6) {
        DSD_FPRINTF(stderr, "%s: got %.9f want %.9f\n", tag, got, want);
        return 1;
    }
    return 0;
}

/* A Phase 1 MFID90 regroup grant (0x02) and grant update (0x03) name the supergroup, as the Phase 2 supergroup voice
   messages do: each refreshes its seen stamp on the listening clock and never its members stamp. The update names the
   second supergroup only with a second channel. SG 0 creates no entry. */
static int
test_mfid90_regroup_grants_refresh_seen(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    dsd_opts_set_relaxed_crc(&opts, 1); // -F: the grant paths still need their CRC

    rc |= expect_eq_int("grant test add crc", run_mfid90_tsbk(&opts, &state, 0x00, 1400, 1401, 0, 0), 1);
    const int idx = tsbk_patch_idx(&state, 1400);
    if (idx < 0) {
        DSD_FPRINTF(stderr, "grant test: add created no patch\n");
        return 1;
    }
    const double members_at_add = state.p25_patch_members_listen_s[idx];

    p25_patch_test_listen_for(&state, 10.0);
    rc |= expect_eq_int("regroup grant crc", run_mfid90_regroup_grant(&opts, &state, 1400, 0), 1);
    rc |= expect_near("regroup grant refreshes the seen stamp", state.p25_patch_seen_listen_s[idx],
                      state.p25_patch_listen_s);
    rc |= expect_near("regroup grant leaves the members stamp", state.p25_patch_members_listen_s[idx], members_at_add);

    p25_patch_test_listen_for(&state, 5.0);
    rc |=
        expect_eq_int("regroup grant update crc", run_mfid90_regroup_grant_update(&opts, &state, 1, 1400, 2, 1410), 1);
    rc |= expect_near("grant update refreshes SG1's seen stamp", state.p25_patch_seen_listen_s[idx],
                      state.p25_patch_listen_s);
    rc |= expect_near("grant update leaves SG1's members stamp", state.p25_patch_members_listen_s[idx], members_at_add);
    const int idx2 = tsbk_patch_idx(&state, 1410);
    rc |= expect_eq_int("grant update names SG2", idx2 >= 0, 1);
    if (idx2 >= 0) {
        rc |=
            expect_near("grant update stamps SG2 seen", state.p25_patch_seen_listen_s[idx2], state.p25_patch_listen_s);
        rc |=
            expect_eq_int("grant update gives SG2 no current members", dsd_p25_patch_members_current(&state, idx2), 0);
    }

    const int count = state.p25_patch_count;
    rc |= expect_eq_int("grant update without CH2 crc",
                        run_mfid90_regroup_grant_update(&opts, &state, 1, 1400, 0, 1420), 1);
    rc |= expect_eq_int("grant update without CH2 names no SG2", tsbk_patch_idx(&state, 1420), -1);
    rc |= expect_eq_int("SG 0 grant crc", run_mfid90_regroup_grant(&opts, &state, 0, 0), 1);
    rc |= expect_eq_int("SG 0 grant update crc", run_mfid90_regroup_grant_update(&opts, &state, 1, 0, 2, 0), 1);
    rc |= expect_eq_int("SG 0 creates no entry", state.p25_patch_count, count);
    rc |= expect_eq_int("SG 0 leaves no zero entry", tsbk_patch_idx(&state, 0), -1);
    return rc;
}

/* A Phase 1 regroup grant for a new supergroup never pushes a live patch out of a full table of them: it writes no row. */
static int
test_mfid90_regroup_grant_full_live_table(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    for (int i = 0; i < DSD_P25_PATCH_MAX; i++) {
        (void)run_mfid90_tsbk(&opts, &state, 0x00, 1400 + (2 * i), 1401 + (2 * i), 0, 0);
    }
    rc |= expect_eq_int("full live table seeded", state.p25_patch_count, DSD_P25_PATCH_MAX);
    rc |= expect_eq_int("full live table grant crc", run_mfid90_regroup_grant(&opts, &state, 1500, 0), 1);
    rc |= expect_eq_int("full live table grant writes no row", tsbk_patch_idx(&state, 1500), -1);
    for (int i = 0; i < DSD_P25_PATCH_MAX; i++) {
        const int idx = tsbk_patch_idx(&state, 1400 + (2 * i));
        rc |= expect_eq_int("full live table grant keeps every live patch",
                            idx >= 0 && dsd_p25_patch_has_current_wgid(&state, idx, (uint16_t)(1401 + (2 * i))), 1);
    }
    return rc;
}

/* Preservation: under -F a regroup grant whose CRC failed is never dispatched (tsbk_dispatch_message() needs the CRC
   whatever the option), so it names no supergroup. */
static int
test_mfid90_failed_regroup_grant_writes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    dsd_opts_set_relaxed_crc(&opts, 1);
    rc |= expect_eq_int("broken regroup grant fails its crc", run_mfid90_regroup_grant(&opts, &state, 1430, 1), 0);
    rc |= expect_eq_int("broken regroup grant creates no entry", state.p25_patch_count, 0);
    rc |= expect_eq_int("broken regroup grant names no SG", tsbk_patch_idx(&state, 1430), -1);
    return rc;
}

/* One standard Network Status Broadcast TSBK naming @p wacn / @p sysid (last block, CRC sealed), read through
   processTSBK() on @p state as it stands. */
static int
run_network_status_tsbk(dsd_opts* opts, dsd_state* state, uint32_t wacn, uint16_t sysid) {
    uint8_t bytes[12] = {0};
    bytes[0] = 0xBB; // last block, opcode 0x3B
    bytes[2] = 0x00; // LRA
    bytes[3] = (uint8_t)((wacn >> 12) & 0xFFU);
    bytes[4] = (uint8_t)((wacn >> 4) & 0xFFU);
    bytes[5] = (uint8_t)(((wacn & 0xFU) << 4) | ((sysid >> 8) & 0xFU));
    bytes[6] = (uint8_t)(sysid & 0xFFU);
    bytes[7] = 0x00; // channel 0x0001
    bytes[8] = 0x01;
    if (!seal_tsbk_crc(bytes)) {
        return 0;
    }
    uint8_t dibits[98];
    encode_tsbk_dibits(bytes, dibits);
    build_stream_of(dibits);
    reset_decode_counters();
    g_channel_freq = 0;
    return processTSBK(opts, state);
}

/* A CRC-good TSBK is control-channel listening: each one advances the patch listening clock by its gap on the decode
   clock; a block whose CRC failed notes nothing. */
static int
test_cc_tsbk_advances_listening(void) {
    static dsd_opts opts;
    static dsd_state state;
    static const uint64_t k_t0_ns = 5000000000ULL;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;
    for (int i = 0; i < 3; i++) {
        dsd_decode_clock_test_set_ns(k_t0_ns + ((uint64_t)i * 100000000ULL));
        rc |=
            expect_eq_int("listening tsbk passes its crc", run_network_status_tsbk(&opts, &state, 0xA1001U, 0x101U), 1);
    }
    rc |= expect_near("three tsbks 100 ms apart listen 0.2 s", state.p25_patch_listen_s, 0.2);
    rc |= expect_near("the last tsbk is the previous reading", state.p25_patch_listen_last_m, 5.2);

    // The same block with its CRC broken is no control-channel PDU.
    dsd_decode_clock_test_set_ns(k_t0_ns + 300000000ULL);
    build_network_status_stream();
    for (int i = 20; i < 80; i++) {
        g_stream[i] = (uint8_t)(3 - g_stream[i]);
    }
    reset_decode_counters();
    rc |= expect_eq_int("broken tsbk fails its crc", processTSBK(&opts, &state), 0);
    rc |= expect_near("a failed tsbk adds nothing", state.p25_patch_listen_s, 0.2);
    rc |= expect_near("a failed tsbk is no reading", state.p25_patch_listen_last_m, 5.2);
    dsd_decode_clock_test_set_ns(1000000000ULL);
    return rc;
}

/* A CRC-good TSBK is Phase 1 control: its validated-control note and its dispatch run in the FDMA phase, so a channel
   it names resolves to an identifier's FDMA entry whatever the stored type; the phase in force before the TSDU is put
   back after it. A block whose CRC failed is noted and dispatched in no phase. */
static int
test_tsbk_runs_in_the_fdma_phase(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    int rc = 0;
    state->p25_cc_is_tdma = 1;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA); /* an outer dispatch's */
    g_lookup_phase = g_note_phase = -1;
    rc |= expect_eq_int("phase tsbk passes its crc", run_network_status_tsbk(opts, state, 0xA1001U, 0x101U), 1);
    rc |= expect_eq_int("the note runs in the fdma phase", g_note_phase, DSD_P25_CC_PHASE_FDMA);
    rc |= expect_eq_int("the lookup runs in the fdma phase", g_lookup_phase, DSD_P25_CC_PHASE_FDMA);
    rc |= expect_eq_int("the outer phase is put back", p25_block_phase(), DSD_P25_CC_PHASE_TDMA);
    rc |= expect_eq_int("the network status writes fdma", state->p25_cc_is_tdma, 0);

    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_NONE);
    build_network_status_stream();
    for (int i = 20; i < 80; i++) {
        g_stream[i] = (uint8_t)(3 - g_stream[i]);
    }
    reset_decode_counters();
    g_lookup_phase = g_note_phase = -1;
    rc |= expect_eq_int("phase: broken tsbk fails its crc", processTSBK(opts, state), 0);
    rc |= expect_eq_int("phase: a failed block is not noted", g_note_phase, -1);
    rc |= expect_eq_int("phase: a failed block names no phase", p25_block_phase(), DSD_P25_CC_PHASE_NONE);
    free(state);
    free(opts);
    return rc;
}

/* The patch table belongs to the system whose network status names it: an unknown owner adopts the first one and
   keeps the table, the same system keeps it, another system empties it. Whatever the descrambler seed: a hand-set one
   (p2_hardset), which keeps the network status from changing the decoder's WACN/SYSID, does not keep another system's
   patches. */
static int
test_network_status_owns_patches(int hardset) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    if (hardset) {
        state.p2_hardset = 1;
        state.p2_wacn = 0xC3003ULL;
        state.p2_sysid = 0x103ULL;
        state.p2_cc = 0x293ULL;
    }
    p25_patch_add_wgid(&state, 1400, 1401);
    int rc = 0;
    const char* tag = hardset ? "hand-set seed" : "learned seed";
    if (run_network_status_tsbk(&opts, &state, 0xA1001U, 0x101U) != 1) {
        DSD_FPRINTF(stderr, "%s: system A tsbk failed its crc\n", tag);
        return 1;
    }
    rc |= expect_eq_int("first system becomes the owner",
                        state.p25_patch_owner_known == 1 && state.p25_patch_owner_wacn == 0xA1001U
                            && state.p25_patch_owner_sysid == 0x101U,
                        1);
    rc |= expect_eq_int("first system keeps the table", tsbk_patch_idx(&state, 1400) >= 0, 1);
    (void)run_network_status_tsbk(&opts, &state, 0xA1001U, 0x101U);
    rc |= expect_eq_int("same system keeps the table", tsbk_patch_idx(&state, 1400) >= 0, 1);
    rc |= expect_eq_int("same system keeps the members", state.p25_patch_wgid_count[0], 1);
    (void)run_network_status_tsbk(&opts, &state, 0xA1001U, 0x102U);
    rc |= expect_eq_int("another system empties the table", state.p25_patch_count, 0);
    rc |= expect_eq_int("another system leaves no patch", tsbk_patch_idx(&state, 1400), -1);
    rc |= expect_eq_int("another system becomes the owner",
                        state.p25_patch_owner_known == 1 && state.p25_patch_owner_sysid == 0x102U, 1);
    if (hardset) {
        rc |= expect_eq_int("the hand-set seed stays", (int)state.p2_sysid, 0x103);
    }
    if (rc) {
        DSD_FPRINTF(stderr, "  (%s)\n", tag);
    }
    return rc;
}

/* p25_unit_activity.c looks up the address a home SUID holds on the serving system; this harness keeps no table. */
int
p25_aff_assigned_for_home(const dsd_state* state, const p25_home_id* home, uint32_t serving_wacn, uint16_t serving_sys,
                          uint32_t* assigned) {
    (void)state;
    (void)home;
    (void)serving_wacn;
    (void)serving_sys;
    (void)assigned;
    return 0;
}

/* An unprotected standard opcode 0x14, CRC-good and alone in its TSDU with only status symbol 10 (no direction evidence
   either way), is the SNDCP Data Channel Grant, as it always was: processTSBK() bridges it to the MAC handlers as MAC
   0x54 with no vote on its direction. (P25_P2_VPDU_GRANTS takes the bridged 0x54 with a clear DSO, an NSAPI and
   data tuning on to the trunk state machine's grant.) */
static int
test_unprotected_0x14_bridged_as_the_grant(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        return 1;
    }
    /* SNDCP Data Channel Grant, flagged last: DSO 00 (clear), CHAN-T 100A, CHAN-R 100A, target 012345. */
    uint8_t grant[12] = {0x94, 0x00, 0x00, 0x10, 0x0A, 0x10, 0x0A, 0x01, 0x23, 0x45, 0x00, 0x00};
    int rc = expect_eq_int("0x14 grant seals its crc", seal_tsbk_crc(grant), 1);
    uint8_t dibits[98];
    encode_tsbk_dibits(grant, dibits);
    int skipdibit = 36 - 14;
    DSD_MEMSET(g_stream, 0, sizeof(g_stream));
    g_stream_len = 0;
    g_stream_pos = 0;
    g_status_dibit = 2U; /* 10: neither direction's */
    append_tsbk_stream_block(dibits, &skipdibit);
    g_status_dibit = 0U;
    reset_decode_counters();
    g_channel_freq = 0;
    opts->trunk_enable = 1;
    opts->trunk_tune_data_calls = 1;
    rc |= expect_eq_int("0x14 grant passes its crc", processTSBK(opts, state), 1);
    rc |= expect_eq_int("0x14 grant bridged once", g_mac_count, 1);
    rc |= expect_eq_int("0x14 grant bridged as mac 0x54", g_mac_opcode[0], 0x54);
    rc |= expect_eq_int("0x14 grant target", g_mac_source[0], 0x012345);
    free(state);
    free(opts);
    return rc;
}

int
main(void) {
    dsd_decode_clock_use_test(1000000000ULL);
    dsd_signal_search_evidence_set(capture_evidence);
    dsd_signal_search_site_set(capture_site);
    dsd_frame_sync_hooks fs_hooks = {0};
    fs_hooks.content_evidence = capture_content_evidence;
    dsd_frame_sync_hooks_set(&fs_hooks);
    dsd_rtl_stream_metrics_hooks ber_hooks = {0};
    ber_hooks.p25p1_ber_update = capture_p25p1_ber;
    dsd_rtl_stream_metrics_hooks_set(&ber_hooks);
    build_two_block_stream();
    reset_decode_counters();

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    // Issue #657: a control frame leaves the user's slot preference as set (it used to reset it to Auto).
    opts.slot_preference = 1;
    opts.scan_skip_silent = 1; /* the quiet check's hook hears the notes */

    /* The TSDU reports that its TSBKs passed their CRC: the dispatcher proves the carrier P25 by it. */
    const int two_block_passed = processTSBK(&opts, &state);

    int rc = 0;
    rc |= expect_eq_int("crc-valid tsdu reports a crc pass", two_block_passed, 1);
    rc |= expect_eq_int("tsbk keeps the slot preference", opts.slot_preference, 1);
    rc |= expect_eq_int("mac dispatch count", g_mac_count, 2);
    rc |= expect_eq_int("first group", g_mac_group[0], 0x1111);
    rc |= expect_eq_int("second group", g_mac_group[1], 0x2222);
    rc |= expect_eq_int("first source", g_mac_source[0], 0x000101);
    rc |= expect_eq_int("second source", g_mac_source[1], 0x000202);
    rc |= expect_eq_int("stream consumed through last block", g_stream_pos, 202);
    rc |= expect_eq_int("status symbols collected", g_status_count, 6);
    rc |= expect_eq_int("fec ok count", (int)state.p25_p1_fec_ok, 2);
    rc |= expect_eq_int("fec err count", (int)state.p25_p1_fec_err, 0);
    /* The radio stream's decode-health counters follow every SDR backend, not only RTL-SDR. */
    rc |= expect_eq_int("radio ber hook ok count", g_ber_ok, 2);
    rc |= expect_eq_int("radio ber hook err count", g_ber_err, 0);
    /* A block whose CRC passes is the P25 evidence a Signal search confirms a control channel by: its NID alone is
       not, since a list-decoded BCH takes several percent of random words. */
    rc |= expect_eq_int("each crc-valid block is search evidence", g_evidence, 2);
    /* Issue #834: and activity to a scan quiet check, whatever the NID made of the NAC, noted before the block's
       message is dispatched (a grant may retune). */
    rc |= expect_eq_int("each crc-valid block is proven content", g_proven, 2);
    rc |= expect_eq_int("and the -Y step's count", (int)state.scan_y_content_seq, 2);
    rc |= expect_eq_int("proven before the first message", g_mac_before_proven, 0);
    rc |= expect_eq_int("search evidence names p25",
                        g_evidence_protocol[0] == 'P' && g_evidence_protocol[1] == '2' && g_evidence_protocol[2] == '5'
                            && !g_evidence_protocol[3],
                        1);
    /* The TSDU's length on air, by the CRC-checked last block, padded to its next status symbol (TIA-102.BAAA-A 5.1.2,
       8.2): two blocks take 288 dibits. */
    rc |= expect_eq_int("two-block tsdu length", (int)state.p25_p1_unit_dibits, 288);

    /* Three blocks, the last flagged: 360. */
    {
        int skipdibit = 36 - 14;
        DSD_MEMSET(g_stream, 0, sizeof(g_stream));
        g_stream_len = 0;
        g_stream_pos = 0;
        append_tsbk_stream_block(k_group_grant_1111_dibits, &skipdibit);
        append_tsbk_stream_block(k_group_grant_1111_dibits, &skipdibit);
        append_tsbk_stream_block(k_group_grant_2222_dibits, &skipdibit);
        reset_decode_counters();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        processTSBK(&opts, &state);
        rc |= expect_eq_int("three-block tsdu dispatches three blocks", g_mac_count, 3);
        rc |= expect_eq_int("three-block tsdu length", (int)state.p25_p1_unit_dibits, 360);
    }

    /* A block whose CRC fails is no evidence. */
    build_two_block_stream();
    for (int i = 101 + 20; i < 101 + 80; i++) {
        g_stream[i] = (uint8_t)(3 - g_stream[i]);
    }
    reset_decode_counters();
    g_evidence = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    g_ber_ok = 0;
    g_ber_err = 0;
    rc |= expect_eq_int("tsdu with one block passing reports a crc pass", processTSBK(&opts, &state), 1);
    rc |= expect_eq_int("corrupt block fails its crc", state.p25_p1_fec_err > 0, 1);
    rc |= expect_eq_int("radio ber hook sees the crc failure", g_ber_err, (int)state.p25_p1_fec_err);
    rc |= expect_eq_int("only crc-valid blocks are search evidence", g_evidence, (int)state.p25_p1_fec_ok);
    rc |= expect_eq_int("only crc-valid blocks are proven content", (int)state.scan_y_content_seq,
                        (int)state.p25_p1_fec_ok);
    /* Its last-block flag is no length: the CRC did not vouch for it. */
    rc |= expect_eq_int("tsdu with a failed block has no length", (int)state.p25_p1_unit_dibits, 0);

    build_network_status_stream();
    reset_decode_counters();
    g_channel_freq = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.p25_cc_is_tdma = 2;

    processTSBK(&opts, &state);

    rc |= expect_eq_int("net-sts missing-iden stores wacn", (int)state.p2_wacn, 0xABCDE);
    rc |= expect_eq_int("one-block tsdu length", (int)state.p25_p1_unit_dibits, 180);
    rc |= expect_eq_int("net-sts missing-iden stores sysid", (int)state.p2_sysid, 0x123);
    rc |= expect_eq_int("net-sts missing-iden marks p1 cc fdma", state.p25_cc_is_tdma, 0);
    rc |= expect_eq_int("net-sts missing-iden leaves p25 cc empty", (int)state.p25_cc_freq, 0);
    rc |= expect_eq_int("net-sts missing-iden leaves trunk cc empty", (int)state.trunk_cc_freq, 0);
    /* The CRC-valid standard network status names the system to a Signal search, from its own fields. */
    rc |= expect_eq_int("net-sts notes the search site once", g_site_notes, 1);
    rc |= expect_eq_int("net-sts site note kind", g_site_note.kind, DSD_SEARCH_SITE_NOTE_P25_NETWORK);
    rc |= expect_eq_int("net-sts site note wacn", (int)g_site_note.wacn, 0xABCDE);
    rc |= expect_eq_int("net-sts site note sysid", (int)g_site_note.sysid, 0x123);

    /* The same block with its CRC broken notes nothing. */
    build_network_status_stream();
    for (int i = 20; i < 80; i++) {
        g_stream[i] = (uint8_t)(3 - g_stream[i]);
    }
    reset_decode_counters();
    g_site_notes = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    rc |= expect_eq_int("tsdu whose every block failed reports no crc pass", processTSBK(&opts, &state), 0);
    rc |= expect_eq_int("corrupt net-sts fails its crc", state.p25_p1_fec_err > 0, 1);
    rc |= expect_eq_int("corrupt net-sts notes no site", g_site_notes, 0);
    rc |= expect_eq_int("corrupt net-sts names no system", (int)state.p2_wacn, 0);
    g_site_notes = 0;

    build_network_status_stream();
    reset_decode_counters();
    g_channel_freq = 863812500;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_is_tuned = 1;
    state.p25_cc_freq = 851000000;
    state.trunk_cc_freq = 851000000;
    state.p25_cc_is_tdma = 1;

    processTSBK(&opts, &state);

    rc |= expect_eq_int("net-sts rejected voice preserves p25 cc", (int)state.p25_cc_freq, 851000000);
    rc |= expect_eq_int("net-sts rejected voice preserves trunk cc", (int)state.trunk_cc_freq, 851000000);
    rc |= expect_eq_int("net-sts rejected voice preserves tdma cc hint", state.p25_cc_is_tdma, 1);
    rc |= expect_eq_int("net-sts rejected voice skips wacn", (int)state.p2_wacn, 0);
    rc |= expect_eq_int("net-sts rejected voice skips sysid", (int)state.p2_sysid, 0);
    /* The decoder's state gate is its own: the checked broadcast still names its system. */
    rc |= expect_eq_int("net-sts rejected voice still notes its site", g_site_notes, 1);

    /* The encoder reproduces the reference network status block. */
    static const uint8_t k_network_status_bytes[12] = {0xBB, 0x00, 0x00, 0xAB, 0xCD, 0xE1,
                                                       0x23, 0x81, 0x23, 0x00, 0x51, 0x97};
    uint8_t encoded[98];
    encode_tsbk_dibits(k_network_status_bytes, encoded);
    rc |= expect_eq_int("tsbk encoder matches the reference block", memcmp(encoded, k_network_status_dibits, 98), 0);

    /* Opcode 0x3B under a manufacturer's MFID is that manufacturer's message, not the standard network status
       (TIA-102.AABC: standard opcodes are MFID $00/$01): a CRC-valid one moves no control channel and names no system. */
    uint8_t vendor[12];
    DSD_MEMCPY(vendor, k_network_status_bytes, sizeof(vendor));
    vendor[1] = 0xD8;
    rc |= expect_eq_int("vendor net-sts crc sealed", seal_tsbk_crc(vendor), 1);
    encode_tsbk_dibits(vendor, encoded);
    build_stream_of(encoded);
    reset_decode_counters();
    g_site_notes = 0;
    g_channel_freq = 863812500;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.p25_cc_freq = 851000000;
    state.p25_cc_is_tdma = 1;
    state.trunk_lcn_freq[0] = 851000000;
    processTSBK(&opts, &state);
    rc |= expect_eq_int("vendor net-sts block passes its crc", (int)state.p25_p1_fec_ok, 1);
    rc |= expect_eq_int("vendor net-sts sets no wacn", (int)state.p2_wacn, 0);
    rc |= expect_eq_int("vendor net-sts sets no sysid", (int)state.p2_sysid, 0);
    rc |= expect_eq_int("vendor net-sts keeps the cc", (int)state.p25_cc_freq, 851000000);
    rc |= expect_eq_int("vendor net-sts keeps the tdma hint", state.p25_cc_is_tdma, 1);
    rc |= expect_eq_int("vendor net-sts keeps lcn 0", (int)state.trunk_lcn_freq[0], 851000000);
    rc |= expect_eq_int("vendor net-sts notes no site", g_site_notes, 0);
    g_channel_freq = 0;

    /* A Signal search that leaves the TSDU (its visit ended, or a command came), or a live read that gives up on a
       stalled input, cuts it: from the cut every symbol is an erasure getSymbol() stood in. Neither the block it cut
       nor any after it counts or dispatches, whatever its CRC says; the blocks read whole before it stand. */
    static const int cuts[3] = {150, 100, 0};
    static const int grants_before[3] = {1, 0, 0};
    for (int c = 0; c < 3; c++) {
        build_two_block_stream();
        reset_decode_counters();
        g_channel_freq = 0;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        g_interrupt_at = cuts[c];
        g_evidence = 0;

        const int cut_passed = processTSBK(&opts, &state);

        rc |= expect_eq_int("cut tsdu is interrupted", state.input_interrupted, 1);
        rc |=
            expect_eq_int("cut tsdu reports a crc pass only for a block before the cut", cut_passed, grants_before[c]);
        rc |= expect_eq_int("cut tsdu dispatches only the blocks before the cut", g_mac_count, grants_before[c]);
        rc |=
            expect_eq_int("cut tsdu counts only the blocks before the cut", (int)state.p25_p1_fec_ok, grants_before[c]);
        rc |= expect_eq_int("cut tsdu counts no fec error", (int)state.p25_p1_fec_err, 0);
        rc |= expect_eq_int("cut tsdu reports only the blocks before the cut", g_evidence, grants_before[c]);
        rc |= expect_eq_int("cut tsdu has no length", (int)state.p25_p1_unit_dibits, 0);
    }
    g_interrupt_at = -1;
    rc |= test_mfid90_regroup_tsbk();
    rc |= test_mfid90_regroup_grants_refresh_seen();
    rc |= test_mfid90_regroup_grant_full_live_table();
    rc |= test_mfid90_failed_regroup_grant_writes_nothing();
    rc |= test_failed_block_trailing_nulls();
    rc |= test_unprotected_0x14_bridged_as_the_grant();
    rc |= test_network_status_code();
    rc |= test_cc_tsbk_advances_listening();
    rc |= test_tsbk_runs_in_the_fdma_phase();
    rc |= test_network_status_owns_patches(0);
    rc |= test_network_status_owns_patches(1);
    dsd_signal_search_site_set(NULL);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_decode_clock_use_system();
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
