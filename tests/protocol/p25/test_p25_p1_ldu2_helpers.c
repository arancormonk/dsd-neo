// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-implicit-widening-of-multiplication-result,bugprone-suspicious-include)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 P1 LDU2 helper tests: verify deterministic ESS/LSD field packing,
 * decrypt-key gating, and soft-decision RS reliability ordering.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/p25/p25_status_symbol.h>
#include <dsd-neo/protocol/p25/p25p1_check_ldu.h>
#include <dsd-neo/protocol/p25/p25p1_ldu.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/protocol/p25/p25_crypto.h"
#include "dsd-neo/protocol/p25/p25p1_soft.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static void
seed_p25_call(dsd_state* state, uint64_t target, uint64_t source) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    /* The trunk state machine's #800 verdict on a checked voice user's source, mirrored on the call: a P25 alias is
       learned only for such a source (dsd_call_state_source_learnable()). */
    dsd_call_snapshot opened;
    if (source != 0U && dsd_call_state_get(state, 0U, &opened) > 0) {
        (void)dsd_call_state_note_source_verdict(state, 0U, opened.epoch, (uint32_t)source, 1,
                                                 dsd_state_reception_generation(state));
    }
}

uint8_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25p1_hamming_rs_symbol_reliability(const P25P1SoftDibit* symbol) {
    if (symbol == NULL) {
        return 0;
    }

    int min_reliability = 255;
    for (int i = 0; i < 3; i++) {
        int r0 = symbol[i].llr[0] < 0 ? -(int)symbol[i].llr[0] : (int)symbol[i].llr[0];
        int r1 = symbol[i].llr[1] < 0 ? -(int)symbol[i].llr[1] : (int)symbol[i].llr[1];
        if (r0 < min_reliability) {
            min_reliability = r0;
        }
        if (r1 < min_reliability) {
            min_reliability = r1;
        }
    }
    return (uint8_t)min_reliability;
}

static int g_hard_rs_result;
static int g_soft_rs_result;
static int g_lsd_soft_result;
static int g_watchdog_calls;
static int g_write_event_calls;
static int g_push_event_calls;
static int g_init_event_calls;
static int g_policy_make_calls;
static int g_policy_learn_calls;
static int g_soft_dibit_value;
static int g_get_dibit_soft_calls;
static int g_read_dibit_soft_calls;
static int g_read_dibit_soft_values[16];
static int g_status_add_calls;
static int g_status_classify_calls;
static int g_audio_play_calls;
static int g_active_calls;
static int g_last_status_dibit;
static int g_imbe_calls;
/* What the process_IMBE() stub reports: 1 when the frame reached the vocoder, 0 when it synthesized none. */
static int g_imbe_dispatched = 1;
/* The IMBE frame whose read adopts a retune its capture recorded, where the carrier boundary moves the carrier count
   (dsd_engine_carrier_boundary(), issue #575); -1 for none. */
static int g_boundary_at_imbe = -1;
/* The IMBE frame a Signal search's yield (or a stalled live read) cuts: getSymbol() records the interruption there and
   stands erasures in for the rest, so process_IMBE() drops that frame and every one after it; -1 for none. */
static int g_interrupt_at_imbe = -1;
/* The voice frame at which a stream flush moves the symbol clock's epoch (no carrier boundary, no interruption); -1 for
   none. */
static int g_clock_epoch_at_imbe = -1;
static uint32_t g_last_policy_id;
static uint8_t g_last_policy_source;
static const char* g_lookup_label;
static Event_History_I g_event_history[2];
static int g_resolve_entry_algid;
static int g_resolve_entry_keyid;
static uint64_t g_resolve_entry_mi;
/* The talkgroup the last resolution was given. */
static int g_resolve_talkgroup = -1;

int
check_and_fix_reedsolomon_24_16_9(char* data, const char* parity) {
    (void)data;
    (void)parity;
    return g_hard_rs_result;
}

int
p25p1_rs_24_16_9_soft_reliability(char* data, const char* parity, const uint8_t* data_reliab,
                                  const uint8_t* parity_reliab) {
    (void)data;
    (void)parity;
    (void)data_reliab;
    (void)parity_reliab;
    return g_soft_rs_result;
}

int
p25_lsd_fec_16x8_soft(uint8_t* bits16, const int16_t llr16[16]) {
    (void)bits16;
    (void)llr16;
    return g_lsd_soft_result;
}

void
LFSR128(dsd_state* state) {
    (void)state;
}

int
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    (void)state;
    g_get_dibit_soft_calls++;
    if (out_soft != NULL) {
        out_soft->reliability = 88U;
        out_soft->llr[0] = -9;
        out_soft->llr[1] = 14;
    }
    return g_soft_dibit_value;
}

int
read_dibit_soft(dsd_opts* opts, dsd_state* state, char* output, int* status_count, P25P1SoftDibit* soft_dibit) {
    (void)opts;
    (void)state;
    const int call = g_read_dibit_soft_calls++;
    const int dibit = g_read_dibit_soft_values[call % 16] & 0x03;
    if (status_count != NULL) {
        (*status_count)++;
    }
    if (output != NULL) {
        output[0] = (char)((dibit >> 1) & 1);
        output[1] = (char)(dibit & 1);
    }
    if (soft_dibit != NULL) {
        soft_dibit->reliab = (uint8_t)(80 + call);
        soft_dibit->llr[0] = (int16_t)(100 + call);
        soft_dibit->llr[1] = (int16_t)(-60 - call);
    }
    return dibit;
}

void
p25_status_accum_add(dsd_state* state, int dibit_value) {
    (void)state;
    g_status_add_calls++;
    g_last_status_dibit = dibit_value;
}

void
p25_status_accum_classify(dsd_state* state) {
    g_status_classify_calls++;
    if (state != NULL) {
        state->p25_ss_classification = P25_SS_CLASS_SUBSCRIBER;
    }
}

void
p25_status_accum_ensure_started(dsd_state* state) {
    (void)state;
}

void
LFSRP(dsd_state* state) {
    (void)state;
}

int
process_IMBE(dsd_opts* opts, dsd_state* state, int* status_count) {
    (void)opts;
    (void)status_count;
    if (g_imbe_calls == g_boundary_at_imbe && state != NULL) {
        state->carrier_seq++;
    }
    if (g_imbe_calls == g_interrupt_at_imbe && state != NULL) {
        state->input_interrupted = 1;
    }
    if (g_imbe_calls == g_clock_epoch_at_imbe && state != NULL) {
        state->symbol_clock_epoch++;
    }
    if (state != NULL) {
        state->symbol_clock += 72U; /* a voice frame's dibits, so a place taken after the read differs from the entry */
    }
    g_imbe_calls++;
    return (state != NULL && state->input_interrupted) ? 0 : g_imbe_dispatched;
}

