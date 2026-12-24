// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * NXDN grant tune matrix.
 *
 * Drives Type-C VCALL_ASSGN and Type-D SCCH busy grant paths with
 * result-returning trunk hooks. OK/PENDING must commit tuned state; rejected
 * results must leave voice-channel tune state untouched. While a call is held,
 * candidates go through admission: a duplicate never untunes the receiver, the
 * held talkgroup and outranking preempting calls take over, and a Type-D SCCH
 * relabels or moves the receiver only by the repeater it names.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/position.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

void NXDN_decode_VCALL_ASSGN(dsd_opts* opts, dsd_state* state, const uint8_t* Message);
void NXDN_decode_scch(dsd_opts* opts, dsd_state* state, const uint8_t* Message, uint8_t direction);
void NXDN_Elements_Content_decode(dsd_opts* opts, dsd_state* state, const uint8_t* ElementsContent,
                                  size_t ElementsContentBits);
dsd_call_kind nxdn_call_type_kind(uint8_t call_type, int type_d);
int nxdn_call_type_opens_call(uint8_t call_type);
// Defined here for the real-call-state build and by tests/test_support/call_state_stubs.c for the stubbed one.
// NOLINTNEXTLINE(misc-use-internal-linkage)
unsigned int dsd_call_state_stub_event_sync_count(uint8_t slot);

typedef enum {
    NXDN_MATRIX_TYPE_C = 0,
    NXDN_MATRIX_TYPE_D,
} nxdn_matrix_path;

typedef enum {
    NXDN_GUARD_GROUP_DISABLED = 0,
    NXDN_GUARD_PRIVATE_DISABLED,
    NXDN_GUARD_DATA_DISABLED,
    NXDN_GUARD_ALLOWLIST_BLOCK,
    NXDN_GUARD_MISSING_FREQ,
    NXDN_GUARD_MISSING_CC,
    NXDN_GUARD_SCCH_RECENT_ACTIVE,
    NXDN_GUARD_SCCH_REPEATER_ZERO,
} nxdn_guard_kind;

typedef struct {
    const char* name;
    nxdn_matrix_path path;
    uint8_t message_type;
    uint8_t call_type;
    uint16_t source;
    uint16_t target;
    uint16_t channel;
    int use_dfa;
    uint16_t ofn;
    uint8_t scch_gu;
    uint8_t scch_rep1;
    uint8_t scch_rep2;
    uint16_t scch_id;
    long expected_freq;
} nxdn_case;

static dsd_opts g_opts;
static dsd_state g_state;
static dsd_trunk_tune_result g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
static int g_tune_count = 0;
static long g_last_tune_freq = 0;
static int g_tune_cc_count = 0;
static long g_rigctl_freq = 0;
static int g_rigctl_queries = 0;

/*
 * Link stubs:
 * Pulling focused grant handlers from nxdn_element.c requires auxiliary
 * symbols that are irrelevant to this matrix.
 */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_message_type(const dsd_opts* opts, dsd_state* state, uint8_t MessageType) {
    (void)opts;
    (void)state;
    (void)MessageType;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_alias_decode_arib(dsd_opts* opts, dsd_state* state, const uint8_t* message_bits) {
    (void)opts;
    (void)state;
    (void)message_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_alias_decode_prop(dsd_opts* opts, dsd_state* state, const uint8_t* message_bits) {
    (void)opts;
    (void)state;
    (void)message_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_alias_reset(dsd_state* state) {
    (void)state;
}

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_channel_to_frequency(dsd_opts* opts, dsd_state* state, uint16_t channel) {
    (void)opts;
    if (!state || channel >= (uint16_t)(sizeof(state->trunk_chan_map) / sizeof(state->trunk_chan_map[0]))) {
        return 0;
    }
    return state->trunk_chan_map[channel];
}

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_channel_to_frequency_quiet(dsd_state* state, uint16_t channel) {
    if (!state || channel >= (uint16_t)(sizeof(state->trunk_chan_map) / sizeof(state->trunk_chan_map[0]))) {
        return 0;
    }
    return state->trunk_chan_map[channel];
}

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_channel_to_frequency_display(const dsd_state* state, uint16_t channel) {
    if (!state || channel >= (uint16_t)(sizeof(state->trunk_chan_map) / sizeof(state->trunk_chan_map[0]))) {
        return 0;
    }
    return state->trunk_chan_map[channel];
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_gps_report(const dsd_opts* opts, dsd_state* state, const uint8_t* input, size_t input_bits, uint32_t src,
                const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)input_bits;
    (void)src;
    (void)origin;
}

uint8_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_sentence_checker(const dsd_opts* opts, dsd_state* state, const uint8_t* input, uint8_t slot, int len_bytes,
                      int packet_verified, const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)slot;
    (void)len_bytes;
    (void)packet_verified;
    (void)origin;
    return 0U;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_payload_framed(const uint8_t* input, int len_bytes) {
    /* The real framing: line ends, then '$' or '!'. */
    for (int i = 0; input != NULL && i < len_bytes; i++) {
        unsigned octet = 0U;
        for (int b = 0; b < 8; b++) {
            octet = (octet << 1) | (input[(i * 8) + b] & 1U);
        }
        if (octet != (unsigned)'\r' && octet != (unsigned)'\n') {
            return octet == (unsigned)'$' || octet == (unsigned)'!';
        }
    }
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_trunk_diag_log_missing_channel_once(const dsd_opts* opts, dsd_state* state, uint16_t channel,
                                         const char* context) {
    (void)opts;
    (void)state;
    (void)channel;
    (void)context;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_note_current_call(dsd_opts* opts, dsd_state* state, uint8_t slot, const char* note) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)note;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    (void)opts;
    (void)state;
    (void)observation->ota_source_id;
    (void)observation->ota_target_id;
    (void)notice;
    (void)slot;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
LFSR128n(dsd_state* state) {
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
des_ofb_keystream_output(unsigned long long int mi, unsigned long long int key_ulli, uint8_t* output, int nblocks) {
    (void)mi;
    (void)key_ulli;
    (void)output;
    (void)nblocks;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
aes_ofb_keystream_output(const uint8_t* iv, const uint8_t* key, uint8_t* output, dsd_aes_key_size key_size,
                         int nblocks) {
    (void)iv;
    (void)key;
    (void)output;
    (void)key_size;
    (void)nblocks;
}

#ifdef NXDN_MATRIX_REAL_CALL_STATE
/* The real call state (src/core/util/call_state.c) stands in for test_support/call_state_stubs.c, whose event-sync
 * counter the cases read: counted here instead. */
static unsigned int g_event_sync_counts[DSD_CALL_STATE_SLOT_COUNT];

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    if (slot < DSD_CALL_STATE_SLOT_COUNT) {
        g_event_sync_counts[slot]++;
    }
}

unsigned int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_call_state_stub_event_sync_count(uint8_t slot) {
    return slot < DSD_CALL_STATE_SLOT_COUNT ? g_event_sync_counts[slot] : 0U;
}
#endif

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_rigctl_query_hook_get_current_freq_hz(const dsd_opts* opts) {
    (void)opts;
    g_rigctl_queries++;
    return g_rigctl_freq;
}

static dsd_trunk_tune_result
nxdn_hook_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)request_id;
    (void)ted_sps;
    g_tune_count++;
    g_last_tune_freq = freq;
    if (dsd_trunk_tune_result_is_ok(g_tune_result)) {
        if (opts) {
            opts->trunk_is_tuned = 1;
        }
        if (state) {
            state->p25_vc_freq[0] = freq;
            state->p25_vc_freq[1] = freq;
            state->trunk_vc_freq[0] = freq;
            state->trunk_vc_freq[1] = freq;
        }
    }
    return g_tune_result;
}

static dsd_trunk_tune_result
nxdn_hook_tune_to_cc(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)freq;
    (void)ted_sps;
    (void)request_id;
    g_tune_cc_count++;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static void
nxdn_install_hooks(void) {
    dsd_trunk_tuning_hooks hooks = {0};
    hooks.tune_to_freq_request = nxdn_hook_tune_to_freq;
    hooks.tune_to_cc_request = nxdn_hook_tune_to_cc;
    dsd_trunk_tuning_hooks_set(hooks);
}

static int
nxdn_expect(int cond, const char* case_label, const char* step, const char* check) {
    if (cond) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL case=%s result=%s check=%s\n", case_label, step, check);
    return 1;
}

static void
write_bits_u32(uint8_t* bits, size_t start, uint32_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        size_t shift = (nbits - 1U) - i;
        bits[start + i] = (uint8_t)((value >> shift) & 1U);
    }
}

static void
set_message_type(uint8_t* bits, uint8_t type) {
    bits[2] = (uint8_t)((type >> 5U) & 1U);
    bits[3] = (uint8_t)((type >> 4U) & 1U);
    bits[4] = (uint8_t)((type >> 3U) & 1U);
    bits[5] = (uint8_t)((type >> 2U) & 1U);
    bits[6] = (uint8_t)((type >> 1U) & 1U);
    bits[7] = (uint8_t)(type & 1U);
}

static void
build_vcall_assgn(uint8_t* message_bits, const nxdn_case* test_case) {
    DSD_MEMSET(message_bits, 0, 128);
    set_message_type(message_bits, test_case->message_type);
    write_bits_u32(message_bits, 16U, test_case->call_type & 0x7U, 3U);
    write_bits_u32(message_bits, 24U, test_case->source, 16U);
    write_bits_u32(message_bits, 40U, test_case->target, 16U);
    write_bits_u32(message_bits, 62U, test_case->channel & 0x03FFU, 10U);
    if (test_case->use_dfa) {
        write_bits_u32(message_bits, 64U, test_case->ofn, 16U);
    }
}

static void
build_scch(uint8_t* message_bits, const nxdn_case* test_case) {
    DSD_MEMSET(message_bits, 0, 32);
    write_bits_u32(message_bits, 0U, 0U, 2U);
    write_bits_u32(message_bits, 3U, test_case->scch_rep1, 5U);
    write_bits_u32(message_bits, 8U, test_case->scch_rep2, 5U);
    write_bits_u32(message_bits, 13U, test_case->scch_id, 11U);
    message_bits[24] = test_case->scch_gu ? 1U : 0U;
}

static void
build_scch_identity(uint8_t* message_bits, uint8_t sf, uint8_t rep1, uint16_t id) {
    DSD_MEMSET(message_bits, 0, 32);
    write_bits_u32(message_bits, 0U, sf, 2U);
    write_bits_u32(message_bits, 3U, rep1, 5U);
    write_bits_u32(message_bits, 13U, id, 11U);
}

static void
nxdn_setup_fixture(const nxdn_case* test_case) {
    dsd_state_ext_free_all(&g_state);
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));

    g_opts.trunk_enable = 1;
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_tune_private_calls = 1;
    g_opts.trunk_tune_data_calls = 1;
    g_opts.trunk_hangtime = 1.0f;

    g_state.p25_cc_freq = 935000000L;
    g_state.trunk_cc_freq = 935000000L;
    g_state.lastsynctype = DSD_SYNC_NXDN_POS;
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    g_state.nxdn_rcn = test_case->use_dfa ? 1 : 0;
    /* A confirmed transmission's messages: an SCCH acts only on one (nxdn_run_unconfirmed_scch_case()). */
    g_state.nxdn_confirmed = 1;

    if (test_case->path == NXDN_MATRIX_TYPE_C) {
        uint16_t map_channel = test_case->use_dfa ? test_case->ofn : test_case->channel;
        g_state.trunk_chan_map[map_channel] = test_case->expected_freq;
    } else {
        g_state.trunk_chan_map[31] = g_state.p25_cc_freq;
        g_state.trunk_chan_map[test_case->scch_rep1] = test_case->expected_freq;
        g_state.trunk_chan_map[test_case->scch_rep2] = g_state.p25_cc_freq;
    }

    g_tune_count = 0;
    g_last_tune_freq = 0;
    g_tune_cc_count = 0;
    g_rigctl_freq = 0;
    g_rigctl_queries = 0;
}

static void
nxdn_run_case_decode(const nxdn_case* test_case) {
    uint8_t message[128];
    if (test_case->path == NXDN_MATRIX_TYPE_C) {
        build_vcall_assgn(message, test_case);
        NXDN_decode_VCALL_ASSGN(&g_opts, &g_state, message);
    } else {
        build_scch(message, test_case);
        NXDN_decode_scch(&g_opts, &g_state, message, 1);
    }
}

static int
nxdn_run_tune_result_case(const nxdn_case* test_case, dsd_trunk_tune_result result, const char* result_name) {
    g_tune_result = result;
    nxdn_setup_fixture(test_case);
    nxdn_install_hooks();

    nxdn_run_case_decode(test_case);

    const int accepted = dsd_trunk_tune_result_is_ok(result);
    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 1, test_case->name, result_name, "tune attempted once");
    rc |= nxdn_expect(g_last_tune_freq == test_case->expected_freq, test_case->name, result_name,
                      "tune frequency matches map");

    if (accepted) {
        rc |= nxdn_expect(g_opts.trunk_is_tuned == 1, test_case->name, result_name, "accepted tune set tuned flags");
        rc |= nxdn_expect(g_state.p25_vc_freq[0] == test_case->expected_freq
                              && g_state.trunk_vc_freq[0] == test_case->expected_freq,
                          test_case->name, result_name, "accepted tune set VC frequency state");
        rc |= nxdn_expect(g_state.lastsynctype == DSD_SYNC_NONE, test_case->name, result_name,
                          "accepted tune reset last sync");
        rc |= nxdn_expect(g_state.nxdn_sacch_frame_segment[0][0] == 1, test_case->name, result_name,
                          "accepted tune reset SACCH segments");
    } else {
        rc |= nxdn_expect(g_opts.trunk_is_tuned == 0, test_case->name, result_name,
                          "rejected tune left tuned flags clear");
        rc |= nxdn_expect(g_state.p25_vc_freq[0] == 0 && g_state.trunk_vc_freq[0] == 0, test_case->name, result_name,
                          "rejected tune left VC frequency state clear");
        rc |= nxdn_expect(g_state.lastsynctype == DSD_SYNC_NXDN_POS, test_case->name, result_name,
                          "rejected tune preserved last sync");
        rc |= nxdn_expect(g_state.nxdn_sacch_frame_segment[0][0] == 0, test_case->name, result_name,
                          "rejected tune did not reset SACCH segments");
    }
    return rc;
}

static uint16_t
nxdn_case_map_channel(const nxdn_case* test_case) {
    if (test_case->path == NXDN_MATRIX_TYPE_C) {
        return test_case->use_dfa ? test_case->ofn : test_case->channel;
    }
    return test_case->scch_rep1;
}

static void
nxdn_apply_no_tune_guard(nxdn_case* test_case, nxdn_guard_kind guard) {
    switch (guard) {
        case NXDN_GUARD_GROUP_DISABLED: g_opts.trunk_tune_group_calls = 0; break;
        case NXDN_GUARD_PRIVATE_DISABLED: g_opts.trunk_tune_private_calls = 0; break;
        case NXDN_GUARD_DATA_DISABLED: g_opts.trunk_tune_data_calls = 0; break;
        case NXDN_GUARD_ALLOWLIST_BLOCK: g_opts.trunk_use_allow_list = 1; break;
        case NXDN_GUARD_MISSING_FREQ: g_state.trunk_chan_map[nxdn_case_map_channel(test_case)] = 0; break;
        case NXDN_GUARD_MISSING_CC:
            g_state.p25_cc_freq = 0;
            g_state.trunk_cc_freq = 0;
            if (test_case->path == NXDN_MATRIX_TYPE_D) {
                g_state.trunk_chan_map[31] = 0;
                g_state.trunk_chan_map[test_case->scch_rep2] = 0;
            }
            break;
        case NXDN_GUARD_SCCH_RECENT_ACTIVE: g_state.last_vc_sync_time = dsd_decode_time(); break;
        case NXDN_GUARD_SCCH_REPEATER_ZERO:
            test_case->scch_rep1 = 0U;
            g_state.trunk_chan_map[nxdn_case_map_channel(test_case)] = 0;
            break;
    }
}

static int
nxdn_run_no_tune_guard_case(const nxdn_case* base_case, nxdn_guard_kind guard, const char* guard_name) {
    nxdn_case test_case = *base_case;
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&test_case);
    nxdn_apply_no_tune_guard(&test_case, guard);
    nxdn_install_hooks();

    nxdn_run_case_decode(&test_case);

    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 0, test_case.name, guard_name, "guard did not attempt tune");
    rc |= nxdn_expect(g_last_tune_freq == 0, test_case.name, guard_name, "guard left tune frequency clear");
    rc |= nxdn_expect(g_opts.trunk_is_tuned == 0, test_case.name, guard_name, "guard left tuned flags clear");
    rc |= nxdn_expect(g_state.p25_vc_freq[0] == 0 && g_state.trunk_vc_freq[0] == 0, test_case.name, guard_name,
                      "guard left VC frequency state clear");
    rc |=
        nxdn_expect(g_state.lastsynctype == DSD_SYNC_NXDN_POS, test_case.name, guard_name, "guard preserved last sync");
    rc |= nxdn_expect(g_state.nxdn_sacch_frame_segment[0][0] == 0, test_case.name, guard_name,
                      "guard did not reset SACCH segments");
    return rc;
}

static int
nxdn_run_retry_after_reject_case(const nxdn_case* test_case) {
    g_tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    nxdn_setup_fixture(test_case);
    nxdn_install_hooks();

    nxdn_run_case_decode(test_case);

    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 1, test_case->name, "retry-after-deferred", "deferred tune attempted");
    rc |= nxdn_expect(g_opts.trunk_is_tuned == 0 && g_state.trunk_vc_freq[0] == 0, test_case->name,
                      "retry-after-deferred", "deferred tune left state clear");

    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_run_case_decode(test_case);

    rc |= nxdn_expect(g_tune_count == 2, test_case->name, "retry-after-deferred", "later grant retried tune");
    rc |= nxdn_expect(g_last_tune_freq == test_case->expected_freq, test_case->name, "retry-after-deferred",
                      "retried tune frequency matches map");
    rc |= nxdn_expect(g_opts.trunk_is_tuned == 1, test_case->name, "retry-after-deferred",
                      "retried tune set tuned flags");
    rc |= nxdn_expect(g_state.p25_vc_freq[0] == test_case->expected_freq
                          && g_state.trunk_vc_freq[0] == test_case->expected_freq,
                      test_case->name, "retry-after-deferred", "retried tune set VC frequency state");
    return rc;
}