void
dsd_play_synthesized_voice(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_audio_play_calls++;
}

int
p25_sm_emit_active(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    if (slot == 0) {
        g_active_calls++;
    }
    return 1;
}

void
read_and_correct_hex_word(dsd_opts* opts, dsd_state* state, char* hex, int* status_count, P25P1SoftDibit* soft_dibits,
                          int* soft_dibit_index) {
    (void)opts;
    (void)state;
    (void)hex;
    (void)status_count;
    (void)soft_dibits;
    (void)soft_dibit_index;
}

int
dsd_tg_policy_lookup_label(const dsd_state* state, uint32_t id, char* mode, size_t mode_sz, char* name,
                           size_t name_sz) {
    (void)state;
    (void)id;
    if (g_lookup_label == NULL) {
        return 0;
    }
    if (mode != NULL && mode_sz > 0U) {
        (void)DSD_SNPRINTF(mode, mode_sz, "%s", "DE");
    }
    if (name != NULL && name_sz > 0U) {
        (void)DSD_SNPRINTF(name, name_sz, "%s", g_lookup_label);
    }
    return 1;
}

int
dsd_tg_policy_make_exact_entry(uint32_t id, const char* mode, const char* name, dsd_tg_policy_entry_source source,
                               dsd_tg_policy_entry* out) {
    g_policy_make_calls++;
    if (out == NULL) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->id_start = id;
    out->id_end = id;
    out->source = (uint8_t)source;
    (void)DSD_SNPRINTF(out->mode, sizeof(out->mode), "%s", mode != NULL ? mode : "");
    (void)DSD_SNPRINTF(out->name, sizeof(out->name), "%s", name != NULL ? name : "");
    return 0;
}