static int
nxdn_run_duplicate_no_tune_case(void) {
    nxdn_case duplicate = {
        "type-c-duplicate-no-tune", NXDN_MATRIX_TYPE_C, 0x05U, 1U, 2100U, 1100U, 16U, 0, 0, 0, 0, 0, 0, 936012500L,
    };
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&duplicate);
    g_opts.trunk_is_tuned = 1;
    g_state.last_vc_sync_time = dsd_decode_time();
    g_state.p25_vc_freq[0] = duplicate.expected_freq;
    g_state.trunk_vc_freq[0] = duplicate.expected_freq;

    nxdn_install_hooks();

    nxdn_run_case_decode(&duplicate);

    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 0, duplicate.name, "duplicate", "duplicate grant did not tune");
    rc |= nxdn_expect(g_opts.trunk_is_tuned == 1, duplicate.name, "duplicate", "duplicate grant preserved tuned flags");
    rc |= nxdn_expect(g_state.p25_vc_freq[0] == duplicate.expected_freq, duplicate.name, "duplicate",
                      "duplicate grant preserved existing VC frequency");
    return rc;
}

static int
nxdn_run_active_other_tg_no_tune_case(void) {
    nxdn_case active = {
        "type-c-active-other-tg-no-tune",
        NXDN_MATRIX_TYPE_C,
        0x04U,
        1U,
        2100U,
        1100U,
        16U,
        0,
        0,
        0,
        0,
        0,
        0,
        936012500L,
    };
    const long existing_freq = 936912500L;
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&active);
    g_opts.trunk_is_tuned = 1;
    g_state.p25_vc_freq[0] = existing_freq;
    g_state.trunk_vc_freq[0] = existing_freq;
    nxdn_install_hooks();

    nxdn_run_case_decode(&active);

    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 0, active.name, "active-other-tg", "active non-held call did not retune");
    rc |= nxdn_expect(g_opts.trunk_is_tuned == 1, active.name, "active-other-tg",
                      "active non-held call preserved tuned flags");
    rc |= nxdn_expect(g_state.p25_vc_freq[0] == existing_freq && g_state.trunk_vc_freq[0] == existing_freq, active.name,
                      "active-other-tg", "active non-held call preserved VC frequency");
    return rc;
}

static int
nxdn_run_hold_match_retune_case(void) {
    nxdn_case hold = {
        "type-c-hold-match-retune", NXDN_MATRIX_TYPE_C, 0x05U, 1U, 2100U, 1100U, 16U, 0, 0, 0, 0, 0, 0, 936012500L,
    };
    const long existing_freq = 936912500L;
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&hold);
    g_opts.trunk_is_tuned = 1;
    g_state.tg_hold = hold.target;
    g_state.last_vc_sync_time = dsd_decode_time();
    g_state.p25_vc_freq[0] = existing_freq;
    g_state.trunk_vc_freq[0] = existing_freq;
    nxdn_install_hooks();

    nxdn_run_case_decode(&hold);

    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 1, hold.name, "hold-match", "held duplicate grant retuned");
    rc |= nxdn_expect(g_last_tune_freq == hold.expected_freq, hold.name, "hold-match",
                      "held duplicate tune frequency matches map");
    rc |= nxdn_expect(g_state.p25_vc_freq[0] == hold.expected_freq && g_state.trunk_vc_freq[0] == hold.expected_freq,
                      hold.name, "hold-match", "held duplicate updated VC frequency");
    rc |= nxdn_expect(g_state.lastsynctype == DSD_SYNC_NONE, hold.name, "hold-match", "held duplicate reset last sync");
    return rc;
}

static int
nxdn_run_scch_termination_case(void) {
    const nxdn_case termination = {
        "type-d-scch-termination", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 31U, 3U, 1400U, 935000000L,
    };
    nxdn_setup_fixture(&termination);
    g_state.last_vc_sync_time = dsd_decode_time();
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = termination.scch_id,
    };
    (void)dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    g_state.nxdn_session.active = 1U;
    dsd_nxdn_session_hold_iv(&g_state, 0x1122334455667788ULL);

    nxdn_run_case_decode(&termination);

    dsd_call_snapshot call;
    int rc = 0;
    rc |= nxdn_expect(g_state.nxdn_session.active == 0U && g_state.nxdn_session.iv_waits == 0U, termination.name,
                      "termination", "the cipher session is dropped");
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1, termination.name, "termination",
                      "canonical call exists");
    rc |= nxdn_expect(call.phase == DSD_CALL_PHASE_ENDED, termination.name, "termination", "canonical call ended");
    rc |= nxdn_expect(dsd_call_state_stub_event_sync_count(0U) == 1U, termination.name, "termination",
                      "ended slot synchronized");
    return rc;
}

/* An encrypted call in progress: a DES or AES session, the IV received for the next one, and the cipher established. */
static void
hold_cipher_session(uint8_t cipher) {
    g_state.nxdn_session.active = 1U;
    g_state.nxdn_session.position = 98;
    dsd_nxdn_session_hold_iv(&g_state, 0x1122334455667788ULL);
    nxdn_cipher_force(&g_state, cipher);
}

/* Whether the session and the waiting IV are there (@p kept) or both gone. */
static int
expect_cipher_session(const char* name, const char* step, int kept) {
    return nxdn_expect((g_state.nxdn_session.active != 0U) == kept && (g_state.nxdn_session.iv_waits != 0U) == kept,
                       name, step, kept ? "the cipher session is kept" : "the cipher session is dropped");
}

/* Repeater in Use / Go to Repeater 31 ends the sending in an INFO2 as in an INFO4 (TS 2-E Table 5.1-5, "ISM / OSM INFO4
 * (EOT)": structure 00b or 10b): the call ends either way. Once the voice window has run out, an INFO4 EOT returns the
 * tuner to the frequency repeater 31 maps to, as on main. An INFO2 EOT retunes nothing, as on main: the receiver is not
 * marked as following a voice channel, and the release the frame's FACCH1 carries still runs. */
static int
nxdn_run_scch_info2_termination_returns_case(void) {
    const nxdn_case termination = {
        "type-d-scch-info2-termination", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 31U, 3U, 1400U, 935000000L,
    };
    int rc = 0;
    for (int info2 = 0; info2 < 2; info2++) {
        g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        nxdn_setup_fixture(&termination);
        nxdn_install_hooks();
        const dsd_call_observation observation = {
            .protocol = DSD_SYNC_NXDN_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = termination.scch_id,
        };
        (void)dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_BEGIN);
        uint8_t message[32];
        build_scch(message, &termination);
        write_bits_u32(message, 0U, info2 ? 2U : 0U, 2U);
        hold_cipher_session(2U);
        NXDN_decode_scch(&g_opts, &g_state, message, 1);
        rc |= expect_cipher_session(termination.name, info2 ? "info2" : "info4", 0);
        rc |= nxdn_expect((g_state.nxdn_cipher_type == 0) == (info2 == 0), termination.name, info2 ? "info2" : "info4",
                          "only the return to another carrier forgets the cipher");
        dsd_call_snapshot call;
        rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ENDED,
                          termination.name, info2 ? "info2" : "info4", "the call ended");
        if (info2) {
            rc |= nxdn_expect(g_tune_count == 0 && g_tune_cc_count == 0 && g_opts.trunk_is_tuned == 0, termination.name,
                              "info2", "an INFO2 EOT retunes nothing and follows no voice channel");
        } else {
            rc |= nxdn_expect(g_tune_count == 1 && g_last_tune_freq == termination.expected_freq, termination.name,
                              "info4", "an INFO4 EOT returns the tuner, as on main");
        }
    }
    return rc;
}

/* A busy INFO4 or INFO2 naming the Null ID (TS 1-E Tables 6.6-5, 6.6-6) on a mapped repeater, with no voice heard
 * lately: it names no call, so it tunes nowhere, whatever its G/U bit (test_type_d_null_id_names_no_destination() covers
 * its recent activity). */
static int
nxdn_run_scch_null_destination_case(void) {
    const nxdn_case null_id = {
        "type-d-scch-null-destination", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 5U, 3U, 0U, 852512500L,
    };
    int rc = 0;
    for (int variant = 0; variant < 4; variant++) {
        g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        nxdn_setup_fixture(&null_id);
        nxdn_install_hooks();
        uint8_t message[32];
        build_scch(message, &null_id);
        write_bits_u32(message, 0U, (variant & 1) ? 2U : 0U, 2U);
        message[24] = (variant & 2) ? 1U : 0U;
        NXDN_decode_scch(&g_opts, &g_state, message, 1);
        rc |= nxdn_expect(g_tune_count == 0 && g_tune_cc_count == 0, null_id.name, (variant & 1) ? "info2" : "info4",
                          "no tune for the null destination");
    }
    return rc;
}

/* An SCCH that passed its 7-bit CRC on a transmission nothing has confirmed (a false IDAS sync) moves nothing: no
 * control channel from the map, no tune, no call end. On a confirmed one its termination still ends an NXDN call
 * only, never another protocol's call on slot 0. */
static int
nxdn_run_unconfirmed_scch_case(void) {
    static const nxdn_case busy = {
        "type-d-scch-unconfirmed-busy", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6U, 3U, 1400U, 938012500L,
    };
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&busy);
    g_state.nxdn_confirmed = 0;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    nxdn_install_hooks();
    nxdn_run_case_decode(&busy);

    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 0, busy.name, "unconfirmed", "no tune");
    rc |= nxdn_expect(g_state.p25_cc_freq == 0 && g_state.trunk_cc_freq == 0, busy.name, "unconfirmed",
                      "no control channel from the map");

    static const nxdn_case termination = {
        "type-d-scch-unconfirmed-termination",
        NXDN_MATRIX_TYPE_D,
        0U,
        0U,
        0U,
        0U,
        0U,
        0,
        0,
        0,
        31U,
        3U,
        1400U,
        935000000L,
    };

    static const struct {
        const char* name;
        int protocol;
        int confirmed;
    } calls[] = {
        {"unconfirmed-nxdn-call", DSD_SYNC_NXDN_POS, 0},
        {"confirmed-p25-call", DSD_SYNC_P25P1_POS, 1},
    };

    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        nxdn_setup_fixture(&termination);
        g_state.nxdn_confirmed = (uint8_t)calls[i].confirmed;
        g_state.last_vc_sync_time = dsd_decode_time();
        const dsd_call_observation observation = {
            .protocol = calls[i].protocol,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = termination.scch_id,
        };
        (void)dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_BEGIN);
        const unsigned int syncs_before = dsd_call_state_stub_event_sync_count(0U);
        nxdn_run_case_decode(&termination);

        dsd_call_snapshot call;
        rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1, termination.name, calls[i].name, "call exists");
        rc |= nxdn_expect(call.phase == DSD_CALL_PHASE_ACTIVE, termination.name, calls[i].name, "call stays active");
        rc |= nxdn_expect(dsd_call_state_stub_event_sync_count(0U) == syncs_before, termination.name, calls[i].name,
                          "no event sync");
    }
    return rc;
}

/* Where the receiver is when a busy repeater message arrives (nxdn_idas_assoc()). */
typedef enum {
    NXDN_RX_TUNED_THERE = 0, /* tuned to the message's repeater: MATCH */
    NXDN_RX_TUNED_ELSEWHERE, /* tuned to another repeater: OTHER */
    NXDN_RX_UNKNOWN,         /* nothing names the receiver's frequency: UNKNOWN */
    NXDN_RX_RIGCTL_THERE,    /* rigctl on an audio input, no followed route, the peer on the repeater: MATCH */
    NXDN_RX_RIGCTL_FAILS,    /* rigctl on an audio input whose frequency query fails: UNKNOWN */
} nxdn_rx_kind;

/* An anonymous live call takes a busy message's target only when the message names the receiver's repeater. */
static int
nxdn_run_scch_busy_enrich_case(const char* variant, nxdn_rx_kind rx, int expect_relabel) {
    const nxdn_case busy = {
        "type-d-scch-busy-enrich", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6U, 3U, 1400U, 938012500L,
    };
    const long other_freq = 939512500L;
    nxdn_setup_fixture(&busy);
    g_state.trunk_chan_map[9] = other_freq;
    switch (rx) {
        case NXDN_RX_TUNED_THERE:
        case NXDN_RX_TUNED_ELSEWHERE:
            g_opts.trunk_is_tuned = 1;
            g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] =
                rx == NXDN_RX_TUNED_THERE ? busy.expected_freq : other_freq;
            break;
        case NXDN_RX_UNKNOWN: break;
        case NXDN_RX_RIGCTL_THERE:
        case NXDN_RX_RIGCTL_FAILS:
            g_opts.use_rigctl = 1;
            g_opts.audio_in_type = AUDIO_IN_PULSE;
            g_rigctl_freq = rx == NXDN_RX_RIGCTL_THERE ? busy.expected_freq : 0;
            break;
    }
    g_state.last_vc_sync_time = dsd_decode_time();
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    (void)dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);

    dsd_call_snapshot call;
    (void)dsd_call_state_get(&g_state, 0U, &call);
    const uint64_t previous_epoch = call.epoch;

    nxdn_install_hooks();
    nxdn_run_case_decode(&busy);
    nxdn_run_case_decode(&busy);

    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 0, busy.name, variant, "busy update did not retune");
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1, busy.name, variant, "canonical call exists");
    rc |= nxdn_expect(call.phase == DSD_CALL_PHASE_ACTIVE, busy.name, variant, "canonical call remains active");
    rc |= nxdn_expect(call.epoch == previous_epoch, busy.name, variant, "anonymous call kept its epoch");
    if (expect_relabel) {
        rc |= nxdn_expect(call.ota_target_id == busy.scch_id && call.policy_target_id == busy.scch_id, busy.name,
                          variant, "busy target applied to canonical call");
        rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == busy.scch_id, busy.name, variant,
                          "busy target became the held call");
    } else {
        rc |= nxdn_expect(call.ota_target_id == 0U && call.policy_target_id == 0U, busy.name, variant,
                          "another repeater's target left the call alone");
        rc |= nxdn_expect(g_state.nxdn_call.valid == 0U, busy.name, variant, "no held call was named");
    }
    rc |= nxdn_expect(call.media_active == 1U, busy.name, variant, "media state preserved");
    if (rx == NXDN_RX_RIGCTL_THERE || rx == NXDN_RX_RIGCTL_FAILS) {
        /* Each message asks where the receiver is, but a rigctl query is a round trip: once per tuning generation,
         * a failed one included. */
        rc |= nxdn_expect(g_rigctl_queries == 1, busy.name, variant, "one rigctl query per tuning generation");
    }
    return rc;
}

static int
nxdn_run_scch_identity_context_case(void) {
    const nxdn_case context = {
        "type-d-scch-identity-context", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 0, 0, 0, 0,
    };
    nxdn_setup_fixture(&context);
    /* The receiver is on repeater 7, where the call is. */
    g_state.trunk_chan_map[7] = 938012500L;
    g_state.trunk_chan_map[8] = 938512500L;
    g_opts.trunk_is_tuned = 1;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 938012500L;
    g_state.last_vc_sync_time = dsd_decode_time();
    dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1400U,
        .policy_target_id = 1400U,
        .ota_source_id = 1100U,
        .channel = 7U,
        .frequency_hz = 938012500L,
        .service_options = 0x85U,
        .emergency = 1U,
        .priority = 5U,
        .has_service_metadata = 1U,
    };
    DSD_SNPRINTF(observation.source_text, sizeof(observation.source_text), "%s", "SOURCE 1100");
    DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", "TARGET 1400");
    DSD_SNPRINTF(observation.route_text[0], sizeof(observation.route_text[0]), "%s", "RAN 7");
    (void)dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    const dsd_call_crypto_update crypto = {
        .classification = DSD_CALL_CRYPTO_ENCRYPTED_PENDING,
        .algid = 3U,
        .kid = 42U,
        .mi = 0x12345678U,
        .audio_permitted = 0U,
    };
    (void)dsd_call_state_update_crypto(&g_state, 0U, DSD_SYNC_NXDN_POS, &crypto);
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(&g_state, 0U, &call);
    uint64_t previous_epoch = call.epoch;

    uint8_t message[32];
    int rc = 0;
    /* A target message naming another repeater is another call: the held one keeps its target and epoch. */
    build_scch_identity(message, 2U, 8U, 1600U);
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.ota_target_id == 1400U
                          && call.policy_target_id == 1400U && call.epoch == previous_epoch,
                      context.name, "other-repeater", "another repeater's target left the call alone");

    build_scch_identity(message, 2U, 7U, 1500U);
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);

    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1, context.name, "target-fragment",
                      "canonical call exists");
    rc |= nxdn_expect(call.ota_target_id == 1500U && call.policy_target_id == 1500U, context.name, "target-fragment",
                      "target updated");
    rc |= nxdn_expect(call.epoch != previous_epoch, context.name, "target-fragment", "replacement epoch started");
    /* Another target is another call (issue #903): it takes the carrier and its media, never the previous call's
       talker, service metadata or crypto. */
    rc |= nxdn_expect(call.ota_source_id == 0U && call.source_text[0] == '\0', context.name, "target-fragment",
                      "no talker carried");
    rc |= nxdn_expect(call.channel == 7U && call.frequency_hz == 938012500L, context.name, "target-fragment",
                      "route preserved");
    rc |= nxdn_expect(call.has_service_metadata == 0U && call.emergency == 0U, context.name, "target-fragment",
                      "no service metadata carried");
    rc |= nxdn_expect(call.crypto == DSD_CALL_CRYPTO_UNKNOWN, context.name, "target-fragment", "no crypto carried");
    rc |= nxdn_expect(call.media_active == 1U, context.name, "target-fragment", "media state preserved");
    rc |=
        nxdn_expect(strcmp(call.route_text[0], "RAN 7") == 0, context.name, "target-fragment", "route text preserved");
    previous_epoch = call.epoch;

    build_scch_identity(message, 1U, 0U, 1200U);
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1, context.name, "source-fragment",
                      "canonical call exists");
    rc |= nxdn_expect(call.ota_target_id == 1500U && call.policy_target_id == 1500U, context.name, "source-fragment",
                      "target preserved");
    rc |= nxdn_expect(call.ota_source_id == 1200U, context.name, "source-fragment", "source updated");
    rc |= nxdn_expect(call.epoch == previous_epoch, context.name, "source-fragment", "the talker fills the call in");
    rc |= nxdn_expect(call.channel == 7U && call.frequency_hz == 938012500L, context.name, "source-fragment",
                      "route preserved");
    rc |= nxdn_expect(call.media_active == 1U, context.name, "source-fragment", "media state preserved");
    return rc;
}

/* ---- Admission while a call is held ------------------------------------------------------------------------- */

static void
at_seconds(double seconds) {
    dsd_decode_clock_test_set_ns((uint64_t)(seconds * 1e9));
}

static void
policy_row(uint32_t id, int priority, int preempt) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(id, "A", "test", DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return;
    }
    row.priority = priority;
    row.preempt = (uint8_t)preempt;
    (void)dsd_tg_policy_upsert_exact(&g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
}

/* A Type-C fixture with channels 16-19 mapped and the control channel known, untuned on the control channel. */
static void
type_c_fixture(void) {
    const nxdn_case base = {"type-c", NXDN_MATRIX_TYPE_C, 0x04U, 1U, 2100U, 1100U, 16U, 0, 0, 0, 0, 0, 0, 936012500L};
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&base);
    for (uint16_t ch = 16U; ch <= 19U; ch++) {
        g_state.trunk_chan_map[ch] = 936012500L + ((long)(ch - 16U) * 500000L);
    }
    nxdn_install_hooks();
}

static long
type_c_freq(uint16_t ch) {
    return 936012500L + ((long)(ch - 16U) * 500000L);
}

static void
send_call_assignment(uint8_t message_type, uint8_t call_type, uint16_t source, uint16_t target, uint16_t channel) {
    const nxdn_case c = {"", NXDN_MATRIX_TYPE_C, message_type, call_type, source, target, channel, 0, 0, 0, 0, 0, 0, 0};
    uint8_t message[128];
    build_vcall_assgn(message, &c);
    NXDN_decode_VCALL_ASSGN(&g_opts, &g_state, message);
}

static void
send_assignment(uint8_t message_type, uint16_t target, uint16_t channel) {
    send_call_assignment(message_type, 1U, 2100U, target, channel);
}

/* A checked VCALL of call type @p call_type of a confirmed transmission on the channel the receiver is on. */
static void
send_vcall_of_type(uint8_t call_type, uint16_t source, uint16_t target) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x01U);
    write_bits_u32(bits, 16U, call_type & 0x7U, 3U);
    write_bits_u32(bits, 24U, source, 16U);
    write_bits_u32(bits, 40U, target, 16U);
    g_state.nxdn_confirmed = 1;
    NXDN_Elements_Content_decode(&g_opts, &g_state, bits, sizeof(bits));
}

static void
send_vcall(uint16_t source, uint16_t target) {
    send_vcall_of_type(1U, source, target);
}

static void
send_disc(void) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x11U);
    NXDN_Elements_Content_decode(&g_opts, &g_state, bits, sizeof(bits));
}

/* Voice is being heard on the receiver's channel now. */
static void
voice_live(void) {
    g_state.last_vc_sync_time = dsd_decode_time();
}

/* A duplicate assignment heard on a voice channel past its call's hangtime is refused (here by the allow-list, or for
 * an unmapped channel) without untuning the receiver: DISC still takes it back to the control channel, and the voice
 * channel never becomes the control channel. */
static int
nxdn_run_refused_duplicate_keeps_tuned_case(void) {
    static const char* const test_case = "type-c-refused-duplicate-keeps-tuned";
    const long vc = type_c_freq(19U);
    int rc = 0;
    for (int variant = 0; variant < 3; variant++) {
        const char* const result_name = variant == 0 ? "allowlist" : (variant == 1 ? "unmapped" : "no-control-channel");
        type_c_fixture();
        g_opts.trunk_is_tuned = 1;
        g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = vc;
        g_state.last_vc_sync_time = dsd_decode_time() - 4; /* past the 1 s hangtime */
        g_opts.use_rigctl = 1;
        g_rigctl_freq = vc;
        if (variant == 0) {
            g_opts.trunk_use_allow_list = 1;
        } else if (variant == 1) {
            g_state.trunk_chan_map[16] = 0;
        } else {
            g_state.p25_cc_freq = 0;
            g_state.trunk_cc_freq = 0;
        }
        send_assignment(0x05U, 1100U, 16U);
        rc |= nxdn_expect(g_tune_count == 0, test_case, result_name, "refused duplicate did not tune");
        rc |= nxdn_expect(g_opts.trunk_is_tuned == 1, test_case, result_name,
                          "refused duplicate kept the receiver tuned");
        rc |= nxdn_expect(variant == 2 ? g_state.p25_cc_freq == 0 : g_state.p25_cc_freq == 935000000L, test_case,
                          result_name, "voice channel not anchored as the control channel");
        if (variant != 2) {
            send_disc();
            rc |= nxdn_expect(g_tune_cc_count == 1, test_case, result_name, "DISC returned to the control channel");
            rc |= nxdn_expect(g_opts.trunk_is_tuned == 0, test_case, result_name, "DISC untuned the receiver");
        }
    }
    return rc;
}

/* A duplicate past the hangtime for an allowed, mapped call is followed, and the route is recorded. */
static int
nxdn_run_duplicate_after_hangtime_follows_case(void) {
    static const char* const name = "type-c-duplicate-after-hangtime";
    type_c_fixture();
    g_opts.trunk_is_tuned = 1;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = type_c_freq(19U);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    send_assignment(0x05U, 1100U, 16U);
    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 1 && g_last_tune_freq == type_c_freq(16U), name, "dup", "duplicate followed");
    rc |= nxdn_expect(g_state.nxdn_follow.chan == 16U && g_state.nxdn_follow.freq_hz == type_c_freq(16U), name, "dup",
                      "route recorded");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1100U, name, "dup",
                      "held call recorded");
    return rc;
}

/* While the followed call is live, a preempting candidate that outranks it takes the receiver once the call has been
 * held for the dwell; a candidate without the flag never does, and does not stand in for the held call. The takeover
 * starts a cooldown that holds back the next candidate. */
static int
nxdn_run_type_c_preemption_case(void) {
    static const char* const name = "type-c-preemption";
    type_c_fixture();
    policy_row(1100U, 10, 0);
    policy_row(1400U, 90, 0);
    policy_row(1200U, 60, 1);
    policy_row(1300U, 80, 1);
    int rc = 0;
    at_seconds(2000.0);
    send_assignment(0x04U, 1100U, 16U);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_follow.chan == 16U, name, "follow", "first call followed");

    at_seconds(2000.5);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 1, name, "dwell", "preemption waits for the dwell");

    at_seconds(2000.7);
    voice_live();
    send_assignment(0x05U, 1400U, 19U);
    rc |= nxdn_expect(g_tune_count == 1, name, "no-preempt", "a call without preempt never takes over");

    at_seconds(2000.8);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name, "preempt",
                      "outranking preempting call taken against the held call, not the refused one");
    rc |= nxdn_expect(g_state.nxdn_follow.chan == 17U && g_state.nxdn_call.target == 1200U, name, "preempt",
                      "route and held call moved");

    at_seconds(2001.6);
    voice_live();
    send_assignment(0x05U, 1300U, 18U);
    rc |= nxdn_expect(g_tune_count == 2, name, "cooldown", "the takeover's cooldown holds back the next one");

    at_seconds(2001.9);
    voice_live();
    send_assignment(0x05U, 1300U, 18U);
    rc |= nxdn_expect(g_tune_count == 3 && g_last_tune_freq == type_c_freq(18U), name, "after-cooldown",
                      "taken once the cooldown ran out");
    return rc;
}

/* Hold holds a private call by either party, as the talkgroup policy does: while the receiver follows a live call of
 * another group, a private assignment from the held radio takes it as one to the held radio does. A group call the held
 * radio talks on is not the hold's. */
static int
nxdn_run_type_c_hold_private_either_party_case(void) {
    static const char* const name = "type-c-hold-private-either-party";
    int rc = 0;
    for (int caller = 0; caller < 4; caller++) {
        type_c_fixture();
        at_seconds(6000.0 + (100.0 * caller));
        send_assignment(0x04U, 1100U, 16U);
        rc |= nxdn_expect(g_tune_count == 1, name, "follow", "first call followed");
        at_seconds(6000.5 + (100.0 * caller));
        voice_live();
        g_state.tg_hold = 1001U;
        if (caller >= 2) {
            /* caller 3: the held radio has a row and the group none. The Hold still goes by the call's parties, as the
               audio gate judges the call: a takeover there would land on a call the gate mutes. */
            if (caller == 3) {
                policy_row(1001U, 0, 0);
            }
            send_call_assignment(0x04U, 1U, 1001U, 1200U, 17U);
            rc |= nxdn_expect(g_tune_count == 1, name, caller == 3 ? "group-talker-source-row" : "group-talker",
                              "a group call the held radio talks on is refused");
        } else {
            send_call_assignment(0x04U, 4U, caller ? 1001U : 2002U, caller ? 2002U : 1001U, 17U);
            rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name,
                              caller ? "caller" : "callee", "the held radio's private call takes the receiver");
        }
        g_state.tg_hold = 0U;
    }
    return rc;
}

/* The row of mode @p mode for IDs @p first to @p last, ranking calls at @p priority with preemption. */
static void
policy_row_of_mode(uint32_t first, uint32_t last, const char* mode, int priority) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(first, mode, "test", DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return;
    }
    row.priority = priority;
    row.preempt = 1U;
    if (last != first) {
        row.id_end = last;
        row.kind = DSD_TG_POLICY_ROW_RANGE;
        (void)dsd_tg_policy_add_range_entry(&g_state, &row);
        return;
    }
    (void)dsd_tg_policy_upsert_exact(&g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
}

/* A listed radio's group call to a talkgroup with no row, on the control channel or past a followed call's hangtime
 * (issue #1008): a Hold on the radio, or the allow list, refuses it, voice or data, and leaves the key in use alone.
 * The radio's private calls are still followed under both. */
static int
nxdn_run_type_c_listed_radio_admits_no_group_case(void) {
    static const char* const name = "type-c-listed-radio-admits-no-group";

    static const struct {
        const char* name;
        uint8_t message_type;
        int tuned;
    } calls[] = {{"voice", 0x04U, 0}, {"data", 0x0DU, 0}, {"duplicate-past-hangtime", 0x05U, 1}};

    int rc = 0;
    for (int allow_list = 0; allow_list < 2; allow_list++) {
        for (size_t c = 0; c < sizeof(calls) / sizeof(calls[0]); c++) {
            type_c_fixture();
            policy_row(1001U, 0, 0);
            g_opts.trunk_use_allow_list = allow_list;
            g_state.tg_hold = allow_list ? 0U : 1001U;
            g_state.R = 1234U;
            g_state.nxdn_payload_mi = 77U;
            g_state.rkey_array[2002] = 5678U; /* the key a follow of 2002 loads */
            g_state.rkey_array_loaded[2002] = 1U;
            if (calls[c].tuned) {
                g_opts.trunk_is_tuned = 1;
                g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = type_c_freq(19U);
            }
            send_call_assignment(calls[c].message_type, 1U, 1001U, 2002U, 17U);
            rc |= nxdn_expect(g_tune_count == 0, name, calls[c].name,
                              allow_list ? "refused by the allow list" : "refused by the Hold");
            rc |= nxdn_expect(g_opts.trunk_is_tuned == calls[c].tuned, name, calls[c].name, "the receiver stays put");
            rc |= nxdn_expect(g_state.R == 1234U && g_state.nxdn_payload_mi == 77U, name, calls[c].name,
                              "the key in use is left alone");
            if (calls[c].message_type != 0x0DU) {
                send_call_assignment(calls[c].message_type, 4U, 1001U, 2002U, 17U);
                rc |= nxdn_expect(g_tune_count == 1 && g_last_tune_freq == type_c_freq(17U), name, calls[c].name,
                                  "the radio's private call is followed");
                rc |= nxdn_expect(g_state.R == 5678U, name, calls[c].name, "and loads its key");
            }
        }
    }
    g_state.tg_hold = 0U;
    return rc;
}

/* A radio's own row ranks its group calls to talkgroups with no row, on both sides of a preemption; a range that
 * covers its number, or a B row, ranks nothing (issue #1008). */
static int
nxdn_run_type_c_radio_row_ranks_case(void) {
    static const char* const name = "type-c-radio-row-ranks";

    static const struct {
        const char* name;
        uint32_t first;
        uint32_t last;
        const char* mode;
        int ranks;
    } rows[] = {{"radio", 1001U, 1001U, "A", 1}, {"range", 1000U, 1999U, "A", 0}, {"blocked", 1001U, 1001U, "B", 0}};

    int rc = 0;
    double t0 = 7000.0;
    for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        /* The held call is the radio's: its row comes after the follow, which a B row would refuse. */
        type_c_fixture();
        policy_row(1200U, 60, 1);
        at_seconds(t0);
        send_call_assignment(0x04U, 1U, 1001U, 2002U, 16U);
        rc |= nxdn_expect(g_tune_count == 1, name, rows[r].name, "the radio's call is followed");
        policy_row_of_mode(rows[r].first, rows[r].last, rows[r].mode, 100);
        at_seconds(t0 + 1.0);
        voice_live();
        send_assignment(0x05U, 1200U, 17U);
        rc |= nxdn_expect(g_tune_count == (rows[r].ranks ? 1 : 2), name, rows[r].name,
                          rows[r].ranks ? "its rank protects the held call" : "nothing protects the held call");

        /* The candidate is the radio's. */
        type_c_fixture();
        policy_row(1100U, 10, 0);
        policy_row_of_mode(rows[r].first, rows[r].last, rows[r].mode, 100);
        at_seconds(t0 + 100.0);
        send_assignment(0x04U, 1100U, 16U);
        at_seconds(t0 + 101.0);
        voice_live();
        send_call_assignment(0x05U, 1U, 1001U, 2002U, 17U);
        rc |= nxdn_expect(g_tune_count == (rows[r].ranks ? 2 : 1), name, rows[r].name,
                          rows[r].ranks ? "its rank takes the receiver" : "nothing ranks the candidate");
        t0 += 200.0;
    }
    return rc;
}

/* The followed call is judged by the same rule: a receiver on a private call of the held radio (its caller) stays there
 * when another call of that radio is assigned, as it does on a call to the held radio. */
static int
nxdn_run_type_c_hold_keeps_held_private_call_case(void) {
    static const char* const name = "type-c-hold-keeps-held-private-call";
    int rc = 0;
    for (int caller = 0; caller < 2; caller++) {
        type_c_fixture();
        at_seconds(6500.0 + (100.0 * caller));
        send_call_assignment(0x04U, 4U, caller ? 1001U : 2002U, caller ? 2002U : 1001U, 16U);
        rc |= nxdn_expect(g_tune_count == 1, name, "follow", "private call followed");
        at_seconds(6500.5 + (100.0 * caller));
        voice_live();
        g_state.tg_hold = 1001U;
        send_call_assignment(0x04U, 4U, 3003U, 1001U, 17U);
        rc |= nxdn_expect(g_tune_count == 1, name, caller ? "caller" : "callee",
                          "the receiver stays on the held radio's call");
        g_state.tg_hold = 0U;
    }
    return rc;
}

/* The engine took the receiver back to the control channel by itself (the hangtime return): the ledger still holds
 * the call left. Following a preempting call from the control channel is no takeover, so it starts no cooldown that
 * would hold back an outranking call once the new one was held for the dwell. */
static int
nxdn_run_follow_from_control_channel_is_no_takeover_case(void) {
    static const char* const name = "type-c-follow-is-no-takeover";
    type_c_fixture();
    policy_row(1100U, 10, 0);
    policy_row(1200U, 60, 1);
    policy_row(1300U, 80, 1);
    int rc = 0;
    at_seconds(5000.0);
    send_assignment(0x04U, 1100U, 16U);
    g_opts.trunk_is_tuned = 0; /* the engine's hangtime return */
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;
    at_seconds(5005.0);
    send_assignment(0x04U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name, "follow",
                      "call followed from the control channel");
    at_seconds(5005.8);
    voice_live();
    send_assignment(0x05U, 1300U, 18U);
    rc |= nxdn_expect(g_tune_count == 3 && g_last_tune_freq == type_c_freq(18U), name, "preempt",
                      "outranking call taken with no cooldown from the follow");
    return rc;
}

/* A duplicate assignment past the hangtime that names another call on the carrier already tuned is that new call, not
 * a repeat: it becomes the held call, so preemption compares a candidate against it. */
static int
nxdn_run_same_carrier_new_call_case(void) {
    static const char* const test_case = "type-c-same-carrier-new-call";
    type_c_fixture();
    policy_row(1100U, 10, 0);
    policy_row(1500U, 100, 0);
    policy_row(1200U, 50, 1);
    int rc = 0;
    at_seconds(6000.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(6004.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4; /* past the 1 s hangtime */
    send_assignment(0x05U, 1500U, 16U);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1500U, test_case, "new-call",
                      "the new call on the carrier is the held call");
    const int tunes = g_tune_count;
    at_seconds(6005.0);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == tunes, test_case, "outranked", "a candidate below the new call is refused");
    return rc;
}

/* The held call is the one heard: a new call on the followed carrier replaces the followed grant's, its follow time
 * starting then, so preemption compares a candidate against it. */
static int
nxdn_run_held_call_reconciled_case(void) {
    static const char* const name = "type-c-held-call-reconciled";
    int rc = 0;

    /* Followed 1100 (p10), then a call of 1500 (p100) on the same carrier: a p50 preempting call is refused. */
    type_c_fixture();
    policy_row(1100U, 10, 0);
    policy_row(1500U, 100, 0);
    policy_row(1200U, 50, 1);
    at_seconds(3000.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(3000.2);
    voice_live();
    send_vcall(2200U, 1500U);
    rc |= nxdn_expect(g_state.nxdn_call.target == 1500U, name, "outranked", "the heard call is the held call");
    at_seconds(3001.5);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 1, name, "outranked", "a candidate below the heard call is refused");

    /* Followed 1100 (p10), then a call of 1600 (p20): the dwell runs from the new call. */
    type_c_fixture();
    policy_row(1100U, 10, 0);
    policy_row(1600U, 20, 0);
    policy_row(1200U, 50, 1);
    at_seconds(3100.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(3100.2);
    voice_live();
    send_vcall(2200U, 1600U);
    at_seconds(3100.8);
    voice_live();
    send_vcall(2200U, 1600U); /* the same call goes on: its follow time stays */
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 1, name, "dwell", "dwell runs from the heard call, not the grant");
    at_seconds(3101.0);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name, "dwell",
                      "taken once the heard call was held for the dwell");
    return rc;
}

/* A refused duplicate overwrites the last grant's channel, not the followed route: a new call heard on the followed
 * carrier names the followed channel. */
static int
nxdn_run_vcall_names_followed_route_case(void) {
    static const char* const name = "type-c-vcall-route";
    type_c_fixture();
    send_assignment(0x04U, 1100U, 16U);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    send_vcall(2300U, 1300U);
    dsd_call_snapshot call;
    int rc = 0;
    rc |= nxdn_expect(g_tune_count == 1, name, "refused", "duplicate refused");
    rc |= nxdn_expect(g_state.nxdn_grant_chan == 17U, name, "refused", "last grant names the refused channel");
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.ota_target_id == 1300U, name, "vcall",
                      "new call published");
    rc |= nxdn_expect(call.channel == 16U && call.frequency_hz == type_c_freq(16U), name, "vcall",
                      "new call names the followed channel");
    return rc;
}