dsd_tg_policy_learn_result
dsd_tg_policy_learn_exact(dsd_state* state, const dsd_tg_policy_entry* entry) {
    (void)state;
    g_policy_learn_calls++;
    if (entry != NULL) {
        g_last_policy_id = entry->id_start;
        g_last_policy_source = entry->source;
    }
    return DSD_TG_POLICY_LEARN_ADDED;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_p25_optional_hook_watchdog_event_current(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
    g_watchdog_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_p25_optional_hook_write_event_to_log_file(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t swrite,
                                              const char* event_string) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)swrite;
    (void)event_string;
    g_write_event_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_p25_optional_hook_push_event_history(Event_History_I* event_struct) {
    (void)event_struct;
    g_push_event_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_p25_optional_hook_init_event_history(Event_History_I* event_struct, uint8_t start, uint8_t stop) {
    (void)event_struct;
    (void)start;
    (void)stop;
    g_init_event_calls++;
}

/* -1 until a resolution is asked for; then whether the caller vouched for the tuple's own check. */
static int g_resolve_checked = -1;

dsd_p25_crypto_state p25_crypto_resolve_checked(dsd_opts* opts, dsd_state* state, dsd_p25_crypto_phase phase, int slot,
                                                int algid, int keyid, uint64_t mi, int talkgroup, int checked);

dsd_p25_crypto_state
p25_crypto_resolve(dsd_opts* opts, dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid, int keyid,
                   uint64_t mi, int talkgroup) {
    return p25_crypto_resolve_checked(opts, state, phase, slot, algid, keyid, mi, talkgroup, 1);
}

dsd_p25_crypto_state
p25_crypto_resolve_checked(dsd_opts* opts, dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid, int keyid,
                           uint64_t mi, int talkgroup, int checked) {
    g_resolve_checked = checked;
    (void)opts;
    (void)phase;
    (void)slot;
    g_resolve_talkgroup = talkgroup;
    g_resolve_entry_algid = state->payload_algid;
    g_resolve_entry_keyid = state->payload_keyid;
    g_resolve_entry_mi = state->payload_miP;
    if (algid == 0) {
        return state->p25_crypto_state[0];
    }
    state->payload_algid = algid;
    state->payload_keyid = keyid;
    state->payload_miP = mi;
    dsd_p25_crypto_state resolved = DSD_P25_CRYPTO_CLEAR;
    if (algid != 0x80) {
        int scalar_key = (algid == 0xAA || algid == 0x81 || algid == 0x9F) && state->R != 0;
        int aes_key = state->aes_key_loaded[0] == 1
                      && ((algid == 0x89 && state->aes_key_segments[0] >= 2U)
                          || (algid == 0x83 && state->aes_key_segments[0] >= 3U)
                          || (algid == 0x84 && state->aes_key_segments[0] >= 4U));
        resolved = (scalar_key || aes_key) ? DSD_P25_CRYPTO_DECRYPTABLE : DSD_P25_CRYPTO_BLOCKED;
    }
    state->p25_crypto_state[0] = resolved;
    state->p25_p2_audio_allowed[0] = 0;
    return resolved;
}

#include "../../../src/protocol/p25/phase1/p25p1_ldu2.c"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif

static void
put_bits6(char dst[6], const char* bits) {
    for (int i = 0; i < 6; i++) {
        dst[i] = (char)(bits[i] == '1');
    }
}

static void
reset_hook_counters(void) {
    g_hard_rs_result = 0;
    g_soft_rs_result = 0;
    g_lsd_soft_result = 1;
    g_watchdog_calls = 0;
    g_write_event_calls = 0;
    g_push_event_calls = 0;
    g_init_event_calls = 0;
    g_policy_make_calls = 0;
    g_policy_learn_calls = 0;
    g_soft_dibit_value = 0;
    g_get_dibit_soft_calls = 0;
    g_read_dibit_soft_calls = 0;
    DSD_MEMSET(g_read_dibit_soft_values, 0, sizeof g_read_dibit_soft_values);
    g_status_add_calls = 0;
    g_status_classify_calls = 0;
    g_audio_play_calls = 0;
    g_active_calls = 0;
    g_last_status_dibit = -1;
    g_imbe_calls = 0;
    g_imbe_dispatched = 1;
    g_boundary_at_imbe = -1;
    g_interrupt_at_imbe = -1;
    g_clock_epoch_at_imbe = -1;
    g_last_policy_id = 0U;
    g_last_policy_source = 0U;
    g_lookup_label = NULL;
    g_resolve_entry_algid = 0;
    g_resolve_entry_keyid = 0;
    g_resolve_entry_mi = 0ULL;
}

static int
expect_string(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got \"%s\" want \"%s\"\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u8(const char* tag, uint8_t got, uint8_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%02X want 0x%02X\n", tag, (unsigned int)got, (unsigned int)want);
        return 1;
    }
    return 0;
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64(const char* tag, unsigned long long got, unsigned long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %llu want %llu\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
test_ldu2_extracts_ess_fields(void) {
    char hex_data[16][6] = {{0}};
    uint8_t mi[73];
    char algid[9];
    char kid[17];

    put_bits6(hex_data[15], "100001");
    put_bits6(hex_data[14], "010010");
    put_bits6(hex_data[13], "110011");
    put_bits6(hex_data[12], "001100");
    put_bits6(hex_data[11], "101101");
    put_bits6(hex_data[10], "011110");
    put_bits6(hex_data[9], "111000");
    put_bits6(hex_data[8], "000111");
    put_bits6(hex_data[7], "101010");
    put_bits6(hex_data[6], "010101");
    put_bits6(hex_data[5], "111111");
    put_bits6(hex_data[4], "000000");
    put_bits6(hex_data[3], "101100");
    put_bits6(hex_data[2], "110011");
    put_bits6(hex_data[1], "001101");
    put_bits6(hex_data[0], "010110");

    ldu2_extract_ess_fields((const char (*)[6])hex_data, mi, algid, kid);

    int rc = 0;
    rc |= expect_string("MI", (const char*)mi,
                        "100001010010110011001100101101011110111000000111101010010101111111000000");
    rc |= expect_string("ALGID", algid, "10110011");
    rc |= expect_string("KID", kid, "0011001101010110");
    return rc;
}

static int
test_lsd_corrected_byte(void) {
    const uint8_t bits16[16] = {0, 1, 0, 1, 1, 0, 1, 0, 1, 1, 0, 0, 0, 0, 1, 1};
    char out_bits[9];

    uint8_t value = p25p1_lsd_corrected_byte(bits16, out_bits);

    int rc = 0;
    rc |= expect_u8("LSD byte", value, 0x5A);
    rc |= expect_string("LSD out bits", out_bits, "01011010");
    rc |= expect_u8("LSD null output byte", p25p1_lsd_corrected_byte(bits16, NULL), 0x5A);
    return rc;
}

static void
set_symbol_reliability(P25P1SoftDibit* symbol, int minimum_reliability) {
    symbol[0].llr[0] = (int16_t)(minimum_reliability + 5);
    symbol[0].llr[1] = (int16_t)-(minimum_reliability + 4);
    symbol[1].llr[0] = (int16_t)(minimum_reliability + 3);
    symbol[1].llr[1] = (int16_t)-(minimum_reliability + 2);
    symbol[2].llr[0] = (int16_t)(minimum_reliability + 1);
    symbol[2].llr[1] = (int16_t)minimum_reliability;
}

static int
test_ldu2_rs_reliability_uses_wire_order(void) {
    P25P1SoftDibit soft_dibits[16 * (3 + 2) + 8 * (3 + 2)] = {0};
    uint8_t data_reliab[16] = {0};
    uint8_t parity_reliab[8] = {0};

    for (int wire_symbol = 0; wire_symbol < 16; wire_symbol++) {
        set_symbol_reliability(&soft_dibits[wire_symbol * (3 + 2)], 40 + wire_symbol);
    }
    for (int wire_symbol = 0; wire_symbol < 8; wire_symbol++) {
        set_symbol_reliability(&soft_dibits[(16 * (3 + 2)) + (wire_symbol * (3 + 2))], 90 + wire_symbol);
    }

    build_ldu2_rs_reliability(soft_dibits, data_reliab, parity_reliab);

    int rc = 0;
    rc |= expect_u8("data[0] reliability", data_reliab[0], 55);
    rc |= expect_u8("data[15] reliability", data_reliab[15], 40);
    rc |= expect_u8("parity[0] reliability", parity_reliab[0], 97);
    rc |= expect_u8("parity[7] reliability", parity_reliab[7], 90);
    return rc;
}

static void
fill_ess_fields(char hex_data[16][6], unsigned long long mi_hi64, uint8_t mi_tail8, uint8_t algid, uint16_t kid) {
    char mi_bits[72];
    for (int i = 0; i < 64; i++) {
        mi_bits[i] = ((mi_hi64 >> (63 - i)) & 1ULL) != 0ULL ? '1' : '0';
    }
    for (int i = 0; i < 8; i++) {
        mi_bits[64 + i] = ((mi_tail8 >> (7 - i)) & 1U) != 0U ? '1' : '0';
    }

    int pos = 0;
    for (int row = 15; row >= 4; row--) {
        for (int bit = 0; bit < 6; bit++) {
            hex_data[row][bit] = (char)(mi_bits[pos++] == '1');
        }
    }

    for (int bit = 0; bit < 6; bit++) {
        hex_data[3][bit] = (char)(((algid >> (7 - bit)) & 1U) != 0U);
    }
    hex_data[2][0] = (char)(((algid >> 1) & 1U) != 0U);
    hex_data[2][1] = (char)((algid & 1U) != 0U);
    for (int bit = 0; bit < 4; bit++) {
        hex_data[2][bit + 2] = (char)(((kid >> (15 - bit)) & 1U) != 0U);
    }
    for (int bit = 0; bit < 6; bit++) {
        hex_data[1][bit] = (char)(((kid >> (11 - bit)) & 1U) != 0U);
        hex_data[0][bit] = (char)(((kid >> (5 - bit)) & 1U) != 0U);
    }
}

static void
fill_lsd_byte(uint8_t bits16[16], uint8_t value) {
    for (int i = 0; i < 8; i++) {
        bits16[i] = (uint8_t)(((value >> (7 - i)) & 1U) != 0U);
    }
}

static int
test_ldu2_fec_outcomes(void) {
    static dsd_state state;
    char hex_data[16][6] = {{0}};
    char hex_parity[8][6] = {{0}};
    P25P1SoftDibit soft_dibits[16 * (3 + 2) + 8 * (3 + 2)] = {0};
    int rc = 0;

    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    g_hard_rs_result = 0;
    rc |= expect_int("hard RS success result", ldu2_run_fec(&state, hex_data, hex_parity, soft_dibits), 0);
    rc |= expect_int("hard RS success ok count", state.p25_p1_voice_fec_ok, 1);
    rc |= expect_int("hard RS success err count", state.p25_p1_voice_fec_err, 0);

    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    g_hard_rs_result = 1;
    g_soft_rs_result = 0;
    rc |= expect_int("soft RS recovery result", ldu2_run_fec(&state, hex_data, hex_parity, soft_dibits), 0);
    rc |= expect_int("soft RS recovery count", state.p25_p1_soft_rs_ok, 1);
    rc |= expect_int("soft RS recovery ok count", state.p25_p1_voice_fec_ok, 1);

    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    g_hard_rs_result = 1;
    g_soft_rs_result = 1;
    state.payload_algid = 0x81;
    state.payload_keyid = 0x2468;
    state.payload_miP = 0x1122334455667788ULL;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;
    rc |= expect_int("RS failure result", ldu2_run_fec(&state, hex_data, hex_parity, soft_dibits), 1);
    rc |= expect_int("RS failure err count", state.p25_p1_voice_fec_err, 1);
    rc |= expect_int("RS failure critical count", state.debug_header_critical_errors, 1);
    rc |= expect_int("RS failure preserves blocked state", state.p25_crypto_state[0], DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("RS failure preserves closed gate", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_int("RS failure preserves ALGID", state.payload_algid, 0x81);
    rc |= expect_int("RS failure preserves KID", state.payload_keyid, 0x2468);
    rc |= expect_u64("RS failure preserves MI", state.payload_miP, 0x1122334455667788ULL);
    return rc;
}

static int
test_ldu2_hold_hysteresis_refreshes_only_recent_activity(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_hangtime = 0.0;
    state.last_vc_sync_time = dsd_decode_time();
    state.last_vc_sync_time_m = 17.0;

    ldu2_refresh_hold_hysteresis(&opts, &state);
    rc |= expect_int("recent VC monotonic refresh", (int)state.last_vc_sync_time_m, 42);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_hangtime = 1.0;
    state.last_vc_sync_time = dsd_decode_time() - 10;
    state.last_vc_sync_time_m = 19.0;

    ldu2_refresh_hold_hysteresis(&opts, &state);
    rc |= expect_int("stale VC monotonic preserved", (int)state.last_vc_sync_time_m, 19);
    return rc;
}

static int
test_ldu2_activity_is_independent_of_media_gate(void) {
    static dsd_opts opts;
    static dsd_state state;
    int status_count = 0;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    opts.trunk_tune_enc_calls = 1;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;

    ldu2_process_imbe_frame(&opts, &state, &status_count, 1);
    rc |= expect_int("blocked follow call emits activity", g_active_calls, 1);
    rc |= expect_int("blocked follow call keeps media muted", g_audio_play_calls, 0);

    ldu2_process_imbe_frame(&opts, &state, &status_count, 0);
    rc |= expect_int("non-activity frame does not emit", g_active_calls, 1);
    rc |= expect_int("blocked non-activity frame stays muted", g_audio_play_calls, 0);

    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    ldu2_process_imbe_frame(&opts, &state, &status_count, 1);
    rc |= expect_int("clear frame emits activity", g_active_calls, 2);
    rc |= expect_int("clear frame plays audio", g_audio_play_calls, 1);

    // Issue #654: a frame the vocoder never synthesized (a skipped non-standard c0) still counts as activity but mixes
    // nothing, so every output format leaves it out alike.
    g_imbe_dispatched = 0;
    ldu2_process_imbe_frame(&opts, &state, &status_count, 1);
    rc |= expect_int("skipped c0 frame emits activity", g_active_calls, 3);
    rc |= expect_int("skipped c0 frame mixes nothing", g_audio_play_calls, 1);
    g_imbe_dispatched = 1;
    ldu2_process_imbe_frame(&opts, &state, &status_count, 1);
    rc |= expect_int("next synthesized frame plays", g_audio_play_calls, 2);
    return rc;
}

static int
test_ldu2_consume_trailing_status_feeds_classifier(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    g_soft_dibit_value = 1;

    ldu2_consume_trailing_status(&opts, &state);

    rc |= expect_int("status getDibitSoft calls", g_get_dibit_soft_calls, 1);
    rc |= expect_int("status add calls", g_status_add_calls, 1);
    rc |= expect_int("status trailing dibit", g_last_status_dibit, 1);
    rc |= expect_int("status classify calls", g_status_classify_calls, 1);
    rc |= expect_int("status classification side effect", state.p25_ss_classification, P25_SS_CLASS_SUBSCRIBER);
    return rc;
}

static int
test_ldu2_capture_lsd_reads_soft_octets_and_updates_counters(void) {
    static dsd_opts opts;
    static dsd_state state;
    Ldu2Frame frame;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&frame, 0, sizeof(frame));
    reset_hook_counters();

    const int dibits[16] = {1, 2, 3, 0, 2, 1, 0, 3, 3, 3, 0, 0, 1, 1, 2, 2};
    for (int i = 0; i < 16; i++) {
        g_read_dibit_soft_values[i] = dibits[i];
    }
    frame.status_count = 21;
    state.dropL = 10;
    state.octet_counter = 4;

    ldu2_capture_lsd(&opts, &state, &frame);

    rc |= expect_int("LDU2 LSD soft reads", g_read_dibit_soft_calls, 16);
    rc |= expect_int("LDU2 LSD status count", frame.status_count, 37);
    rc |= expect_string("LDU2 LSD1 bits", frame.lsd1, "01101100");
    rc |= expect_string("LDU2 LSD2 bits", frame.lsd2, "11110000");
    rc |= expect_u8("LDU2 LSD1 byte", frame.lsd_hex1, 0x6CU);
    rc |= expect_u8("LDU2 LSD2 byte", frame.lsd_hex2, 0xF0U);
    rc |= expect_int("LDU2 LSD data bit 0", frame.lowspeeddata[0], 0);
    rc |= expect_int("LDU2 LSD data bit 7", frame.lowspeeddata[7], 0);
    rc |= expect_int("LDU2 LSD parity bit 8", frame.lowspeeddata[8], 1);
    rc |= expect_int("LDU2 LSD parity bit 15", frame.lowspeeddata[15], 1);
    rc |= expect_int("LDU2 LSD second data bit 16", frame.lowspeeddata[16], 1);
    rc |= expect_int("LDU2 LSD second parity bit 31", frame.lowspeeddata[31], 0);
    rc |= expect_int("LDU2 LSD first llr", frame.lowspeed_llr[0], 100);
    rc |= expect_int("LDU2 LSD first lsb llr", frame.lowspeed_llr[1], -60);
    rc |= expect_int("LDU2 LSD last llr", frame.lowspeed_llr[31], -75);
    rc |= expect_int("LDU2 LSD drop counter", state.dropL, 12);
    rc |= expect_int("LDU2 LSD octet counter", state.octet_counter, 6);
    return rc;
}

static int
test_ldu2_decode_key_reporting_and_lsd_alias_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    Ldu2Frame frame;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&frame, 0, sizeof(frame));
    reset_hook_counters();

    fill_ess_fields(frame.hex_data, 0x123456789ABCDEF0ULL, 0x12U, 0x84U, 0x1234U);
    fill_lsd_byte(frame.lowspeeddata + 0, 0x41U);
    fill_lsd_byte(frame.lowspeeddata + 16, 0x42U);
    state.payload_algid = 0x80;
    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 4U;
    state.dmr_alias_format[0] = 0x02;
    state.dmr_alias_block_len[0] = 2;
    seed_p25_call(&state, 0U, 77U);

    ldu2_decode_post_fec_fields(&state, &frame);
    ldu2_print_decode_result(&frame);
    ldu2_maybe_enc_lockout(&opts, &state, &frame);
    ldu2_report_decryption_key(&opts, &state);
    ldu2_handle_lsd_alias(&state, &frame);

    rc |= expect_int("decoded ALGID", state.payload_algid, 0x84);
    rc |= expect_int("decoded KID", state.payload_keyid, 0x1234);
    rc |= expect_u64("decoded MI", state.payload_miP, 0x123456789ABCDEF0ULL);
    rc |= expect_int("resolver sees prior ALGID", g_resolve_entry_algid, 0x80);
    rc |= expect_int("resolver sees prior KID", g_resolve_entry_keyid, 0);
    rc |= expect_u64("resolver sees prior MI", g_resolve_entry_mi, 0ULL);
    rc |= expect_u8("decoded LSD1", frame.lsd_hex1, 0x41U);
    rc |= expect_u8("decoded LSD2", frame.lsd_hex2, 0x42U);
    rc |= expect_int("AES LDU2 preserves user mute", opts.unmute_encrypted_p25, 0);
    rc |= expect_int("AES LDU2 classification permits audio", p25_crypto_audio_permitted(&opts, &state, 0), 1);
    rc |= expect_int("alias finalized resets format", state.dmr_alias_format[0], 0);
    rc |= expect_int("alias policy make count", g_policy_make_calls, 1);
    rc |= expect_int("alias policy learns once", g_policy_learn_calls, 1);
    rc |= expect_int("alias policy id", (int)g_last_policy_id, 77);
    rc |= expect_int("alias policy source", (int)g_last_policy_source, (int)DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);

    /* The same alias for a source the state machine did not check (a foreign unit, an unchecked decode) is shown and
       not learned. */
    const int learned_before = g_policy_learn_calls;
    state.dmr_alias_format[0] = 0x02;
    state.dmr_alias_block_len[0] = 2;
    seed_p25_call(&state, 0U, 78U);
    dsd_call_snapshot unchecked;
    if (dsd_call_state_get(&state, 0U, &unchecked) > 0) {
        (void)dsd_call_state_note_source_verdict(&state, 0U, unchecked.epoch, 78U, 0,
                                                 dsd_state_reception_generation(&state));
    }
    ldu2_handle_lsd_alias(&state, &frame);
    rc |= expect_int("alias of an unchecked source not learned", g_policy_learn_calls, learned_before);
    return rc;
}

/* Slot 0 holding a call of @p protocol for @p target / @p source, still open or already ended. */
static void
seed_slot0_call(dsd_state* state, int protocol, uint64_t target, uint64_t source, int ended) {
    const dsd_call_observation observation = {
        .protocol = protocol,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    /* The trunk state machine's #800 verdict on a checked voice user's source, mirrored on the call: a P25 alias is
       learned only for such a source (dsd_call_state_source_learnable()). */
    dsd_call_snapshot opened;
    if (source != 0U && dsd_call_state_get(state, 0U, &opened) > 0) {
        (void)dsd_call_state_note_source_verdict(state, 0U, opened.epoch, (uint32_t)source, 1,
                                                 dsd_state_reception_generation(state));
    }
    if (ended) {
        (void)dsd_call_state_end(state, 0U, 0.0);
    }
}

/* What slot 0 holds before a Phase 1 frame, and the talkgroup the frame may take from it. Before the fix every case
   handed its encryption resolution the slot's talkgroup: an ended call's, and another protocol's. On a -Y list with a
   TETRA and a P25 channel, under encrypted lockout, a decryptable P25 call heard after an encrypted TETRA group call
   so released that TETRA group's lockout entry (p25_enc_lockout_target() falls back to this talkgroup on an
   unassigned slot, and handle_enc() releases the entry of a call it can decrypt). */
static const struct {
    const char* name;
    int protocol;
    int ended;
    int want_talkgroup;
} k_slot0_cases[] = {
    {"ended TETRA call", DSD_SYNC_TETRA_NDB_POS, 1, 0},
    {"open DMR call", DSD_SYNC_DMR_BS_VOICE_POS, 0, 0},
    {"ended P25 call", DSD_SYNC_P25P1_POS, 1, 0},
    {"open P25 call", DSD_SYNC_P25P1_POS, 0, 100},
};

/* The encryption sync takes a talkgroup, and the LSD alias a radio, only from the open P25 Phase 1 call on slot 0:
   before the fix an alias finishing while another protocol's call was open was learned for that call's source and
   added to its event row. */
static int
test_ldu2_identities_come_from_the_open_p25_call_only(void) {
    int rc = 0;
    for (size_t i = 0; i < sizeof(k_slot0_cases) / sizeof(k_slot0_cases[0]); i++) {
        static dsd_opts opts;
        static dsd_state state;
        Ldu2Frame frame;
        reset_hook_counters();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        DSD_MEMSET(&frame, 0, sizeof(frame));
        opts.trunk_tune_enc_calls = 0;
        state.aes_key_loaded[0] = 1;
        state.aes_key_segments[0] = 4U;
        seed_slot0_call(&state, k_slot0_cases[i].protocol, 100U, 5555U, k_slot0_cases[i].ended);
        frame.algidhex = 0x84;
        frame.kidhex = 0x0101;
        frame.hard_checked = 1;
        g_resolve_talkgroup = -1;

        ldu2_maybe_enc_lockout(&opts, &state, &frame);

        state.dmr_alias_format[0] = 0x02;
        state.dmr_alias_block_len[0] = 1;
        state.data_block_counter[0] = 1;
        DSD_MEMCPY(state.dmr_alias_block_segment[0][0][0], "TEST", 4U);
        ldu2_maybe_finalize_lsd_alias(&state);

        const int open_p25 = k_slot0_cases[i].want_talkgroup != 0;
        char tag[96];
        DSD_SNPRINTF(tag, sizeof(tag), "LDU2 talkgroup after %s", k_slot0_cases[i].name);
        rc |= expect_int(tag, g_resolve_talkgroup, k_slot0_cases[i].want_talkgroup);
        DSD_SNPRINTF(tag, sizeof(tag), "LSD alias learned after %s", k_slot0_cases[i].name);
        rc |= expect_int(tag, g_policy_learn_calls, open_p25 ? 1 : 0);
        if (open_p25) {
            rc |= expect_int("LSD alias names the P25 caller", (int)g_last_policy_id, 5555);
        }
        DSD_SNPRINTF(tag, sizeof(tag), "LSD alias finished after %s", k_slot0_cases[i].name);
        rc |= expect_int(tag, state.dmr_alias_format[0], 0);
    }
    return rc;
}

static int
test_ldu2_alias_without_canonical_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    state.dmr_alias_format[0] = 0x02;
    state.dmr_alias_block_len[0] = 1;
    state.data_block_counter[0] = 1;
    DSD_MEMCPY(state.dmr_alias_block_segment[0][0][0], "TEST", 4U);

    ldu2_maybe_finalize_lsd_alias(&state);

    rc |= expect_int("alias without call skips policy", g_policy_make_calls, 0);
    rc |= expect_int("alias without call resets format", state.dmr_alias_format[0], 0);
    return rc;
}

static int
test_ldu2_nondefinitive_metadata_preserves_prior_tuple(void) {
    static dsd_opts opts;
    static dsd_state state;
    Ldu2Frame frame;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&frame, 0, sizeof(frame));
    reset_hook_counters();

    state.payload_algid = 0x81;
    state.payload_keyid = 0x2345;
    state.payload_miP = 0x1122334455667788ULL;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;

    ldu2_print_decode_result(&frame);
    ldu2_maybe_enc_lockout(&opts, &state, &frame);

    rc |= expect_int("nondefinitive resolver sees prior ALGID", g_resolve_entry_algid, 0x81);
    rc |= expect_int("nondefinitive resolver sees prior KID", g_resolve_entry_keyid, 0x2345);
    rc |= expect_u64("nondefinitive resolver sees prior MI", g_resolve_entry_mi, 0x1122334455667788ULL);
    rc |= expect_int("nondefinitive LDU2 preserves ALGID", state.payload_algid, 0x81);
    rc |= expect_int("nondefinitive LDU2 preserves KID", state.payload_keyid, 0x2345);
    rc |= expect_u64("nondefinitive LDU2 preserves MI", state.payload_miP, 0x1122334455667788ULL);
    rc |= expect_int("nondefinitive LDU2 preserves classification", state.p25_crypto_state[0],
                     DSD_P25_CRYPTO_DECRYPTABLE);
    return rc;
}