/* A Type-D busy message for another repeater while voice is live takes the receiver for the held talkgroup or an
 * outranking preempting call; one for the receiver's own repeater, or for an unplaceable one, never does. */
static int
nxdn_run_type_d_takeover_case(void) {
    static const char* const name = "type-d-takeover";
    const nxdn_case first = {
        "type-d", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6U, 3U, 1400U, 938012500L,
    };
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&first);
    g_state.trunk_chan_map[7] = 938512500L;
    g_state.trunk_chan_map[8] = 939012500L;
    nxdn_install_hooks();
    policy_row(1400U, 10, 0);
    policy_row(1500U, 60, 1);
    policy_row(1700U, 90, 1);
    int rc = 0;

    at_seconds(4000.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&first);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_follow.repeater == 6U, name, "follow", "first call followed");

    nxdn_case other = first;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(4000.5);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 1, name, "dwell", "preemption waits for the dwell");
    at_seconds(4000.8);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L && g_state.nxdn_follow.repeater == 7U, name,
                      "preempt", "outranking call on another repeater taken");

    /* The receiver's own repeater: whatever it names, the receiver stays. */
    nxdn_case own = first;
    own.scch_rep1 = 7U;
    own.scch_id = 1700U;
    at_seconds(4002.0);
    voice_live();
    nxdn_run_case_decode(&own);
    rc |= nxdn_expect(g_tune_count == 2, name, "own-repeater", "own repeater's message never moves the receiver");

    /* An unmapped repeater cannot be placed. */
    nxdn_case unknown = first;
    unknown.scch_rep1 = 9U;
    unknown.scch_id = 1700U;
    at_seconds(4003.5);
    voice_live();
    nxdn_run_case_decode(&unknown);
    rc |= nxdn_expect(g_tune_count == 2, name, "unknown-repeater", "unplaceable repeater never moves the receiver");

    /* The held talkgroup on another repeater takes over a call that is not of it. */
    g_state.tg_hold = 1800U;
    nxdn_case hold = first;
    hold.scch_rep1 = 8U;
    hold.scch_id = 1800U;
    at_seconds(4003.6);
    voice_live();
    nxdn_run_case_decode(&hold);
    rc |= nxdn_expect(g_tune_count == 3 && g_last_tune_freq == 939012500L, name, "hold", "held talkgroup taken");
    g_state.tg_hold = 0U;
    return rc;
}

/* A Type-D busy message repeated past the voice window for the call the receiver still holds re-follows that call: its
 * dwell keeps running from the first follow, so an outranking preempting call is taken once voice resumes. */
static int
nxdn_run_type_d_refollow_keeps_dwell_case(void) {
    static const char* const name = "type-d-refollow-keeps-dwell";
    const nxdn_case held = {
        "type-d", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6U, 3U, 1400U, 938012500L,
    };
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&held);
    g_state.trunk_chan_map[7] = 938512500L;
    nxdn_install_hooks();
    policy_row(1400U, 10, 0);
    policy_row(1500U, 100, 1);
    int rc = 0;

    at_seconds(7000.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_follow.repeater == 6U, name, "follow", "first call followed");

    at_seconds(7002.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 2; /* past the 1 s voice window */
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_state.nxdn_follow.repeater == 6U && g_state.nxdn_call.target == 1400U, name, "refollow",
                      "the held call re-followed");

    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(7002.1);
    voice_live();
    const int tunes = g_tune_count;
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == tunes + 1 && g_last_tune_freq == 938512500L && g_state.nxdn_follow.repeater == 7U,
                      name, "preempt", "dwell runs from the first follow, not the repeat");
    return rc;
}

/* A Type-D private call followed from a busy message, whose late-entry audio opened an anonymous generic voice call:
 * a repeat of the busy message names that call's target, and the held call keeps the message's private classification
 * (its G/U bit), never group policy (here a priority-100 group range over the private ID), nor a restarted dwell. */
static int
nxdn_run_type_d_private_reconcile_case(void) {
    static const char* const name = "type-d-private-reconcile";
    const nxdn_case held = {
        "type-d", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 1, 6U, 3U, 1400U, 938012500L,
    };
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&held);
    g_state.trunk_chan_map[7] = 938512500L;
    nxdn_install_hooks();
    dsd_tg_policy_entry range;
    if (dsd_tg_policy_make_exact_entry(1400U, "A", "range", DSD_TG_POLICY_SOURCE_IMPORTED, &range) == 0) {
        range.id_end = 1499U;
        range.kind = DSD_TG_POLICY_ROW_RANGE;
        range.priority = 100;
        (void)dsd_tg_policy_add_range_entry(&g_state, &range);
    }
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(8000.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.private_call == 1U, name,
                      "follow", "private call followed");

    at_seconds(8000.3);
    voice_live();
    const dsd_call_observation late_entry = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    (void)dsd_call_state_observe(&g_state, &late_entry, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);

    at_seconds(8000.4);
    voice_live();
    nxdn_run_case_decode(&held);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.policy_target_id == 1400U, name, "repeat",
                      "the repeat named the anonymous call");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U
                          && g_state.nxdn_call.private_call == 1U,
                      name, "repeat", "the held call stays private");

    nxdn_case other = held;
    other.scch_gu = 0U;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(8001.2);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "preempt",
                      "a p50 preempt outranks the private call (no group priority, dwell from the follow)");
    return rc;
}

/* A Type-D fixture on repeater 6 with repeater 7 mapped too, untuned on the control channel. */
static nxdn_case
type_d_fixture(uint8_t gu, uint16_t id) {
    const nxdn_case base = {
        "type-d", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, gu, 6U, 3U, id, 938012500L,
    };
    g_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    nxdn_setup_fixture(&base);
    g_state.trunk_chan_map[7] = 938512500L;
    nxdn_install_hooks();
    return base;
}

/* An anonymous call (late entry, before any message names it) opens on the receiver's channel. */
static void
late_entry_call(void) {
    const dsd_call_observation late_entry = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    (void)dsd_call_state_observe(&g_state, &late_entry, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);
}

/* Voice decoded on the receiver's channel, as the vocoder marks it (mark_vocoder_call_media()): it continues the active
 * canonical call, and opens an anonymous one only when none is active. */
static void
vocoder_media(void) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        late_entry_call();
        return;
    }
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);
}

/* What a takeover did to the displaced call A (epoch @p a_epoch, target @p a_target): it ended there, explicitly and
 * synchronized (@p syncs_before: slot 0's event syncs before the takeover), so the preempting call's voice on the new
 * carrier opens an epoch of its own, which the held call binds to, instead of continuing A under A's identity. */
static int
expect_left_call_ended(const char* name, uint64_t a_epoch, uint32_t a_target, unsigned int syncs_before) {
    dsd_call_snapshot call;
    int rc = 0;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.epoch == a_epoch
                          && call.phase == DSD_CALL_PHASE_ENDED && call.end_reason == (uint8_t)DSD_CALL_END_EXPLICIT,
                      name, "left", "the displaced call ended explicitly at the carrier boundary");
    rc |= nxdn_expect(dsd_call_state_stub_event_sync_count(0U) == syncs_before + 1U, name, "left",
                      "the displaced call's end was synchronized");
    vocoder_media();
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && call.epoch != a_epoch && call.ota_target_id != a_target,
                      name, "new-carrier", "voice on the new carrier opened its own call, not the displaced one");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.call_floor == a_epoch
                          && g_state.nxdn_call.call_epoch == 0U,
                      name, "new-carrier", "the held call awaits the first call after the displaced one");
    return rc;
}

/* A Type-C preemption leaves the carrier: the displaced call ends there, so the preempting call's voice (before its
 * VCALL) never continues it, and the held call binds to the preempting call's own epoch. */
static int
nxdn_run_type_c_takeover_ends_left_call_case(void) {
    static const char* const name = "type-c-takeover-ends-left-call";
    type_c_fixture();
    policy_row(1100U, 10, 0);
    policy_row(1200U, 60, 1);
    int rc = 0;
    at_seconds(9500.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(9500.2);
    voice_live();
    send_vcall(2100U, 1100U);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && call.ota_target_id == 1100U,
                      name, "held", "the followed call is on the air");
    const uint64_t a_epoch = call.epoch;
    const unsigned int syncs = dsd_call_state_stub_event_sync_count(0U);
    at_seconds(9500.9);
    voice_live();
    hold_cipher_session(2U);
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name, "preempt", "preempted");
    rc |= expect_left_call_ended(name, a_epoch, 1100U, syncs);
    rc |= expect_cipher_session(name, "preempt", 0);
    rc |= nxdn_expect(g_state.nxdn_cipher_type == 0 && g_state.nxdn_cipher_class == 0U, name, "preempt",
                      "the left call's cipher is not the next call's");
    at_seconds(9501.0);
    voice_live();
    send_vcall(2200U, 1200U);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && g_state.nxdn_call.target == 1200U
                          && g_state.nxdn_call.call_epoch == dsd_call_snapshot_transmission(&call),
                      name, "vcall", "the held call is bound to the preempting call");
    return rc;
}

/* A Type-D busy message repeated for the call the receiver still holds is an in-place repeat: the call on the air
 * keeps its epoch. A preemption to another repeater leaves the carrier: the displaced call ends there. */
static int
nxdn_run_type_d_takeover_ends_left_call_case(void) {
    static const char* const name = "type-d-takeover-ends-left-call";
    const nxdn_case held = type_d_fixture(0U, 1400U);
    policy_row(1400U, 10, 0);
    policy_row(1500U, 60, 1);
    int rc = 0;
    at_seconds(9600.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    at_seconds(9600.2);
    voice_live();
    send_vcall(2200U, 1400U);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE, name, "held",
                      "the followed call is on the air");
    const uint64_t a_epoch = call.epoch;
    const unsigned int syncs = dsd_call_state_stub_event_sync_count(0U);

    at_seconds(9602.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 2; /* past the 1 s voice window */
    hold_cipher_session(3U);
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_tune_count == 2 && dsd_call_state_get(&g_state, 0U, &call) == 1
                          && call.phase == DSD_CALL_PHASE_ACTIVE && call.epoch == a_epoch
                          && dsd_call_state_stub_event_sync_count(0U) == syncs,
                      name, "repeat", "an in-place repeat keeps the call on the air");
    rc |= expect_cipher_session(name, "repeat", 1);

    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9602.1);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 3 && g_last_tune_freq == 938512500L, name, "preempt", "preempted");
    rc |= expect_left_call_ended(name, a_epoch, 1400U, syncs);
    rc |= expect_cipher_session(name, "preempt", 0);
    return rc;
}

/* The engine's hangtime return ended the followed call and untuned the receiver, leaving the held call's record behind.
 * Following the same talkgroup on the same channel again is a new follow: its dwell runs from now, never from the
 * follow of the call that ended, so a preempting call heard right after it is refused. */
static int
nxdn_run_refollow_after_hangtime_return_case(void) {
    static const char* const name = "type-c-refollow-after-hangtime-return";
    type_c_fixture();
    policy_row(1100U, 10, 0);
    policy_row(1200U, 60, 1);
    int rc = 0;
    at_seconds(9700.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(9700.2);
    voice_live();
    send_vcall(2100U, 1100U);
    at_seconds(9705.0); /* the engine's hangtime return */
    (void)dsd_call_state_end_ex(&g_state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT);
    g_opts.trunk_is_tuned = 0;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;
    at_seconds(9710.0);
    send_assignment(0x04U, 1100U, 16U);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(16U), name, "follow", "followed again");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.follow_m > 9709.0, name, "follow",
                      "the follow time is the new follow's");
    at_seconds(9710.1);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 2, name, "dwell", "a preempting call waits for the new follow's dwell");
    at_seconds(9710.8);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 3 && g_last_tune_freq == type_c_freq(17U), name, "preempt",
                      "taken once the new follow was held for the dwell");
    return rc;
}

#ifdef NXDN_MATRIX_REAL_CALL_STATE
/* A checked transmission release (TX_REL) of the followed call. */
static void
send_tx_release(uint16_t source, uint16_t target) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x08U);
    write_bits_u32(bits, 16U, 1U, 3U);
    write_bits_u32(bits, 24U, source, 16U);
    write_bits_u32(bits, 40U, target, 16U);
    NXDN_Elements_Content_decode(&g_opts, &g_state, bits, sizeof(bits));
}

/* The followed call's transmission ends with TX_REL long after its identity was last read, and the reply follows within
 * the hangtime of the release: the reply is the conversation's gap, measured from the release (the ended call's own
 * end), not from the last read. Its VCALL names the same call, which keeps its follow time, so a preempting call right
 * after the reply is judged against the dwell from the first follow. Needs the real call state: the release's end time
 * is the call state's own stamp. */
static int
nxdn_run_release_reply_keeps_dwell_case(void) {
    static const char* const name = "type-c-release-reply-keeps-dwell";
    type_c_fixture();
    g_opts.trunk_hangtime = 2.0f;
    policy_row(1100U, 10, 0);
    policy_row(1200U, 100, 1);
    int rc = 0;
    at_seconds(1000.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(1000.2);
    voice_live();
    send_vcall(2100U, 1100U);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1100U, name, "held",
                      "the followed call is held");
    at_seconds(1004.0);
    voice_live();
    send_tx_release(2100U, 1100U);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ENDED, name,
                      "release", "the transmission ended");
    rc |= nxdn_expect(fabs(g_state.nxdn_call.call_seen_m - call.ended_m) < 1e-6, name, "release",
                      "the held call is bound to the ended transmission's end");
    at_seconds(1004.2);
    voice_live();
    send_vcall(2200U, 1100U);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1100U
                          && g_state.nxdn_call.follow_m < 1001.0,
                      name, "reply", "the reply within the hangtime keeps the conversation's follow time");
    at_seconds(1004.3);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name, "preempt",
                      "a priority-100 preempting call is taken (dwell from the first follow)");
    return rc;
}

/* As the release case, but the followed call's transmission ends by a sync loss (no TX_REL), as the engine's no-carrier
 * pass ends it and tells NXDN (nxdn_held_call_note_call_end()): the reply, past the reacquire gap (a new transmission)
 * and within the hangtime of the end, is the conversation's gap measured from the end, not from the last read. */
static int
nxdn_run_sync_loss_reply_keeps_dwell_case(void) {
    static const char* const name = "type-c-sync-loss-reply-keeps-dwell";
    type_c_fixture();
    g_opts.trunk_hangtime = 2.0f;
    policy_row(1100U, 10, 0);
    policy_row(1200U, 100, 1);
    int rc = 0;
    at_seconds(1100.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(1100.2);
    voice_live();
    send_vcall(2100U, 1100U);
    at_seconds(1104.0);
    voice_live();
    (void)dsd_call_state_end_ex(&g_state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS); /* the engine's no-carrier pass */
    nxdn_held_call_note_call_end(&g_opts, &g_state);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ENDED
                          && fabs(g_state.nxdn_call.call_seen_m - call.ended_m) < 1e-6,
                      name, "sync-loss", "the held call is bound to the faded transmission's end");
    at_seconds(1104.6);
    voice_live();
    send_vcall(2200U, 1100U);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.follow_m < 1101.0,
                      name, "reply", "the reply within the hangtime keeps the conversation's follow time");
    at_seconds(1104.7);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name, "preempt",
                      "a priority-100 preempting call is taken (dwell from the first follow)");
    return rc;
}

/* The followed call ends with TX_REL and its held call lapses past the hangtime while the receiver is still on the
 * carrier: a duplicate assignment there for the next talkgroup is a new call, not a repeat of one no longer known. It
 * is followed in place and becomes the held call, so once voice resumes (before any VCALL names it) an outranking
 * preempting call is judged against it and taken after the dwell. */
static int
nxdn_run_lapsed_call_same_carrier_duplicate_case(void) {
    static const char* const name = "type-c-lapsed-call-same-carrier-duplicate";
    type_c_fixture();
    g_opts.trunk_hangtime = 2.0f;
    policy_row(1100U, 10, 0);
    policy_row(1500U, 10, 0);
    policy_row(1200U, 100, 1);
    int rc = 0;
    at_seconds(1200.0);
    send_assignment(0x04U, 1100U, 16U);
    at_seconds(1200.2);
    voice_live();
    send_vcall(2100U, 1100U);
    at_seconds(1201.0);
    voice_live();
    send_tx_release(2100U, 1100U);
    at_seconds(1204.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4; /* past the 2 s hangtime */
    send_assignment(0x05U, 1500U, 16U);
    rc |= nxdn_expect(g_opts.trunk_is_tuned == 1 && g_state.trunk_vc_freq[0] == type_c_freq(16U), name, "new-call",
                      "the receiver stays on the carrier");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1500U, name, "new-call",
                      "the new call is the held call");
    at_seconds(1204.2);
    voice_live();
    vocoder_media();
    at_seconds(1205.0);
    voice_live();
    const int tunes = g_tune_count;
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == tunes + 1 && g_last_tune_freq == type_c_freq(17U), name, "preempt",
                      "a priority-100 preempting call is taken from the new held call");
    return rc;
}

/* A confirmed DCR call opens on the receiver's channel, as a checked Call segment observes it
 * (nxdn_update_sacch2_identity_state()): identity-less voice named "JPN DCR", no numeric party (issue #903). */
static void
dcr_call(void) {
    dsd_call_observation dcr = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    DSD_SNPRINTF(dcr.target_text, sizeof(dcr.target_text), "%s", DSD_CALL_NXDN_DCR_TARGET_TEXT);
    (void)dsd_call_state_observe(&g_state, &dcr, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);
}

/* The held call for talkgroup 1400 awaits its call after the DCR call (epoch @p dcr_epoch) on the air when it was
 * followed: a VCALL naming 1400 begins the announced call's own transmission, the call the held call binds to. */
static int
expect_awaited_call_binds(const char* name, uint64_t dcr_epoch) {
    at_seconds(9802.0);
    voice_live();
    send_vcall(2200U, 1400U);
    dsd_call_snapshot call;
    int rc = nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                             && call.epoch != dcr_epoch && call.policy_target_id == 1400U,
                         name, "awaited", "the announced call's own transmission begins");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.gap == 0U && g_state.nxdn_call.target == 1400U
                          && g_state.nxdn_call.call_epoch == dsd_call_snapshot_transmission(&call),
                      name, "awaited", "the held call binds to it, the call it awaited");
    return rc;
}

/* What is on the air when the in-place follow of talkgroup 1400 arrives. */
typedef enum {
    NXDN_ON_AIR_NAMED = 0, /* a call a VCALL named 1400 */
    NXDN_ON_AIR_ANONYMOUS, /* a late-entry call nothing has named yet */
    NXDN_ON_AIR_OTHER,     /* a call a VCALL named another talkgroup, 1600 */
    NXDN_ON_AIR_DCR,       /* a DCR call ("JPN DCR"), which names no numeric party */
} nxdn_on_air_kind;

/* The receiver sits on a carrier (no grant tune) decoding a call (@p on_air), and follows an announcement of talkgroup
 * 1400 there (@p type_c 0: a Type-D busy message past the voice window; 1: a Type-C assignment while untuned). The
 * follow is in place, so the held call binds to the call on the air when that is the announced call or one no message
 * has named, instead of awaiting a later one: the call's TX_REL ends it, and the next, anonymous transmission (past the
 * hangtime, or within it when @p within) inherits neither its identity nor its priority, so an outranking preempting
 * call on another channel never takes the receiver from it. A call on the air another message named is not the
 * announced one, nor is a DCR call (issue #903): the held call awaits the next call, and the announced call's own
 * transmission, when it begins, is the one it binds to. */
static int
nxdn_run_in_place_follow_binds_call_variant(int type_c, nxdn_on_air_kind on_air, int within) {
    static const char* const on_air_names[] = {"named", "anonymous", "other", "dcr"};
    char name[96];
    DSD_SNPRINTF(name, sizeof name, "%s-in-place-follow-%s-%s", type_c ? "type-c" : "type-d", on_air_names[on_air],
                 within ? "within-hangtime" : "past-hangtime");
    const nxdn_case type_d = type_d_fixture(0U, 1400U);
    if (type_c) {
        type_c_fixture();
    }
    const long here = type_c ? type_c_freq(16U) : type_d.expected_freq;
    g_opts.trunk_hangtime = 2.0f;
    g_opts.use_rigctl = 1;
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_rigctl_freq = here; /* the receiver sits on the carrier */
    policy_row(1400U, 10, 0);
    policy_row(1500U, 100, 1);
    int rc = 0;

    at_seconds(9800.0);
    voice_live();
    if (on_air == NXDN_ON_AIR_ANONYMOUS) {
        late_entry_call();
    } else if (on_air == NXDN_ON_AIR_DCR) {
        dcr_call();
    } else {
        send_vcall(2200U, on_air == NXDN_ON_AIR_OTHER ? 1600U : 1400U);
    }
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE, name,
                      "on-air", "a call is on the air");
    const uint64_t a_epoch = call.epoch;

    at_seconds(9801.5);
    g_state.last_vc_sync_time = dsd_decode_time() - 2; /* past the 1 s voice window */
    if (type_c) {
        send_assignment(0x04U, 1400U, 16U);
    } else {
        nxdn_run_case_decode(&type_d);
    }
    rc |= nxdn_expect(g_tune_count == 1 && g_last_tune_freq == here, name, "follow", "followed in place");
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && call.epoch == a_epoch,
                      name, "follow", "the call on the air stays");
    if (on_air == NXDN_ON_AIR_OTHER || on_air == NXDN_ON_AIR_DCR) {
        rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U
                              && g_state.nxdn_call.call_epoch == 0U && g_state.nxdn_call.call_floor == a_epoch,
                          name, "follow", "a call another message named is not bound: the held call awaits the next");
        if (on_air == NXDN_ON_AIR_DCR) {
            rc |= expect_awaited_call_binds(name, a_epoch);
        }
        return rc;
    }
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U
                          && g_state.nxdn_call.call_epoch == dsd_call_snapshot_transmission(&call),
                      name, "follow", "the held call is bound to the call on the air");

    at_seconds(9802.0);
    voice_live();
    send_tx_release(2200U, 1400U);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ENDED
                          && fabs(g_state.nxdn_call.call_seen_m - call.ended_m) < 1e-6,
                      name, "release", "the release ends the held call's own call");

    at_seconds(within ? 9803.0 : 9805.0); /* within or past the 2 s hangtime */
    voice_live();
    late_entry_call();
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && call.epoch != a_epoch,
                      name, "next", "the next transmission is a call of its own");
    at_seconds(within ? 9803.2 : 9805.2);
    voice_live();
    if (type_c) {
        send_assignment(0x05U, 1500U, 17U);
    } else {
        nxdn_case other = type_d;
        other.scch_rep1 = 7U;
        other.scch_id = 1500U;
        nxdn_run_case_decode(&other);
    }
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 0U, name, "next",
                      "the next anonymous call is not preempted as the released one");
    return rc;
}

static int
nxdn_run_in_place_follow_binds_call_case(void) {
    int rc = 0;
    for (int type_c = 0; type_c < 2; type_c++) {
        for (int within = 0; within < 2; within++) {
            rc |= nxdn_run_in_place_follow_binds_call_variant(type_c, NXDN_ON_AIR_NAMED, within);
            rc |= nxdn_run_in_place_follow_binds_call_variant(type_c, NXDN_ON_AIR_ANONYMOUS, within);
        }
        rc |= nxdn_run_in_place_follow_binds_call_variant(type_c, NXDN_ON_AIR_OTHER, 0);
        rc |= nxdn_run_in_place_follow_binds_call_variant(type_c, NXDN_ON_AIR_DCR, 0);
    }
    return rc;
}

/* The reverse order of the DCR case above (issue #903): an anonymous late-entry call is on the air when talkgroup 1400
 * is followed in place, so the held call binds to it; a checked DCR Call segment then names that same transmission
 * "JPN DCR" (nxdn_update_sacch2_identity_state() continues it). The DCR call is not the announced one: the held call is
 * detached from it and awaits the next call, as when the DCR call was named first, and the announced call's own
 * transmission is the one it binds to. */
static int
nxdn_run_in_place_follow_dcr_after_bind_case(void) {
    const char* const name = "type-c-in-place-follow-anonymous-then-dcr";
    type_c_fixture();
    const long here = type_c_freq(16U);
    g_opts.trunk_hangtime = 2.0f;
    g_opts.use_rigctl = 1;
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_rigctl_freq = here; /* the receiver sits on the carrier */
    policy_row(1400U, 10, 0);
    at_seconds(9800.0);
    voice_live();
    late_entry_call();
    dsd_call_snapshot call;
    int rc = nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE, name,
                         "on-air", "an anonymous call is on the air");
    const uint64_t a_epoch = call.epoch;
    const uint64_t a_tx = dsd_call_snapshot_transmission(&call);
    at_seconds(9801.5);
    g_state.last_vc_sync_time = dsd_decode_time() - 2;
    send_assignment(0x04U, 1400U, 16U);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.call_epoch == a_tx, name, "follow",
                      "the held call is bound to the anonymous call");
    at_seconds(9801.7);
    voice_live();
    dsd_call_observation dcr = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    DSD_SNPRINTF(dcr.target_text, sizeof(dcr.target_text), "%s", DSD_CALL_NXDN_DCR_TARGET_TEXT);
    (void)dsd_call_state_observe(&g_state, &dcr, DSD_CALL_BOUNDARY_CONTINUE);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && dsd_call_snapshot_transmission(&call) == a_tx
                          && dsd_call_is_nxdn_dcr(call.protocol, call.ota_target_id, call.target_text),
                      name, "dcr", "the same transmission is now the DCR call");
    g_state.last_vc_sync_time = dsd_decode_time() - 2;
    send_assignment(0x04U, 1400U, 16U); /* the announcement repeats: the follow holds its call */
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U
                          && g_state.nxdn_call.call_epoch == 0U,
                      name, "dcr", "the held call is detached from the DCR call and awaits the next");
    rc |= expect_awaited_call_binds(name, a_epoch);
    return rc;
}

/* A Type-C VCALL from radio 2200 to the null destination is on the air when an assignment naming group 1400 but no
 * source is followed in place: the held call is bound to that transmission, so its source is the one the VCALL named
 * there (issue #903), and it is judged with radio 2200's row. With @p source_row that row ranks it at priority 100, so
 * a priority-50 preempting call never takes the receiver; without it the unlisted group is taken from (the control). */
static int
nxdn_run_in_place_follow_takes_vcall_source_variant(int source_row) {
    char name[96];
    DSD_SNPRINTF(name, sizeof name, "type-c-in-place-follow-vcall-source-%s", source_row ? "ranked" : "unranked");
    type_c_fixture();
    const long here = type_c_freq(16U);
    g_opts.trunk_hangtime = 2.0f;
    g_opts.use_rigctl = 1;
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_rigctl_freq = here; /* the receiver sits on the carrier */
    if (source_row) {
        policy_row(2200U, 100, 0);
    }
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9900.0);
    voice_live();
    send_vcall(2200U, 0U);
    at_seconds(9901.5);
    g_state.last_vc_sync_time = dsd_decode_time() - 2; /* past the 1 s voice window */
    const nxdn_case assignment = {"", NXDN_MATRIX_TYPE_C, 0x04U, 1U, 0U, 1400U, 16U, 0, 0, 0, 0, 0, 0, 0};
    uint8_t message[128];
    build_vcall_assgn(message, &assignment);
    NXDN_decode_VCALL_ASSGN(&g_opts, &g_state, message);
    dsd_call_snapshot call;
    rc |= nxdn_expect(g_tune_count == 1 && g_last_tune_freq == here, name, "follow", "followed in place");
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && g_state.nxdn_call.valid == 1U
                          && g_state.nxdn_call.target == 1400U
                          && g_state.nxdn_call.call_epoch == dsd_call_snapshot_transmission(&call),
                      name, "follow", "the held call is bound to the call on the air");
    rc |= nxdn_expect(g_state.nxdn_call.source == 2200U, name, "follow", "the held call's source is the VCALL's");

    at_seconds(9903.0);
    voice_live();
    send_assignment(0x05U, 1500U, 17U);
    if (source_row) {
        rc |= nxdn_expect(g_tune_count == 1, name, "preempt", "a priority-50 call never outranks radio 2200's row");
    } else {
        rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == type_c_freq(17U), name, "preempt",
                          "a priority-50 call takes the receiver from the unlisted group");
    }
    return rc;
}

static int
nxdn_run_in_place_follow_takes_vcall_source_case(void) {
    return nxdn_run_in_place_follow_takes_vcall_source_variant(1)
           | nxdn_run_in_place_follow_takes_vcall_source_variant(0);
}

/* A followed call whose voice arrives with no message naming it (no VCALL, no SCCH: nothing reads the held call while
 * it lasts) fades by a sync loss, which the engine's no-carrier pass reports (nxdn_held_call_note_call_end()). The held
 * call was awaiting that call, the first to begin after the follow: the end binds it there, so the next anonymous
 * transmission (within the hangtime when @p within, a gap record of unknown identity; past it, none) inherits neither
 * the followed talkgroup's identity nor its priority, and an outranking preempting call never takes the receiver. */
static int
nxdn_run_unnamed_followed_call_fades_variant(int within) {
    const char* const name =
        within ? "type-c-unnamed-followed-call-fades-within-hangtime" : "type-c-unnamed-followed-call-fades-past";
    type_c_fixture();
    g_opts.trunk_hangtime = 2.0f;
    policy_row(1100U, 10, 0);
    policy_row(1200U, 100, 1);
    int rc = 0;
    at_seconds(9900.0);
    send_assignment(0x04U, 1100U, 16U);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.call_epoch == 0U, name,
                      "follow", "the held call awaits its call");
    at_seconds(9900.2);
    voice_live();
    late_entry_call();
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE, name,
                      "voice", "the followed call's voice opened a call");
    const uint64_t first = dsd_call_snapshot_transmission(&call);

    at_seconds(9900.9);
    voice_live();
    (void)dsd_call_state_end_ex(&g_state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS); /* no-carrier pass */
    nxdn_held_call_note_call_end(&g_opts, &g_state);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ENDED
                          && g_state.nxdn_call.call_epoch == first
                          && fabs(g_state.nxdn_call.call_seen_m - call.ended_m) < 1e-6,
                      name, "fade", "the end binds the held call to the call that faded");

    at_seconds(within ? 9902.5 : 9904.0); /* past the reacquire gap; within or past the 2 s hangtime */
    voice_live();
    late_entry_call();
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && dsd_call_snapshot_transmission(&call) != first,
                      name, "next", "the next transmission is a call of its own");
    at_seconds(within ? 9902.6 : 9904.1);
    voice_live();
    send_assignment(0x05U, 1200U, 17U);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 0U, name, "next",
                      "the next anonymous call is not preempted as the faded one");
    return rc;
}

/* A followed Type-D call a VCALL named fades by a sync loss, and its busy message, repeated past the voice window while
 * the fade may still be reacquired, re-follows the held repeater: the held call keeps its binding to the faded call,
 * which the reacquired voice continues (the same transmission). Once that call is released and the hangtime runs out,
 * the next anonymous call inherits neither 1400's identity, its priority nor its dwell: a p50 preempt on another
 * repeater never takes the receiver from it. */
static int
nxdn_run_type_d_refollow_during_fade_case(void) {
    static const char* const name = "type-d-refollow-during-fade";
    const nxdn_case held = type_d_fixture(0U, 1400U);
    g_opts.trunk_hangtime = 2.0f;
    policy_row(1400U, 10, 0);
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9960.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    at_seconds(9960.2);
    voice_live();
    send_vcall(2200U, 1400U);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && g_state.nxdn_call.call_epoch == dsd_call_snapshot_transmission(&call),
                      name, "named", "the held call is bound to the named call");
    const uint64_t first = dsd_call_snapshot_transmission(&call);

    at_seconds(9961.5);
    (void)dsd_call_state_end_ex(&g_state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS); /* no-carrier pass */
    nxdn_held_call_note_call_end(&g_opts, &g_state);
    at_seconds(9961.8);
    g_state.last_vc_sync_time = dsd_decode_time() - 2; /* past the 1 s voice window */
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_tune_count == 2 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.call_epoch == first, name,
                      "refollow", "the repeat during the fade keeps the binding to the faded call");

    at_seconds(9961.9);
    voice_live();
    vocoder_media();
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && dsd_call_snapshot_transmission(&call) == first && g_state.nxdn_call.call_epoch == first,
                      name, "reacquired", "the reacquired call is the faded transmission, still bound");

    at_seconds(9962.5);
    voice_live();
    send_tx_release(2200U, 1400U);
    at_seconds(9965.0); /* past the 2 s hangtime */
    voice_live();
    late_entry_call();
    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9965.1);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_state.nxdn_call.valid == 0U, name, "next",
                      "the next anonymous call is not preempted as the faded one");
    return rc;
}

/* A Type-D busy message is followed, but no call begins there before the engine takes the receiver back to the control
 * channel (its hangtime return): the held call, still awaiting its call, goes with the route. Back on that repeater
 * later without another grant (parked there, rigctl on an audio input), an anonymous late-entry call is not the
 * abandoned grant's: it is of unknown identity, so a p50 preempt on another repeater never takes the receiver from it
 * as from the p10 grant; it yields only to Hold. */
static int
nxdn_run_type_d_abandoned_grant_case(void) {
    static const char* const name = "type-d-abandoned-grant";
    const nxdn_case held = type_d_fixture(0U, 1400U);
    g_opts.trunk_hangtime = 2.0f;
    policy_row(1400U, 10, 0);
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9980.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.call_epoch == 0U, name,
                      "follow", "the held call awaits its call");

    at_seconds(9984.0); /* the engine's hangtime return: no call began there */
    g_opts.trunk_is_tuned = 0;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;

    at_seconds(9990.0); /* parked on repeater 6 again, no grant */
    g_opts.use_rigctl = 1;
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_rigctl_freq = held.expected_freq;
    voice_live();
    late_entry_call();
    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9990.2);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 0U, name, "anonymous",
                      "the anonymous call is not the abandoned grant's: no preemption");
    g_state.tg_hold = 1500U;
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "hold", "it yields to Hold");
    g_state.tg_hold = 0U;
    return rc;
}

/* A followed Type-D call a VCALL named (with its source) gets INFO3 source updates naming other talkers, 1700 then 1800:
 * each opens another canonical epoch of the same target and class (a source change). The held call follows its call
 * there, its follow time kept and its source left alone, so a p100 preempt on another repeater takes the receiver from
 * the known p10 destination once the dwell from the follow has run, as without the updates. */
static int
nxdn_run_type_d_info3_new_source_keeps_held_call_case(void) {
    static const char* const name = "type-d-info3-new-source";
    const nxdn_case held = type_d_fixture(0U, 1400U);
    policy_row(1400U, 10, 0);
    policy_row(1500U, 100, 1);
    int rc = 0;

    at_seconds(9995.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    at_seconds(9995.2);
    voice_live();
    send_vcall(2200U, 1400U);
    const double follow_m = g_state.nxdn_call.follow_m;
    const uint32_t source = g_state.nxdn_call.source; /* the VCALL's */
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && g_state.nxdn_call.valid == 1U
                          && g_state.nxdn_call.call_epoch == dsd_call_snapshot_transmission(&call),
                      name, "named", "the held call is bound to the named call");

    static const uint16_t k_sources[] = {1700U, 1800U};
    for (size_t i = 0U; i < sizeof(k_sources) / sizeof(k_sources[0]); i++) {
        const uint64_t before = dsd_call_snapshot_transmission(&call);
        uint8_t message[32];
        at_seconds(9995.3 + (0.1 * (double)i));
        voice_live();
        build_scch_identity(message, 1U, 0U, k_sources[i]); /* INFO3: another source */
        NXDN_decode_scch(&g_opts, &g_state, message, 1U);
        rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                              && call.policy_target_id == 1400U && dsd_call_snapshot_transmission(&call) != before,
                          name, "info3", "a new source opens another epoch of the same destination");
        rc |=
            nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U
                            && g_state.nxdn_call.call_epoch == dsd_call_snapshot_transmission(&call)
                            && fabs(g_state.nxdn_call.follow_m - follow_m) < 1e-9 && g_state.nxdn_call.source == source,
                        name, "info3", "the held call follows its call, follow time kept, source left alone");
    }

    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9996.2);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "preempt",
                      "a p100 preempt takes the known p10 destination after the dwell");
    return rc;
}

/* A Type-D busy message is followed, but no call begins there before the engine's hangtime return abandons the route.
 * Parked on that repeater later without a grant, the receiver hears an unrelated call no message names but an INFO3
 * source update. It fades (the engine's no-carrier pass reports the end) and is reacquired: the abandoned grant's
 * awaiting identity binds to none of it, so the call stays of unknown identity and a p50 preempt on another repeater
 * never takes the receiver from it as from the p10 grant. */