static int
test_ldu2_decode_post_fec_rejects_malformed_ess_bits(void) {
    static dsd_state state;
    Ldu2Frame frame;
    int rc = 0;

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&frame, 0, sizeof(frame));
    reset_hook_counters();

    fill_ess_fields(frame.hex_data, 0x0102030405060708ULL, 0x09U, 0x80U, 0x1234U);
    frame.hex_data[3][0] = 2;
    frame.hex_data[2][2] = 2;
    fill_lsd_byte(frame.lowspeeddata + 0, 0x41U);
    fill_lsd_byte(frame.lowspeeddata + 16, 0x42U);
    state.payload_algid = 0x84;

    ldu2_decode_post_fec_fields(&state, &frame);

    rc |= expect_int("malformed ALGID falls back to zero", frame.algidhex, 0);
    rc |= expect_int("malformed KID falls back to zero", frame.kidhex, 0);
    rc |= expect_u64("malformed ESS keeps MI high", frame.mihex1, 0x01020304ULL);
    rc |= expect_u64("malformed ESS keeps MI low", frame.mihex2, 0x05060708ULL);
    rc |= expect_u64("malformed ESS keeps MI tail", frame.mihex3, 0x09ULL);
    rc |= expect_string("malformed ESS LSD1 bits", frame.lsd1, "01000001");
    rc |= expect_string("malformed ESS LSD2 bits", frame.lsd2, "01000010");
    rc |= expect_u8("encrypted malformed ESS suppresses LSD1", frame.lsd_hex1, 0U);
    rc |= expect_u8("encrypted malformed ESS suppresses LSD2", frame.lsd_hex2, 0U);
    return rc;
}