static int
nxdn_run_type_d_abandoned_grant_fade_case(void) {
    static const char* const name = "type-d-abandoned-grant-fade";
    const nxdn_case held = type_d_fixture(0U, 1400U);
    g_opts.trunk_hangtime = 2.0f;
    policy_row(1400U, 10, 0);
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9970.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.call_epoch == 0U, name,
                      "follow", "the held call awaits its call");
    at_seconds(9974.0); /* the engine's hangtime return: no call began there */
    g_opts.trunk_is_tuned = 0;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;

    at_seconds(9980.0); /* parked on repeater 6 again, no grant */
    g_opts.use_rigctl = 1;
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_rigctl_freq = held.expected_freq;
    voice_live();
    late_entry_call();
    uint8_t message[32];
    at_seconds(9980.1);
    voice_live();
    build_scch_identity(message, 1U, 0U, 1700U); /* INFO3: a source, no target */
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && call.policy_target_id == 0U && call.ota_source_id == 1700U,
                      name, "unrelated", "an unrelated call with only a source");
    const uint64_t unrelated = dsd_call_snapshot_transmission(&call);

    at_seconds(9980.5);
    (void)dsd_call_state_end_ex(&g_state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS); /* no-carrier pass */
    nxdn_held_call_note_call_end(&g_opts, &g_state);
    rc |= nxdn_expect(g_state.nxdn_call.call_epoch != unrelated, name, "fade",
                      "the abandoned grant's identity is not bound to the unrelated call");
    at_seconds(9980.7);
    voice_live();
    vocoder_media();
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && dsd_call_snapshot_transmission(&call) == unrelated,
                      name, "reacquired", "the unrelated call is reacquired");

    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9980.8);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 0U, name, "preempt",
                      "the unrelated call of unknown identity is not preempted as the abandoned grant");
    return rc;
}

/* A Type-C assignment of call type @p call_type (1 group, 4 private) for @p target on @p channel. */
static void
send_assignment_type(uint8_t message_type, uint8_t call_type, uint16_t target, uint16_t channel) {
    const nxdn_case c = {"", NXDN_MATRIX_TYPE_C, message_type, call_type, 2100U, target, channel, 0, 0, 0, 0, 0, 0, 0};
    uint8_t message[128];
    build_vcall_assgn(message, &c);
    NXDN_decode_VCALL_ASSGN(&g_opts, &g_state, message);
}

/* A Type-C private call to unit 1401 (priority 0) is held; within its hangtime, after the dwell, a duplicate
 * assignment on the same channel names group 1401, which a priority-100 preempting range covers. The same number in
 * the other class is another call: it preempts the private call in place and becomes the held call, so a priority-50
 * announcement later (past the takeover's cooldown) never takes the receiver from the priority-100 group. */
static int
nxdn_run_type_c_group_preempts_same_number_private_case(void) {
    static const char* const name = "type-c-group-preempts-same-number-private";
    type_c_fixture();
    g_opts.trunk_hangtime = 2.0f;
    dsd_tg_policy_entry range;
    if (dsd_tg_policy_make_exact_entry(1400U, "A", "range", DSD_TG_POLICY_SOURCE_IMPORTED, &range) == 0) {
        range.id_end = 1499U;
        range.kind = DSD_TG_POLICY_ROW_RANGE;
        range.priority = 100;
        range.preempt = 1U;
        (void)dsd_tg_policy_add_range_entry(&g_state, &range);
    }
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9000.0);
    send_assignment_type(0x04U, 4U, 1401U, 16U);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1401U
                          && g_state.nxdn_call.private_call == 1U,
                      name, "private", "the private call to 1401 is held");

    at_seconds(9001.0);
    voice_live(); /* within its hangtime */
    send_assignment_type(0x05U, 1U, 1401U, 16U);
    rc |= nxdn_expect(g_tune_count == 2 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1401U
                          && g_state.nxdn_call.private_call == 0U,
                      name, "group", "the p100 group of the same number preempts the p0 private call in place");

    at_seconds(9002.5); /* past the takeover's cooldown */
    voice_live();
    send_assignment_type(0x05U, 1U, 1500U, 17U);
    rc |= nxdn_expect(g_tune_count == 2 && g_state.nxdn_call.target == 1401U, name, "p50",
                      "a p50 announcement never takes the receiver from the p100 group");
    return rc;
}

static int
nxdn_run_unnamed_followed_call_fades_case(void) {
    return nxdn_run_unnamed_followed_call_fades_variant(0) | nxdn_run_unnamed_followed_call_fades_variant(1);
}

/* Type-D admission judges a busy message by its target alone, and a Type-D held call without its source (INFO3 may
 * misname the talker): a private call whose VCALL names the held radio as its source is not the hold's, so a busy
 * message for the held radio on another repeater takes the receiver from it. */
static int
nxdn_run_type_d_hold_ignores_held_call_source_case(void) {
    static const char* const name = "type-d-hold-ignores-held-call-source";
    const nxdn_case held = type_d_fixture(1U, 1400U);
    int rc = 0;
    at_seconds(9600.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    at_seconds(9600.2);
    voice_live();
    send_vcall_of_type(4U, 1700U, 1400U);
    const uint32_t source = g_state.nxdn_call.source;
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 1U && g_state.nxdn_call.private_call == 1U
                          && g_state.nxdn_call.type_d == 1U && source != 0U && source != 1400U,
                      name, "named", "the held private call has its VCALL source");
    g_state.tg_hold = source;
    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = (uint16_t)source;
    at_seconds(9600.4);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "hold",
                      "the held call's source is not the hold's: the held radio's call takes the receiver");
    g_state.tg_hold = 0U;
    return rc;
}

/* A duplicate assignment of the held call heard on a voice channel is that call's assignment: it is published as an
 * assignment, whichever party of a private call the hold names. */
static int
nxdn_run_type_c_held_private_duplicate_case(void) {
    static const char* const name = "type-c-held-private-duplicate";
    int rc = 0;
    for (int caller = 0; caller < 2; caller++) {
        type_c_fixture();
        at_seconds(6800.0 + (100.0 * caller));
        send_assignment(0x04U, 1100U, 16U);
        at_seconds(6800.5 + (100.0 * caller));
        voice_live();
        g_state.tg_hold = caller ? 1001U : 2002U;
        send_call_assignment(0x05U, 4U, 1001U, 2002U, 17U);
        dsd_recent_activity_snapshot snap;
        DSD_MEMSET(&snap, 0, sizeof(snap));
        (void)dsd_recent_activity_copy_snapshot(&g_state, &snap);
        const dsd_call_observation* row = &snap.entries[0].observation;
        rc |= nxdn_expect(row->ota_target_id == 2002U && row->ota_source_id == 1001U, name,
                          caller ? "caller" : "callee", "the held call's duplicate is published as its assignment");
        g_state.tg_hold = 0U;
    }
    return rc;
}

#endif

/* A resident Type-D call heard without a grant tune (the receiver parked on its repeater) ends with its DISC: the next,
 * anonymous call there is not the ended one, so it yields only to Hold, never to a preempting call that merely
 * outranks the ended call. */
static int
nxdn_run_type_d_resident_disc_case(void) {
    static const char* const name = "type-d-resident-disc";
    const nxdn_case base = type_d_fixture(0U, 1400U);
    g_opts.use_rigctl = 1;
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_rigctl_freq = base.expected_freq; /* the receiver sits on repeater 6 */
    policy_row(1400U, 10, 0);
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9000.0);
    voice_live();
    send_vcall(2200U, 1400U);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U, name, "resident",
                      "the resident call is the held call");
    at_seconds(9001.0);
    voice_live();
    send_disc();
    rc |= nxdn_expect(g_opts.trunk_is_tuned == 0 && g_tune_cc_count == 0, name, "disc", "no grant tune to release");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 0U, name, "disc", "the ended call is no longer held");

    at_seconds(9001.5);
    voice_live();
    late_entry_call();
    nxdn_case other = base;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9002.0);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 0, name, "anonymous", "an anonymous call is not preempted as the ended one");
    g_state.tg_hold = 1500U;
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 1 && g_last_tune_freq == 938512500L, name, "hold", "it yields to Hold");
    g_state.tg_hold = 0U;
    return rc;
}

/* A resident Type-D call that ends by sync loss (noCarrier() ends its canonical epoch, no DISC) ends the held call too:
 * the next, anonymous late-entry call on that repeater inherits neither its identity, its priority nor its dwell, so it
 * yields only to Hold, never to a preempting call that merely outranks the ended one. */
static int
nxdn_run_type_d_resident_sync_loss_case(void) {
    static const char* const name = "type-d-resident-sync-loss";
    const nxdn_case base = type_d_fixture(0U, 1400U);
    g_opts.use_rigctl = 1;
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_rigctl_freq = base.expected_freq; /* the receiver sits on repeater 6 */
    policy_row(1400U, 10, 0);
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9300.0);
    voice_live();
    send_vcall(2200U, 1400U);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U, name, "resident",
                      "the resident call is the held call");
    at_seconds(9301.0);
    (void)dsd_call_state_end_ex(&g_state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS);

    at_seconds(9302.0);
    voice_live();
    late_entry_call();
    nxdn_case other = base;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9302.5);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 0 && g_state.nxdn_call.valid == 0U, name, "anonymous",
                      "an anonymous call after the sync loss is not preempted as the ended one");
    g_state.tg_hold = 1500U;
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 1 && g_last_tune_freq == 938512500L, name, "hold", "it yields to Hold");
    g_state.tg_hold = 0U;
    return rc;
}

/* Follow group 1400 on repeater 6 at @p t0, name it by a VCALL, and lose its sync 0.9 s later. */
static nxdn_case
followed_call_faded(double t0) {
    const nxdn_case held = type_d_fixture(0U, 1400U);
    policy_row(1400U, 10, 0);
    policy_row(1500U, 50, 1);
    at_seconds(t0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    at_seconds(t0 + 0.2);
    voice_live();
    send_vcall(2200U, 1400U);
    at_seconds(t0 + 0.9);
    voice_live();
    (void)dsd_call_state_end_ex(&g_state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    return other;
}

/* On the followed route a held call is held through its gaps: its call's sync-loss end keeps the identity within the
 * hangtime (an outranking preempting call takes the receiver from it), but a new anonymous call there is not the held
 * one: it yields only to Hold. */
static int
nxdn_run_type_d_followed_new_call_case(void) {
    static const char* const name = "type-d-followed-new-call";
    nxdn_case other = followed_call_faded(9400.0);
    int rc = nxdn_expect(g_tune_count == 1 && g_state.nxdn_follow.repeater == 6U, name, "follow", "call followed");
    at_seconds(9401.0);
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "gap",
                      "the faded call is held within the hangtime: an outranking preempt takes it");

    other = followed_call_faded(9500.0);
    at_seconds(9501.5); /* past the canonical layer's reacquire gap (a resumed transmission is the faded call's) */
    late_entry_call();
    at_seconds(9501.6);
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.valid == 0U, name, "anonymous",
                      "a new anonymous call on the route is not the held one");
    g_state.tg_hold = 1500U;
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "hold", "it yields to Hold");
    g_state.tg_hold = 0U;
    return rc;
}

/* A Type-D held call is described as Type-D admission judges it, with no source fallback: an INFO3 source whose own
 * row ranks high never lends that priority to the held, unlisted group (nor does it enter the held call, whose source
 * only its naming messages give), so a preempting call at the source's priority takes the receiver. */
static int
nxdn_run_type_d_held_no_source_fallback_case(void) {
    static const char* const name = "type-d-held-no-source-fallback";
    const nxdn_case held = type_d_fixture(0U, 1400U);
    policy_row(1500U, 100, 1);
    int rc = 0;

    at_seconds(9100.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    rc |=
        nxdn_expect(g_tune_count == 1 && g_state.nxdn_follow.repeater == 6U, name, "follow", "unlisted group followed");
    at_seconds(9100.2);
    voice_live();
    late_entry_call();
    at_seconds(9100.3);
    voice_live();
    nxdn_run_case_decode(&held); /* names the anonymous call */
    uint8_t message[32];
    at_seconds(9100.4);
    voice_live();
    build_scch_identity(message, 1U, 0U, 1500U); /* INFO3: source 1500 */
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    at_seconds(9100.5);
    voice_live();
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U
                          && g_state.nxdn_call.source == 0U,
                      name, "source", "the INFO3 source stays out of the held call (issue #903)");

    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9101.0);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "preempt",
                      "a p100 preempt outranks the unlisted held group (no priority from its source)");
    return rc;
}

/* A busy message for the receiver's own repeater names a private call while the previous group call's canonical epoch
 * is still active: the canonical call takes the message's private kind, so a later INFO2 target message for that
 * destination keeps the held call private, never the stale group class (here a priority-100 group range over the
 * private destination), nor a restarted dwell. */
static int
nxdn_run_type_d_private_after_group_case(void) {
    static const char* const name = "type-d-private-after-group";
    const nxdn_case held = type_d_fixture(0U, 1400U);
    dsd_tg_policy_entry range;
    if (dsd_tg_policy_make_exact_entry(1400U, "A", "range", DSD_TG_POLICY_SOURCE_IMPORTED, &range) == 0) {
        range.id_end = 1499U;
        range.kind = DSD_TG_POLICY_ROW_RANGE;
        range.priority = 100;
        (void)dsd_tg_policy_add_range_entry(&g_state, &range);
    }
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9200.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_tune_count == 1, name, "follow", "group followed");
    at_seconds(9200.2);
    voice_live();
    const dsd_call_observation group = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1400U,
        .policy_target_id = 1400U,
    };
    (void)dsd_call_state_observe(&g_state, &group, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);

    nxdn_case priv = held;
    priv.scch_gu = 1U;
    priv.scch_id = 1450U;
    at_seconds(9200.3);
    voice_live();
    nxdn_run_case_decode(&priv);
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.policy_target_id == 1450U
                          && call.kind == DSD_CALL_KIND_PRIVATE_VOICE,
                      name, "busy", "the canonical call takes the busy message's private kind");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1450U
                          && g_state.nxdn_call.private_call == 1U,
                      name, "busy", "the held call is the private call");

    uint8_t message[32];
    at_seconds(9200.4);
    voice_live();
    build_scch_identity(message, 2U, 6U, 1450U); /* INFO2 target 1450 on the receiver's repeater */
    message[24] = 1U;                            /* G/U: a unit (NXDN TS 1-E §6.5.3.3, INFO4's format) */
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1450U
                          && g_state.nxdn_call.private_call == 1U,
                      name, "info2", "an INFO2 repeat keeps the held call private");

    nxdn_case other = held;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9201.1);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "preempt",
                      "a p50 preempt outranks the private call (no group range priority, dwell kept)");
    return rc;
}

/* A Type-D private call (priority 0) whose talker an INFO3 source update names, and a busy message for it repeated
 * while it is live: INFO3 may misname the talker, so its source never enters the held call's policy (Type-D admission
 * judges a busy message by its target alone). A priority-100 row for that source never shields the call, and a p50
 * preempting group takes the receiver after the dwell. */
static int
nxdn_run_type_d_private_info3_source_case(void) {
    static const char* const name = "type-d-private-info3-source";
    const nxdn_case held = type_d_fixture(1U, 1400U);
    policy_row(1700U, 100, 0);
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9150.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    rc |=
        nxdn_expect(g_tune_count == 1 && g_state.nxdn_call.private_call == 1U, name, "follow", "private call followed");
    at_seconds(9150.2);
    voice_live();
    late_entry_call();
    at_seconds(9150.3);
    voice_live();
    nxdn_run_case_decode(&held); /* names the anonymous call */
    uint8_t message[32];
    at_seconds(9150.4);
    voice_live();
    build_scch_identity(message, 1U, 0U, 1700U); /* INFO3: source 1700 */
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    at_seconds(9150.5);
    voice_live();
    nxdn_run_case_decode(&held);
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1400U
                          && g_state.nxdn_call.private_call == 1U,
                      name, "source", "the private call is still held");

    nxdn_case other = held;
    other.scch_gu = 0U;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9151.2);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "preempt",
                      "a p50 preempt outranks the p0 private call (no priority from its INFO3 source)");
    return rc;
}

/* A Type-D private call to 1450 is on the receiver's repeater when an INFO2 target message there names another
 * destination, 1460, a group by its G/U bit (INFO2 has INFO4's format, NXDN TS 1-E §6.5.3.3): the call it names is
 * that group, never the private call's class, which would ignore the priority-100 group range over it and let a p50
 * preempting group displace it. Held as the group it is, it yields only to Hold. */
static int
nxdn_run_type_d_info2_new_target_case(void) {
    static const char* const name = "type-d-info2-new-target";
    const nxdn_case held = type_d_fixture(1U, 1450U);
    dsd_tg_policy_entry range;
    if (dsd_tg_policy_make_exact_entry(1400U, "A", "range", DSD_TG_POLICY_SOURCE_IMPORTED, &range) == 0) {
        range.id_end = 1499U;
        range.kind = DSD_TG_POLICY_ROW_RANGE;
        range.priority = 100;
        (void)dsd_tg_policy_add_range_entry(&g_state, &range);
    }
    policy_row(1500U, 50, 1);
    int rc = 0;

    at_seconds(9250.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    nxdn_run_case_decode(&held);
    at_seconds(9250.2);
    voice_live();
    late_entry_call();
    at_seconds(9250.3);
    voice_live();
    nxdn_run_case_decode(&held); /* names the call: private 1450 */
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.policy_target_id == 1450U
                          && call.kind == DSD_CALL_KIND_PRIVATE_VOICE && g_state.nxdn_call.valid == 1U
                          && g_state.nxdn_call.private_call == 1U,
                      name, "private", "the private call to 1450 is held");

    uint8_t message[32];
    at_seconds(9250.4);
    voice_live();
    build_scch_identity(message, 2U, 6U, 1460U); /* INFO2 target 1460 on the receiver's repeater */
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.policy_target_id == 1460U
                          && call.kind == DSD_CALL_KIND_GROUP_VOICE,
                      name, "info2", "the call INFO2 names takes its own G/U class, not the previous call's");
    rc |= nxdn_expect(g_state.nxdn_call.valid == 1U && g_state.nxdn_call.target == 1460U
                          && g_state.nxdn_call.private_call == 0U,
                      name, "info2", "the held call is the group INFO2 names");

    nxdn_case other = held;
    other.scch_gu = 0U;
    other.scch_rep1 = 7U;
    other.scch_id = 1500U;
    at_seconds(9252.0);
    voice_live();
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 1, name, "preempt", "a p50 preempting group never displaces it");
    g_state.tg_hold = 1500U;
    nxdn_run_case_decode(&other);
    rc |= nxdn_expect(g_tune_count == 2 && g_last_tune_freq == 938512500L, name, "hold", "it yields to Hold");
    g_state.tg_hold = 0U;
    return rc;
}

/* ---- Call types (NXDN TS 1-A Table 6.5-8, TS 1-E Table 6.6-15) ------------------------------------------------ */

/* A VCALL_ASSGN (or a data assignment) of call type @p call_type, CC Option @p cc_option, to @p target on @p channel. */
static void
send_typed_assignment(uint8_t message_type, uint8_t call_type, uint8_t cc_option, uint16_t target, uint16_t channel) {
    const nxdn_case c = {"", NXDN_MATRIX_TYPE_C, message_type, call_type, 2100U, target, channel, 0, 0, 0, 0, 0, 0, 0};
    uint8_t message[128];
    build_vcall_assgn(message, &c);
    write_bits_u32(message, 8U, cc_option, 8U);
    NXDN_decode_VCALL_ASSGN(&g_opts, &g_state, message);
}

/* A checked VCALL of a confirmed transmission, of call type @p call_type and CC Option @p cc_option. */
static void
send_typed_vcall(uint8_t call_type, uint8_t cc_option, uint16_t source, uint16_t target) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x01U);
    write_bits_u32(bits, 8U, cc_option, 8U);
    write_bits_u32(bits, 16U, call_type, 3U);
    write_bits_u32(bits, 24U, source, 16U);
    write_bits_u32(bits, 40U, target, 16U);
    g_state.nxdn_confirmed = 1;
    NXDN_Elements_Content_decode(&g_opts, &g_state, bits, sizeof(bits));
}

/* The classification every call-type site shares: 000/001 group, 100/110/111 private, the rest generic voice; only 010
 * (TX_REL only) opens no call. Both variants read the table alike. */
static int
nxdn_run_call_type_table_case(void) {
    static const char* const name = "call-type-table";
    static const dsd_call_kind kinds[8] = {
        DSD_CALL_KIND_GROUP_VOICE,   DSD_CALL_KIND_GROUP_VOICE,   DSD_CALL_KIND_VOICE,
        DSD_CALL_KIND_VOICE,         DSD_CALL_KIND_PRIVATE_VOICE, DSD_CALL_KIND_VOICE,
        DSD_CALL_KIND_PRIVATE_VOICE, DSD_CALL_KIND_PRIVATE_VOICE,
    };
    int rc = 0;
    for (uint8_t ct = 0U; ct < 8U; ct++) {
        rc |= nxdn_expect(nxdn_call_type_kind(ct, 0) == kinds[ct] && nxdn_call_type_kind(ct, 1) == kinds[ct], name,
                          "kind", "call type classified by the table, alike on Type-C and Type-D");
        rc |= nxdn_expect(nxdn_call_type_opens_call(ct) == (ct != 2U ? 1 : 0), name, "opens", "only 010 opens no call");
    }
    return rc;
}

/* Every call type under every group/private switch pair: 000/001 follow under the group switch, 100/110/111 under the
 * private switch (and are held as private calls), 010/011/101 never. */
static int
nxdn_run_call_type_grant_matrix_case(void) {
    static const char* const name = "call-type-grant-matrix";
    int rc = 0;
    for (uint8_t ct = 0U; ct < 8U; ct++) {
        const int group_type = ct == 0U || ct == 1U;
        const int private_type = ct == 4U || ct == 6U || ct == 7U;
        for (int group_on = 0; group_on <= 1; group_on++) {
            for (int private_on = 0; private_on <= 1; private_on++) {
                type_c_fixture();
                g_opts.trunk_tune_group_calls = group_on;
                g_opts.trunk_tune_private_calls = private_on;
                send_typed_assignment(0x04U, ct, 0U, 1100U, 16U);
                const int expect_follow = (group_type && group_on) || (private_type && private_on);
                char result[48];
                DSD_SNPRINTF(result, sizeof result, "ct%u-g%d-p%d", (unsigned)ct, group_on, private_on);
                rc |= nxdn_expect(g_tune_count == (expect_follow ? 1 : 0), name, result,
                                  "followed only under the call type's own switch");
                if (expect_follow) {
                    rc |= nxdn_expect(g_state.nxdn_call.private_call == (private_type ? 1U : 0U), name, result,
                                      "held as the call type's class");
                }
            }
        }
    }
    return rc;
}

static int g_conv_count = 0;
static int g_conv_private = -1;

static void
nxdn_scan_hook_conventional(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source,
                            int is_private, int encrypted, int data_call) {
    (void)opts;
    (void)state;
    (void)target;
    (void)source;
    (void)encrypted;
    (void)data_call;
    g_conv_count++;
    g_conv_private = is_private;
}

/* A conventional scan's hold is refreshed by a VCALL of a group or private call, each as its class, and never by one
 * of generic voice (011, 101) or by 010, which opens no call. */
static int
nxdn_run_conventional_hold_call_types_case(void) {
    static const char* const name = "conventional-hold-call-types";
    static const int expected[8] = {0, 0, -2, -2, 1, -2, 1, 1}; /* -2: no hold; else the private flag */
    dsd_trunk_scan_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.nxdn_conventional_activity = nxdn_scan_hook_conventional;
    int rc = 0;
    for (uint8_t ct = 0U; ct < 8U; ct++) {
        type_c_fixture();
        g_opts.trunk_enable = 0;
        dsd_trunk_scan_hooks_set(&hooks);
        g_conv_count = 0;
        g_conv_private = -1;
        send_typed_vcall(ct, 0U, 2100U, 1100U);
        char result[16];
        DSD_SNPRINTF(result, sizeof result, "ct%u", (unsigned)ct);
        if (expected[ct] == -2) {
            rc |= nxdn_expect(g_conv_count == 0, name, result, "no hold");
        } else {
            rc |= nxdn_expect(g_conv_count == 1 && g_conv_private == expected[ct], name, result, "hold as its class");
        }
    }
    dsd_trunk_scan_hooks_set(NULL);
    return rc;
}

/* What decoding @p decode printed on stderr, into @p out. */
static int
capture_stderr_of(void (*decode)(void), char* out, size_t out_size) {
    /* Empty on every failure path, so a caller's checks of the text read a string and fail, never stale bytes. */
    if (out == NULL || out_size == 0U) {
        return -1;
    }
    out[0] = '\0';
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "nxdn_matrix") != 0) {
        return -1;
    }
    decode();
    if (dsd_test_capture_stderr_end(&cap) != 0) {
        return -1;
    }
    if (dsd_test_capture_stderr_read(&cap, out, out_size) != 0) {
        out[0] = '\0';
        return -1;
    }
    out[out_size - 1U] = '\0';
    return 0;
}

static void
decode_session_vcall(void) {
    send_typed_vcall(3U, 0U, 100U, 200U);
}

static void
decode_inter_system_assignment(void) {
    send_typed_assignment(0x04U, 1U, 0x40U, 1100U, 16U);
}

static void
decode_inter_system_vcall(void) {
    send_typed_vcall(1U, 0x40U, 2100U, 1100U);
}

static nxdn_case g_busy_case;

static void
decode_busy_case(void) {
    nxdn_run_case_decode(&g_busy_case);
}

/* Call type 011 is a Session Call only on Type-D (TS 1-E Table 6.6-15); Type-C reserves it (TS 1-A Table 6.5-8). CC
 * Option bit 6 is Intra/Inter: 1 is an inter-system call (TS 1-A Table 6.5-7, TS 1-E Table 6.6-14). */
static int
nxdn_run_call_type_labels_case(void) {
    static const char* const name = "call-type-labels";
    char out[4096];
    int rc = 0;

    type_c_fixture();
    g_opts.trunk_enable = 0;
    DSD_SNPRINTF(g_state.nxdn_location_category, sizeof(g_state.nxdn_location_category), "%s", "Type-D");
    rc |= nxdn_expect(capture_stderr_of(decode_session_vcall, out, sizeof out) == 0, name, "type-d", "captured");
    rc |= nxdn_expect(strstr(out, "Session Call") != NULL, name, "type-d", "011 is a Session Call on Type-D");

    type_c_fixture();
    g_opts.trunk_enable = 0;
    rc |= nxdn_expect(capture_stderr_of(decode_session_vcall, out, sizeof out) == 0, name, "type-c", "captured");
    rc |= nxdn_expect(strstr(out, "Session Call") == NULL && strstr(out, "Reserved") != NULL, name, "type-c",
                      "011 is reserved on Type-C");

    type_c_fixture();
    rc |= nxdn_expect(capture_stderr_of(decode_inter_system_assignment, out, sizeof out) == 0, name, "assgn-cc-option",
                      "captured");
    rc |= nxdn_expect(strstr(out, "Inter-System") != NULL && strstr(out, "Visitor") == NULL, name, "assgn-cc-option",
                      "an assignment's CC Option bit 6 reads Inter-System");

    type_c_fixture();
    g_opts.trunk_enable = 0;
    rc |= nxdn_expect(capture_stderr_of(decode_inter_system_vcall, out, sizeof out) == 0, name, "vcall-cc-option",
                      "captured");
    rc |= nxdn_expect(strstr(out, "Inter-System") != NULL && strstr(out, "Visitor") == NULL, name, "vcall-cc-option",
                      "a VCALL's CC Option bit 6 reads Inter-System");
    return rc;
}

/* A radio list naming @p id. */
static int
install_radio_label(uint32_t id, const char* label) {
    dsd_source_alias_store* store = dsd_source_alias_store_create();
    dsd_source_alias_entry entry;
    DSD_MEMSET(&entry, 0, sizeof entry);
    entry.id_start = entry.id_end = id;
    DSD_SNPRINTF(entry.name, sizeof entry.name, "%s", label);
    if (store == NULL || dsd_source_alias_store_append(store, &entry) != 0) {
        dsd_source_alias_store_free(store);
        return -1;
    }
    dsd_source_alias_install(&g_state, store);
    return 0;
}

/* A Type-D private busy message names its target as a radio (the radio list), never as a talkgroup of that number. */
static int
nxdn_run_type_d_private_busy_label_case(void) {
    static const char* const name = "type-d-private-busy-label";
    g_busy_case = type_d_fixture(1U, 1500U);
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(1500U, "A", "GROUP-A", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0) {
        (void)dsd_tg_policy_upsert_exact(&g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
    }
    int rc = nxdn_expect(install_radio_label(1500U, "UNIT-A") == 0, name, "setup", "radio list installed");
    char out[4096];
    rc |= nxdn_expect(capture_stderr_of(decode_busy_case, out, sizeof out) == 0, name, "private", "captured");
    rc |= nxdn_expect(strstr(out, "[UNIT-A]") != NULL && strstr(out, "[GROUP-A]") == NULL, name, "private",
                      "the private target is named by the radio list");

    g_busy_case = type_d_fixture(0U, 1500U);
    if (dsd_tg_policy_make_exact_entry(1500U, "A", "GROUP-A", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0) {
        (void)dsd_tg_policy_upsert_exact(&g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
    }
    rc |= nxdn_expect(install_radio_label(1500U, "UNIT-A") == 0, name, "setup", "radio list installed");
    rc |= nxdn_expect(capture_stderr_of(decode_busy_case, out, sizeof out) == 0, name, "group", "captured");
    rc |= nxdn_expect(strstr(out, "[GROUP-A]") != NULL && strstr(out, "[UNIT-A]") == NULL, name, "group",
                      "the group target is named by the group list");
    return rc;
}

/* A checked VCALL of a confirmed transmission, of call type @p call_type, encrypted (DES, key id 5) to @p target. */
static void
send_encrypted_vcall(uint8_t call_type, uint16_t target) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x01U);
    write_bits_u32(bits, 16U, call_type, 3U);
    write_bits_u32(bits, 24U, 2100U, 16U);
    write_bits_u32(bits, 40U, target, 16U);
    write_bits_u32(bits, 56U, 2U, 2U);
    write_bits_u32(bits, 58U, 5U, 6U);
    g_state.nxdn_confirmed = 1;
    NXDN_Elements_Content_decode(&g_opts, &g_state, bits, sizeof(bits));
}

/* Under --enc-lockout an encrypted interconnect call (110) without a key is dropped like any other (the synthesized
 * DISC takes the receiver back to the control channel) and locks its called number out for the session in the private
 * namespace: the same call, a later one, and a clear individual call through that number are not followed again. Under
 * --enc-follow the lockout is suspended. */
static int
nxdn_run_encrypted_interconnect_dropped_case(void) {
    static const char* const name = "encrypted-interconnect-dropped";
    type_c_fixture();
    g_opts.trunk_tune_enc_calls = 0; /* --enc-lockout */
    int rc = 0;
    at_seconds(12000.0);
    send_typed_assignment(0x04U, 6U, 0U, 1234U, 16U);
    rc |= nxdn_expect(g_tune_count == 1 && g_opts.trunk_is_tuned == 1, name, "follow", "interconnect followed");
    at_seconds(12000.2);
    voice_live();
    send_encrypted_vcall(6U, 1234U);
    rc |= nxdn_expect(g_tune_cc_count == 0, name, "tentative", "a lone encrypted VCALL drops nothing");
    at_seconds(12000.4);
    voice_live();
    send_encrypted_vcall(6U, 1234U);
    rc |= nxdn_expect(g_tune_cc_count == 1 && g_opts.trunk_is_tuned == 0, name, "drop",
                      "the corroborated encrypted call is dropped back to the control channel");
    rc |= nxdn_expect(dsd_enc_lockout_lookup(&g_state, 1234U, 0, NULL)
                          && !dsd_enc_lockout_lookup(&g_state, 1234U, 1, NULL),
                      name, "drop", "the called number is locked out as a radio");
    at_seconds(12001.0);
    send_typed_assignment(0x04U, 6U, 0U, 1234U, 16U);
    rc |= nxdn_expect(g_tune_count == 1, name, "same", "the same call is not followed again");
    at_seconds(12020.0);
    g_state.last_vc_sync_time = dsd_decode_time() - 4;
    send_typed_assignment(0x04U, 6U, 0U, 1234U, 16U);
    rc |= nxdn_expect(g_tune_count == 1, name, "session", "nor later in the session");
    send_typed_assignment(0x04U, 4U, 0U, 1234U, 16U);
    rc |= nxdn_expect(g_tune_count == 1, name, "number", "nor another private call through the number");
    g_opts.trunk_tune_enc_calls = 1; /* --enc-follow */
    send_typed_assignment(0x04U, 6U, 0U, 1234U, 16U);
    rc |= nxdn_expect(g_tune_count == 2, name, "enc-follow", "followed again under --enc-follow");
    return rc;
}

#ifdef NXDN_MATRIX_REAL_CALL_STATE
/* An SCCH of structure @p sf (INFO4 0, INFO3 1, INFO2 2) naming @p id under Home Repeater / Prefix @p rep2, from repeater
 * @p rep1. */
static void
send_scch_prefixed(uint8_t sf, uint8_t rep1, uint8_t rep2, uint16_t id) {
    uint8_t message[32];
    build_scch_identity(message, sf, rep1, id);
    write_bits_u32(message, 8U, rep2, 5U);
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
}

static void
type_d_prefix_policy_row(uint32_t id, const char* mode) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(id, mode, "test", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0) {
        (void)dsd_tg_policy_upsert_exact(&g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
    }
}

/* The live call's group verdict, as the audio and scan gates judge it: on its policy target and source. */
static int
type_d_prefix_call_allowed(const dsd_call_snapshot* call) {
    dsd_tg_policy_decision decision;
    if (dsd_tg_policy_evaluate_group_call(&g_opts, &g_state, (uint32_t)call->policy_target_id,
                                          (uint32_t)call->ota_source_id, 0, 0, &decision)
        != 0) {
        return -1;
    }
    return decision.tune_allowed ? 1 : 0;
}

/* An INFO2 naming another call after an emergency DES group call from 03-0100 to @p group (issue #903): 03-0005 and
 * another target, 07-0005, or another class, unit 03-0005 by its G/U bit; or the Null Group ID 03-0000 (no numeric
 * target) and a unit 03-0005. That call carries neither the group call's talker, its emergency flag nor its crypto. An
 * INFO3 for the same call still keeps them. */
static int
nxdn_run_type_d_new_call_case(const char* variant, uint16_t group, uint8_t rep2, uint8_t gu, const char* text,
                              dsd_call_kind kind) {
    static const char* const name = "type-d-new-call-drops-old-call";
    const nxdn_case busy = {
        "type-d-new-target", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6U, 3U, 5U, 938012500L,
    };
    nxdn_setup_fixture(&busy);
    DSD_SNPRINTF(g_state.nxdn_location_category, sizeof(g_state.nxdn_location_category), "%s", "Type-D");
    g_opts.trunk_is_tuned = 1;
    g_opts.trunk_tune_enc_calls = 1; /* --enc-follow: the encrypted call stays */
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = busy.expected_freq;
    nxdn_install_hooks();
    int rc = 0;

    for (int i = 0; i < 2; i++) {
        at_seconds(9500.0 + (0.1 * (double)i));
        voice_live();
        uint8_t bits[96];
        DSD_MEMSET(bits, 0, sizeof(bits));
        set_message_type(bits, 0x01U);
        write_bits_u32(bits, 8U, 0x80U, 8U); /* emergency */
        write_bits_u32(bits, 16U, 1U, 3U);
        write_bits_u32(bits, 24U, 0x1864U, 16U);
        write_bits_u32(bits, 40U, group, 16U);
        write_bits_u32(bits, 56U, 2U, 2U); /* DES */
        write_bits_u32(bits, 58U, 5U, 6U);
        g_state.nxdn_confirmed = 1;
        NXDN_Elements_Content_decode(&g_opts, &g_state, bits, sizeof(bits));
    }
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.emergency == 1U && call.ota_source_id == 100U
                          && call.kind == DSD_CALL_KIND_GROUP_VOICE && call.crypto != DSD_CALL_CRYPTO_UNKNOWN
                          && call.crypto != DSD_CALL_CRYPTO_CLEAR,
                      name, variant, "an encrypted emergency group call 03-0005 from 03-0100");

    at_seconds(9500.3);
    voice_live();
    send_scch_prefixed(1U, 6U, 3U, 100U); /* INFO3: the same call's talker */
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.emergency == 1U
                          && call.crypto != DSD_CALL_CRYPTO_UNKNOWN,
                      name, variant, "the same call keeps its emergency and crypto");

    at_seconds(9500.4);
    voice_live();
    uint8_t message[32];
    build_scch_identity(message, 2U, 6U, 5U);
    write_bits_u32(message, 8U, rep2, 5U);
    message[24] = gu;
    NXDN_decode_scch(&g_opts, &g_state, message, 1U);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && strcmp(call.target_text, text) == 0
                          && call.kind == kind,
                      name, variant, "the call INFO2 names");
    rc |= nxdn_expect(call.ota_source_id == 0U && call.source_text[0] == '\0', name, variant, "no talker carried");
    rc |= nxdn_expect(call.emergency == 0U && call.has_service_metadata == 0U, name, variant, "no emergency carried");
    rc |= nxdn_expect(call.crypto == DSD_CALL_CRYPTO_UNKNOWN, name, variant, "no crypto carried");
    return rc;
}

/* A DCR call ("JPN DCR", no numeric party) with crypto and service metadata, still live when an SCCH names a numbered
 * party (issue #903): an INFO3 talker 03-0123 (@p sf 1) or an INFO2 target 03-0005 (@p sf 2) is another call. Its
 * observation carries neither DCR's text identity nor DCR's service metadata or crypto, and the same message again
 * continues that call. The DCR call's received scrambler (cipher 1, a key loaded) carries across that boundary
 * through the classification hysteresis, as on main: the new call's own INFO1 or VCALL replaces it once it repeats. */