static int
test_ldu2_key_reporting_preserves_user_unmute(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.payload_algid = 0x81;
    state.R = 0x123456789ABCDEF0ULL;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    ldu2_report_decryption_key(&opts, &state);
    rc |= expect_int("RC4 0x81 reporting preserves user mute", opts.unmute_encrypted_p25, 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.payload_algid = 0x9F;
    state.R = 0x123456789ABCDEF0ULL;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    ldu2_report_decryption_key(&opts, &state);
    rc |= expect_int("RC4 0x9F reporting preserves user mute", opts.unmute_encrypted_p25, 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.payload_algid = 0x89;
    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 2U;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    state.A1[0] = 0x0011223344556677ULL;
    state.A2[0] = 0x8899AABBCCDDEEFFULL;
    ldu2_report_decryption_key(&opts, &state);
    rc |= expect_int("AES-128 reporting preserves user mute", opts.unmute_encrypted_p25, 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.payload_algid = 0x83;
    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 3U;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    ldu2_report_decryption_key(&opts, &state);
    rc |= expect_int("TDEA reporting preserves user mute", opts.unmute_encrypted_p25, 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.unmute_encrypted_p25 = 1;
    state.payload_algid = 0x82;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;
    ldu2_report_decryption_key(&opts, &state);
    rc |= expect_int("unsupported ALGID preserves explicit unmute", opts.unmute_encrypted_p25, 1);
    return rc;
}

static int
test_ldu2_lsd_alias_begin_clamps_length(void) {
    static dsd_state state;
    Ldu2Frame frame;

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&frame, 0, sizeof(frame));
    frame.lsd_hex1 = 0x02;
    frame.lsd_hex2 = 0x0B;
    frame.lsd1_okay = 1;
    frame.lsd2_okay = 1;

    ldu2_maybe_begin_lsd_alias(&state, &frame);

    int rc = 0;
    rc |= expect_int("alias begin format", state.dmr_alias_format[0], 0x02);
    rc |= expect_int("alias begin clamped length", state.dmr_alias_block_len[0], 8);
    rc |= expect_int("alias begin counter reset", state.data_block_counter[0], 0);
    return rc;
}

static int
test_ldu2_encrypted_trunk_lockout_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    Ldu2Frame frame;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&frame, 0, sizeof(frame));
    DSD_MEMSET(g_event_history, 0, sizeof(g_event_history));
    reset_hook_counters();

    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    opts.trunk_tune_enc_calls = 0;
    (void)DSD_SNPRINTF(opts.event_out_file, sizeof(opts.event_out_file), "%s", "events.log");
    state.event_history_s = g_event_history;
    state.payload_algid = 0xAA;
    state.payload_keyid = 0x2A2A;
    seed_p25_call(&state, 2468U, 0U);
    frame.algidhex = 0xAA;
    frame.kidhex = 0x2A2A;

    ldu2_maybe_enc_lockout(&opts, &state, &frame);

    rc |= expect_int("lockout state", state.p25_crypto_state[0], DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("lockout gate", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_int("lockout preserves algid", state.payload_algid, 0xAA);
    rc |= expect_int("lockout preserves kid", state.payload_keyid, 0x2A2A);
    rc |= expect_int("lockout does not make runtime policy", g_policy_make_calls, 0);
    rc |= expect_int("lockout does not learn runtime policy", g_policy_learn_calls, 0);
    rc |= expect_int("lockout logging delegated", g_watchdog_calls, 0);
    /* With an event log configured, the LDU2 still writes and stages no event of its own. */
    rc |= expect_int("lockout writes no event", g_write_event_calls, 0);
    rc |= expect_int("lockout pushes no event history", g_push_event_calls, 0);
    rc |= expect_int("lockout resets no event history", g_init_event_calls, 0);

    reset_hook_counters();
    state.p25_sm_force_release = 0;
    state.R = 0x1234U;
    ldu2_maybe_enc_lockout(&opts, &state, &frame);
    rc |= expect_int("lockout skipped force release", state.p25_sm_force_release, 0);
    rc |= expect_int("lockout skipped policy", g_policy_make_calls, 0);
    rc |= expect_int("matching key decryptable", state.p25_crypto_state[0], DSD_P25_CRYPTO_DECRYPTABLE);
    return rc;
}

/* Issue #575: the carrier boundary moved the carrier count while the LDU2 was read (a replay read adopting a recorded
   retune). Its encryption sync is read whole by the seventh voice frame but decodes only after the ninth, so it would
   publish the carrier left's algorithm, key and MI after the boundary ended that call: the LDU's encryption sync and
   low-speed data are dropped, as on a sync loss. */
static int
test_ldu2_split_by_a_carrier_boundary_publishes_no_encryption_sync(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    processLDU2(&opts, &state);
    rc |= expect_int("whole LDU2 reads nine voice frames", g_imbe_calls, 9);
    rc |= expect_int("whole LDU2 checks its encryption sync", (int)state.p25_p1_voice_fec_ok, 1);

    DSD_MEMSET(&state, 0, sizeof(state));
    reset_hook_counters();
    state.payload_algid = 0x81;
    state.payload_keyid = 0x1234;
    state.payload_miP = 0x0102030405060708ULL;
    g_boundary_at_imbe = 7; /* the eighth voice frame: the encryption sync and its parity were read before it */
    processLDU2(&opts, &state);
    rc |= expect_int("split LDU2 moved the carrier count", (int)state.carrier_seq, 1);
    rc |= expect_int("split LDU2 still reads the frame", g_imbe_calls, 9);
    rc |= expect_int("split LDU2 checks no encryption sync",
                     (int)(state.p25_p1_voice_fec_ok + state.p25_p1_voice_fec_err), 0);
    rc |= expect_int("split LDU2 publishes no algorithm", state.payload_algid, 0x81);
    rc |= expect_int("split LDU2 publishes no key", state.payload_keyid, 0x1234);
    rc |= expect_int("split LDU2 advances no MI", state.payload_miP == 0x0102030405060708ULL, 1);
    return rc;
}

/* A Signal search that leaves the LDU2 (its visit ended, or a command came), or a live read that gives up on a stalled
   input, cuts it: from the cut every symbol is an erasure getSymbol() stood in. No voice frame read across or after the
   cut plays, the first voice frame raises no voice activity unless it was read whole before the cut, and the
   encryption sync is dropped, as for an LDU2 the carrier boundary splits. */
static int
test_ldu2_cut_by_an_input_interruption_plays_and_publishes_nothing_after_the_cut(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    static const int cuts[2] = {0, 7};
    static const int frames_before[2] = {0, 7};
    for (int c = 0; c < 2; c++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        reset_hook_counters();
        state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        state.payload_algid = 0x81;
        state.payload_keyid = 0x1234;
        state.payload_miP = 0x0102030405060708ULL;
        g_interrupt_at_imbe = cuts[c];

        processLDU2(&opts, &state);

        rc |= expect_int("cut LDU2 is interrupted", state.input_interrupted, 1);
        rc |= expect_int("cut LDU2 moves no carrier count", (int)state.carrier_seq, 0);
        rc |= expect_int("cut LDU2 still reads the frame", g_imbe_calls, 9);
        rc |= expect_int("cut LDU2 plays only the frames before the cut", g_audio_play_calls, frames_before[c]);
        rc |= expect_int("cut LDU2 raises activity only on a whole first frame", g_active_calls, c == 0 ? 0 : 1);
        rc |= expect_int("cut LDU2 checks no encryption sync",
                         (int)(state.p25_p1_voice_fec_ok + state.p25_p1_voice_fec_err), 0);
        rc |= expect_int("cut LDU2 publishes no algorithm", state.payload_algid, 0x81);
        rc |= expect_int("cut LDU2 publishes no key", state.payload_keyid, 0x1234);
        rc |= expect_int("cut LDU2 advances no MI", state.payload_miP == 0x0102030405060708ULL, 1);
    }
    g_interrupt_at_imbe = -1;
    return rc;
}

/* Issue #1062: a voice user waiting for its Source ID Extension waits on past the LDU2 that stands one LDU after its
   LDU1, placed by where the LDU2 was entered (its sync and NID), not where its read ended, and read whole: an
   encryption sync that fails FEC changes nothing. An LDU2 out of place, one a carrier boundary split or one an input
   interruption cut ends the wait. */
static void
seed_extension_request(dsd_state* state, uint64_t request_clock) {
    state->symbol_clock_epoch = 2U;
    state->carrier_seq = 3U;
    state->p25_p1_sidext.call_epoch = 9U;
    state->p25_p1_sidext.ldu2_seen = 0U;
    state->p25_p1_sidext.place = dsd_state_p25p1_unit_place_now(state);
    state->p25_p1_sidext.place.clock = request_clock;
}

static int
test_ldu2_places_a_source_extension_request(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }

    for (int fec_fails = 0; fec_fails < 2; fec_fails++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        reset_hook_counters();
        g_hard_rs_result = fec_fails;
        g_soft_rs_result = fec_fails;
        state->symbol_clock = 20000U + 864U;
        seed_extension_request(state, 20000U);
        processLDU2(opts, state);
        rc |= expect_int(fec_fails ? "LDU2 failing FEC keeps the request" : "LDU2 keeps the request",
                         (int)state->p25_p1_sidext.call_epoch, 9);
        rc |= expect_int(fec_fails ? "LDU2 failing FEC is the one between" : "LDU2 is the one between",
                         state->p25_p1_sidext.ldu2_seen, 1);
        rc |= expect_int("LDU2 read past its entry", state->symbol_clock > 20000U + 864U + 12U, 1);
    }

    DSD_MEMSET(state, 0, sizeof(*state));
    reset_hook_counters();
    state->symbol_clock = 20000U + 864U + 40U;
    seed_extension_request(state, 20000U);
    processLDU2(opts, state);
    rc |= expect_int("LDU2 out of place drops the request", (int)state->p25_p1_sidext.call_epoch, 0);

    DSD_MEMSET(state, 0, sizeof(*state));
    reset_hook_counters();
    state->symbol_clock = 20000U + 864U;
    seed_extension_request(state, 20000U);
    g_boundary_at_imbe = 7;
    processLDU2(opts, state);
    rc |= expect_int("split LDU2 drops the request", (int)state->p25_p1_sidext.call_epoch, 0);

    DSD_MEMSET(state, 0, sizeof(*state));
    reset_hook_counters();
    state->symbol_clock = 20000U + 864U;
    seed_extension_request(state, 20000U);
    g_interrupt_at_imbe = 4;
    processLDU2(opts, state);
    rc |= expect_int("cut LDU2 drops the request", (int)state->p25_p1_sidext.call_epoch, 0);
    g_interrupt_at_imbe = -1;

    /* A stream flush while it was read (the clock's epoch moved; the carrier and the input held) also drops it. */
    DSD_MEMSET(state, 0, sizeof(*state));
    reset_hook_counters();
    state->symbol_clock = 20000U + 864U;
    seed_extension_request(state, 20000U);
    g_clock_epoch_at_imbe = 4;
    processLDU2(opts, state);
    rc |= expect_int("flushed LDU2 still decodes", (int)state->p25_p1_voice_fec_ok, 1);
    rc |= expect_int("flushed LDU2 drops the request", (int)state->p25_p1_sidext.call_epoch, 0);
    g_clock_epoch_at_imbe = -1;
    free(state);
    free(opts);
    return rc;
}

/* Issue #1062: on a transmission whose talker is in doubt the low-speed data Soft ID alias is not assembled (its
   characters may be two radios'), and what was being assembled goes. */
static int
test_ldu2_soft_id_refused_while_in_doubt(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (state == NULL) {
        return 1;
    }
    int rc = 0;
    const dsd_call_observation call_obs = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 100U,
        .policy_target_id = 100U,
        .ota_source_id = 1001U,
    };
    (void)dsd_call_state_observe(state, &call_obs, DSD_CALL_BOUNDARY_BEGIN);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    Ldu2Frame frame = {0};
    frame.lsd_hex1 = 0x02;
    frame.lsd_hex2 = 4;
    frame.lsd1_okay = 1;
    frame.lsd2_okay = 1;
    ldu2_handle_lsd_alias(state, &frame);
    rc |= expect_int("Soft ID header begins an alias", state->dmr_alias_format[0], 0x02);
    state->p25_p1_doubt_transmission = dsd_call_snapshot_transmission(&call);
    ldu2_handle_lsd_alias(state, &frame);
    rc |= expect_int("doubted: the alias being assembled goes", state->dmr_alias_format[0], 0);
    rc |= expect_int("doubted: nothing counted", state->data_block_counter[0], 0);
    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

/* An LDU2's crypto tuple is received only when the hard Reed-Solomon decode passed (see the HDU case). */
static int
test_ldu2_soft_recovered_crypto_is_not_received(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    for (int soft = 0; soft < 2; soft++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        reset_hook_counters();
        g_hard_rs_result = soft;
        g_soft_rs_result = 0;
        g_resolve_checked = -1;
        processLDU2(&opts, &state);
        rc |= expect_int(soft ? "soft-recovered LDU2 resolves" : "hard LDU2 resolves", g_resolve_checked >= 0, 1);
        rc |=
            expect_int(soft ? "soft-recovered LDU2 is not checked" : "hard LDU2 is checked", g_resolve_checked, !soft);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    dsd_decode_clock_use_test(42000000000ULL);
    rc |= test_ldu2_soft_recovered_crypto_is_not_received();
    rc |= test_ldu2_extracts_ess_fields();
    rc |= test_lsd_corrected_byte();
    rc |= test_ldu2_rs_reliability_uses_wire_order();
    rc |= test_ldu2_fec_outcomes();
    rc |= test_ldu2_hold_hysteresis_refreshes_only_recent_activity();
    rc |= test_ldu2_activity_is_independent_of_media_gate();
    rc |= test_ldu2_consume_trailing_status_feeds_classifier();
    rc |= test_ldu2_capture_lsd_reads_soft_octets_and_updates_counters();
    rc |= test_ldu2_decode_key_reporting_and_lsd_alias_state();
    rc |= test_ldu2_alias_without_canonical_call();
    rc |= test_ldu2_identities_come_from_the_open_p25_call_only();
    rc |= test_ldu2_nondefinitive_metadata_preserves_prior_tuple();
    rc |= test_ldu2_decode_post_fec_rejects_malformed_ess_bits();
    rc |= test_ldu2_key_reporting_preserves_user_unmute();
    rc |= test_ldu2_lsd_alias_begin_clamps_length();
    rc |= test_ldu2_encrypted_trunk_lockout_state();
    rc |= test_ldu2_split_by_a_carrier_boundary_publishes_no_encryption_sync();
    rc |= test_ldu2_cut_by_an_input_interruption_plays_and_publishes_nothing_after_the_cut();
    rc |= test_ldu2_places_a_source_extension_request();
    rc |= test_ldu2_soft_id_refused_while_in_doubt();
    dsd_decode_clock_use_system();
    return rc;
}

// NOLINTEND(bugprone-implicit-widening-of-multiplication-result,bugprone-suspicious-include)