static int
nxdn_run_numbered_scch_after_dcr_variant(uint8_t sf, uint16_t id, const char* variant) {
    static const char* const name = "numbered-scch-after-dcr";
    const nxdn_case busy = {
        "dcr-then-numbered", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6U, 3U, 5U, 938012500L,
    };
    nxdn_setup_fixture(&busy);
    g_opts.trunk_is_tuned = 1;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = busy.expected_freq;
    nxdn_install_hooks();
    at_seconds(9600.0);
    voice_live();
    dsd_call_observation dcr = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
        .emergency = 1U,
        .has_service_metadata = 1U,
    };
    DSD_SNPRINTF(dcr.target_text, sizeof(dcr.target_text), "%s", DSD_CALL_NXDN_DCR_TARGET_TEXT);
    (void)dsd_call_state_observe(&g_state, &dcr, DSD_CALL_BOUNDARY_BEGIN);
    const dsd_call_crypto_update crypto = {
        .classification = DSD_CALL_CRYPTO_ENCRYPTED_PENDING,
        .algid = 2U,
        .audio_permitted = 0U,
    };
    (void)dsd_call_state_update_crypto(&g_state, 0U, DSD_SYNC_NXDN_POS, &crypto);
    (void)dsd_call_state_update_media(&g_state, 0U, 1, 0.0);
    dsd_call_snapshot call;
    int rc = nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1
                             && strcmp(call.target_text, DSD_CALL_NXDN_DCR_TARGET_TEXT) == 0,
                         name, variant, "a live DCR call");
    const uint64_t dcr_epoch = call.epoch;
    g_state.R = 0x1234ULL; /* the DCR call's scrambler key */
    /* Received as the DCR call's SACCH-2 names it (nxdn_sacch2_note_cipher()). */
    g_state.nxdn_cipher_type = nxdn_cipher_observe_keyed(&g_state, 1U, 0U, 1);

    at_seconds(9600.2);
    voice_live();
    send_scch_prefixed(sf, 6U, 3U, id);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE
                          && call.epoch != dcr_epoch,
                      name, variant, "the numbered party is another call");
    rc |= nxdn_expect(g_state.nxdn_cipher_type == 1U && nxdn_cipher_established_enc(&g_state)
                          && g_state.nxdn_cipher_rx_class == 2U,
                      name, variant, "the DCR call's scrambler carries over");
    const int info3 = sf == 1U;
    rc |= nxdn_expect(call.ota_source_id == (info3 ? id : 0U) && call.ota_target_id == (info3 ? 0U : id), name, variant,
                      "the message's party");
    rc |= nxdn_expect(strcmp(call.target_text, info3 ? "" : "03-0005") == 0, name, variant, "no DCR target text");
    rc |= nxdn_expect(call.emergency == 0U && call.has_service_metadata == 0U, name, variant, "no DCR metadata");
    rc |= nxdn_expect(call.crypto == DSD_CALL_CRYPTO_UNKNOWN, name, variant, "no DCR crypto");
    rc |= nxdn_expect(call.media_active == 1U, name, variant, "the carrier's voice stays");
    const uint64_t numbered_epoch = call.epoch;

    at_seconds(9600.3);
    voice_live();
    send_scch_prefixed(sf, 6U, 3U, id);
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.epoch == numbered_epoch, name, variant,
                      "the same message again continues that call");
    return rc;
}

static int
nxdn_run_numbered_scch_after_dcr_case(void) {
    int rc = 0;
    rc |= nxdn_run_numbered_scch_after_dcr_variant(1U, 123U, "info3-source");
    rc |= nxdn_run_numbered_scch_after_dcr_variant(2U, 5U, "info2-target");
    return rc;
}

static int
nxdn_run_type_d_new_target_drops_old_call_case(void) {
    int rc = 0;
    rc |= nxdn_run_type_d_new_call_case("other-prefix", 0x1805U, 7U, 0U, "07-0005", DSD_CALL_KIND_GROUP_VOICE);
    rc |= nxdn_run_type_d_new_call_case("unit-of-same-number", 0x1805U, 3U, 1U, "03-0005", DSD_CALL_KIND_PRIVATE_VOICE);
    rc |=
        nxdn_run_type_d_new_call_case("unit-after-null-group", 0x1800U, 3U, 1U, "03-0005", DSD_CALL_KIND_PRIVATE_VOICE);
    return rc;
}

/* A Type-D unit or group ID is unique only under its Home Repeater / Prefix (NXDN TS 1-E §6.6.6-§6.6.8). The call keeps
 * the 11-bit IDs every policy, lockout, skip, hold and key consumer reads, and names them "pp-iiii" (issue #903 D7):
 * group 5 under prefixes 3 and 7 are two calls by their text, judged by the one row "5" (a list allowing 5 and blocking
 * the packed 6149 and 14341 still allows both). The busy (INFO4), source (INFO3) and target (INFO2) messages carry
 * their prefix into the call's text as the VCALL does. */
static int
nxdn_run_type_d_prefix_identity_case(void) {
    static const char* const name = "type-d-prefix-identity";
    const nxdn_case busy = {
        "type-d-prefix", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6U, 3U, 5U, 938012500L,
    };
    nxdn_setup_fixture(&busy);
    DSD_SNPRINTF(g_state.nxdn_location_category, sizeof(g_state.nxdn_location_category), "%s", "Type-D");
    g_opts.trunk_is_tuned = 1;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = busy.expected_freq;
    type_d_prefix_policy_row(5U, "A");
    type_d_prefix_policy_row(0x1805U, "B");
    type_d_prefix_policy_row(0x3805U, "B");
    nxdn_install_hooks();
    int rc = 0;

    at_seconds(9400.0);
    voice_live();
    late_entry_call();
    nxdn_run_case_decode(&busy); /* INFO4: group 5 under prefix 3, on the receiver's repeater */
    dsd_call_snapshot call;
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.ota_target_id == 5U
                          && call.policy_target_id == 5U && strcmp(call.target_text, "03-0005") == 0,
                      name, "info4", "the busy message names 03-0005, ID 5");

    at_seconds(9400.1);
    voice_live();
    send_scch_prefixed(1U, 6U, 3U, 100U); /* INFO3: talker 100 under prefix 3 */
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.ota_source_id == 100U
                          && strcmp(call.source_text, "03-0100") == 0 && strcmp(call.target_text, "03-0005") == 0,
                      name, "info3", "the source message names 03-0100, ID 100");
    rc |= nxdn_expect(type_d_prefix_call_allowed(&call) == 1, name, "policy-03", "03-0005 is judged by row 5");
    const uint64_t first = dsd_call_snapshot_transmission(&call);

    at_seconds(9400.2);
    voice_live();
    send_vcall(0x3864U, 0x3805U); /* group 5 under prefix 7, talker 100 under prefix 7 */
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && dsd_call_snapshot_transmission(&call) != first,
                      name, "vcall", "07-0005 is another call than 03-0005");
    rc |= nxdn_expect(call.ota_target_id == 5U && call.policy_target_id == 5U && call.ota_source_id == 100U, name,
                      "vcall", "its IDs stay 11-bit");
    rc |= nxdn_expect(strcmp(call.target_text, "07-0005") == 0 && strcmp(call.source_text, "07-0100") == 0, name,
                      "vcall", "named 07-0005 from 07-0100");
    rc |= nxdn_expect(type_d_prefix_call_allowed(&call) == 1, name, "policy-07", "07-0005 is judged by row 5 too");

    at_seconds(9400.3);
    voice_live();
    send_scch_prefixed(2U, 6U, 7U, 9U); /* INFO2: target 9 under prefix 7 on the receiver's repeater */
    rc |= nxdn_expect(dsd_call_state_get(&g_state, 0U, &call) == 1 && call.ota_target_id == 9U
                          && strcmp(call.target_text, "07-0009") == 0,
                      name, "info2", "the target message names 07-0009, ID 9");
    return rc;
}

/* The assignment's recent-activity row: its kind by the call type, and its notice says TG only for a group call (a
 * private or interconnect call's destination is a radio or PSTN ID). 010 publishes no row. */
static int
nxdn_run_assignment_activity_kind_case(void) {
    static const char* const name = "assignment-activity-kind";
    static const dsd_call_kind kinds[8] = {
        DSD_CALL_KIND_GROUP_VOICE,   DSD_CALL_KIND_GROUP_VOICE,   DSD_CALL_KIND_UNKNOWN,
        DSD_CALL_KIND_VOICE,         DSD_CALL_KIND_PRIVATE_VOICE, DSD_CALL_KIND_VOICE,
        DSD_CALL_KIND_PRIVATE_VOICE, DSD_CALL_KIND_PRIVATE_VOICE,
    };
    int rc = 0;
    for (uint8_t ct = 0U; ct < 8U; ct++) {
        type_c_fixture();
        g_opts.trunk_tune_group_calls = 0;
        g_opts.trunk_tune_private_calls = 0;
        send_typed_assignment(0x04U, ct, 0U, 1100U, 16U);
        dsd_recent_activity_snapshot snap;
        DSD_MEMSET(&snap, 0, sizeof snap);
        (void)dsd_recent_activity_copy_snapshot(&g_state, &snap);
        const dsd_recent_activity_entry* row = &snap.entries[0];
        char result[16];
        DSD_SNPRINTF(result, sizeof result, "ct%u", (unsigned)ct);
        if (ct == 2U) {
            rc |= nxdn_expect(row->notice[0] == '\0', name, result, "010 publishes no activity");
            continue;
        }
        rc |= nxdn_expect(row->observation.kind == kinds[ct], name, result, "activity kind by the call type");
        if (kinds[ct] == DSD_CALL_KIND_GROUP_VOICE) {
            rc |= nxdn_expect(strstr(row->notice, "TG: 1100") != NULL, name, result, "a group notice says TG");
        } else {
            rc |= nxdn_expect(strstr(row->notice, "TG:") == NULL && strstr(row->notice, "TGT: 1100") != NULL, name,
                              result, "a non-group notice names its target, not a TG");
        }
    }
    return rc;
}
#endif

int
main(void) {
    int rc = 0;
    dsd_decode_clock_use_test(1000000000000ULL);
    static const nxdn_case cases[] = {
        {"type-c-group-normal-map", NXDN_MATRIX_TYPE_C, 0x04U, 1U, 2100U, 1100U, 16U, 0, 0, 0, 0, 0, 0, 936012500L},
        {"type-c-private-normal-map", NXDN_MATRIX_TYPE_C, 0x04U, 4U, 9002U, 9001U, 17U, 0, 0, 0, 0, 0, 0, 936512500L},
        {"type-c-data-normal-map", NXDN_MATRIX_TYPE_C, 0x0DU, 1U, 2200U, 1200U, 18U, 0, 0, 0, 0, 0, 0, 937012500L},
        {"type-c-group-dfa-ofn-map", NXDN_MATRIX_TYPE_C, 0x04U, 1U, 2300U, 1300U, 0U, 1, 0x120U, 0, 0, 0, 0,
         937512500L},
        {"type-d-scch-group", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 0, 6, 3, 1400U, 938012500L},
        {"type-d-scch-private", NXDN_MATRIX_TYPE_D, 0U, 0U, 0U, 0U, 0U, 0, 0, 1, 7, 3, 1500U, 938512500L},
    };

    static const struct {
        const char* name;
        dsd_trunk_tune_result result;
    } results[] = {
        {"ok", DSD_TRUNK_TUNE_RESULT_OK},
        {"pending", DSD_TRUNK_TUNE_RESULT_PENDING},
        {"deferred", DSD_TRUNK_TUNE_RESULT_DEFERRED},
        {"failed", DSD_TRUNK_TUNE_RESULT_FAILED},
        {"timeout", DSD_TRUNK_TUNE_RESULT_TIMEOUT},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (size_t r = 0; r < sizeof(results) / sizeof(results[0]); r++) {
            rc |= nxdn_run_tune_result_case(&cases[c], results[r].result, results[r].name);
        }
    }

    static const struct {
        size_t case_index;
        nxdn_guard_kind guard;
        const char* name;
    } guard_cases[] = {
        {0U, NXDN_GUARD_GROUP_DISABLED, "group-disabled"},
        {1U, NXDN_GUARD_PRIVATE_DISABLED, "private-disabled"},
        {2U, NXDN_GUARD_DATA_DISABLED, "data-disabled"},
        {0U, NXDN_GUARD_ALLOWLIST_BLOCK, "allowlist-block"},
        {0U, NXDN_GUARD_MISSING_FREQ, "missing-frequency"},
        {0U, NXDN_GUARD_MISSING_CC, "missing-control-channel"},
        {4U, NXDN_GUARD_GROUP_DISABLED, "scch-group-disabled"},
        {5U, NXDN_GUARD_PRIVATE_DISABLED, "scch-private-disabled"},
        {4U, NXDN_GUARD_ALLOWLIST_BLOCK, "scch-allowlist-block"},
        {4U, NXDN_GUARD_MISSING_FREQ, "scch-missing-frequency"},
        {4U, NXDN_GUARD_MISSING_CC, "scch-missing-control-channel"},
        {4U, NXDN_GUARD_SCCH_RECENT_ACTIVE, "scch-recent-active"},
        {4U, NXDN_GUARD_SCCH_REPEATER_ZERO, "scch-repeater-zero"},
    };

    for (size_t g = 0; g < sizeof(guard_cases) / sizeof(guard_cases[0]); g++) {
        rc |= nxdn_run_no_tune_guard_case(&cases[guard_cases[g].case_index], guard_cases[g].guard, guard_cases[g].name);
    }
    rc |= nxdn_run_retry_after_reject_case(&cases[0]);
    rc |= nxdn_run_retry_after_reject_case(&cases[4]);
    rc |= nxdn_run_duplicate_no_tune_case();
    rc |= nxdn_run_active_other_tg_no_tune_case();
    rc |= nxdn_run_hold_match_retune_case();
    rc |= nxdn_run_scch_termination_case();
    rc |= nxdn_run_scch_info2_termination_returns_case();
    rc |= nxdn_run_scch_null_destination_case();
    rc |= nxdn_run_unconfirmed_scch_case();
    rc |= nxdn_run_scch_busy_enrich_case("tuned-there", NXDN_RX_TUNED_THERE, 1);
    rc |= nxdn_run_scch_busy_enrich_case("tuned-elsewhere", NXDN_RX_TUNED_ELSEWHERE, 0);
    rc |= nxdn_run_scch_busy_enrich_case("receiver-unknown", NXDN_RX_UNKNOWN, 0);
    rc |= nxdn_run_scch_busy_enrich_case("rigctl-there", NXDN_RX_RIGCTL_THERE, 1);
    rc |= nxdn_run_scch_busy_enrich_case("rigctl-query-fails", NXDN_RX_RIGCTL_FAILS, 0);
    rc |= nxdn_run_scch_identity_context_case();
    rc |= nxdn_run_refused_duplicate_keeps_tuned_case();
    rc |= nxdn_run_duplicate_after_hangtime_follows_case();
    rc |= nxdn_run_type_c_preemption_case();
    rc |= nxdn_run_type_c_hold_private_either_party_case();
    rc |= nxdn_run_type_c_hold_keeps_held_private_call_case();
    rc |= nxdn_run_type_c_listed_radio_admits_no_group_case();
    rc |= nxdn_run_type_c_radio_row_ranks_case();
    rc |= nxdn_run_follow_from_control_channel_is_no_takeover_case();
    rc |= nxdn_run_held_call_reconciled_case();
    rc |= nxdn_run_same_carrier_new_call_case();
    rc |= nxdn_run_vcall_names_followed_route_case();
    rc |= nxdn_run_type_d_takeover_case();
    rc |= nxdn_run_type_d_refollow_keeps_dwell_case();
    rc |= nxdn_run_type_d_private_reconcile_case();
    rc |= nxdn_run_type_d_resident_disc_case();
    rc |= nxdn_run_type_d_resident_sync_loss_case();
    rc |= nxdn_run_type_d_followed_new_call_case();
    rc |= nxdn_run_type_d_held_no_source_fallback_case();
    rc |= nxdn_run_type_d_private_info3_source_case();
    rc |= nxdn_run_type_d_private_after_group_case();
    rc |= nxdn_run_type_d_info2_new_target_case();
    rc |= nxdn_run_type_c_takeover_ends_left_call_case();
    rc |= nxdn_run_type_d_takeover_ends_left_call_case();
    rc |= nxdn_run_refollow_after_hangtime_return_case();
    rc |= nxdn_run_call_type_table_case();
    rc |= nxdn_run_call_type_grant_matrix_case();
    rc |= nxdn_run_conventional_hold_call_types_case();
    rc |= nxdn_run_call_type_labels_case();
    rc |= nxdn_run_type_d_private_busy_label_case();
    rc |= nxdn_run_encrypted_interconnect_dropped_case();
#ifdef NXDN_MATRIX_REAL_CALL_STATE
    rc |= nxdn_run_assignment_activity_kind_case();
    rc |= nxdn_run_release_reply_keeps_dwell_case();
    rc |= nxdn_run_sync_loss_reply_keeps_dwell_case();
    rc |= nxdn_run_lapsed_call_same_carrier_duplicate_case();
    rc |= nxdn_run_in_place_follow_binds_call_case();
    rc |= nxdn_run_in_place_follow_dcr_after_bind_case();
    rc |= nxdn_run_in_place_follow_takes_vcall_source_case();
    rc |= nxdn_run_unnamed_followed_call_fades_case();
    rc |= nxdn_run_type_c_group_preempts_same_number_private_case();
    rc |= nxdn_run_type_d_info3_new_source_keeps_held_call_case();
    rc |= nxdn_run_type_d_hold_ignores_held_call_source_case();
    rc |= nxdn_run_type_c_held_private_duplicate_case();
    rc |= nxdn_run_type_d_abandoned_grant_case();
    rc |= nxdn_run_type_d_abandoned_grant_fade_case();
    rc |= nxdn_run_type_d_refollow_during_fade_case();
    rc |= nxdn_run_type_d_prefix_identity_case();
    rc |= nxdn_run_type_d_new_target_drops_old_call_case();
    rc |= nxdn_run_numbered_scch_after_dcr_case();
#endif

    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_decode_clock_use_system();
    if (rc == 0) {
#ifdef NXDN_MATRIX_REAL_CALL_STATE
        printf("NXDN_GRANT_TUNE_MATRIX_REAL_CALL_STATE: OK\n");
#else
        printf("NXDN_GRANT_TUNE_MATRIX: OK\n");
#endif
    }
    dsd_state_ext_free_all(&g_state);
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
