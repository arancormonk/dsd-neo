// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Verify policy-backed NXDN VCALL assignment grant filtering.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/source_alias.h"
#include "dsd-neo/core/state_fwd.h"

#include "../../test_support/radio_policy_test.h"
#include "dsd-neo/core/position.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

void NXDN_decode_VCALL_ASSGN(dsd_opts* opts, dsd_state* state, const uint8_t* Message);

#define ASSIGNED_FREQ 936012500L /* the one mapped channel's */

static int g_tune_count = 0;
static long g_last_tune_freq = 0;

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", tag);
        return 1;
    }
    return 0;
}

static void
free_test_state(dsd_state* st) {
    if (st) {
        dsd_state_ext_free_all(st);
    }
    free(st);
}

/*
 * Link stubs:
 * Pulling NXDN_decode_VCALL_ASSGN from nxdn_element.c requires auxiliary
 * symbols that are irrelevant to this focused grant-policy test.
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

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_rigctl_query_hook_get_current_freq_hz(const dsd_opts* opts) {
    (void)opts;
    return 0;
}

static dsd_trunk_tune_result
hook_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)request_id;
    (void)ted_sps;
    g_tune_count++;
    g_last_tune_freq = freq;
    if (opts) {
        opts->trunk_is_tuned = 1;
    }
    if (state) {
        state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    }
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static dsd_trunk_tune_result
hook_tune_to_cc(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)request_id;
    (void)opts;
    (void)state;
    (void)freq;
    (void)ted_sps;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static dsd_trunk_tune_result
hook_return_to_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)request_id;
    if (opts) {
        opts->trunk_is_tuned = 0;
    }
    if (state) {
        state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
    }
    return DSD_TRUNK_TUNE_RESULT_OK;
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
build_vcall_assgn(uint8_t* message_bits, uint8_t message_type, uint8_t call_type, uint16_t source, uint16_t target,
                  uint16_t channel) {
    DSD_MEMSET(message_bits, 0, 96);
    set_message_type(message_bits, message_type);
    write_bits_u32(message_bits, 16U, call_type & 0x7U, 3U);
    write_bits_u32(message_bits, 24U, source, 16U);
    write_bits_u32(message_bits, 40U, target, 16U);
    write_bits_u32(message_bits, 62U, channel & 0x03FFU, 10U);
}

static int
seed_exact(dsd_state* st, uint32_t id, const char* mode, const char* name) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(id, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return -1;
    }
    return dsd_tg_policy_upsert_exact(st, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
}

static void
reset_tune_state(dsd_opts* opts, dsd_state* st) {
    g_tune_count = 0;
    g_last_tune_freq = 0;
    opts->trunk_is_tuned = 0;
    st->trunk_vc_freq[0] = st->trunk_vc_freq[1] = 0;
}

/* 1 the assignment tuned once, to its channel's frequency; 0 it tuned nothing; -1 anything else, which is neither. */
static int
assignment_followed(dsd_opts* opts, dsd_state* st, const uint8_t* msg) {
    reset_tune_state(opts, st);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    if (g_tune_count == 0) {
        return 0;
    }
    return g_tune_count == 1 && g_last_tune_freq == ASSIGNED_FREQ ? 1 : -1;
}

/* A Type-C group call to a talkgroup with no row (7300) from a radio with one (7400): the talkgroup's session avoid,
 * call skip, encryption lockout and Hold decide, never those of a talkgroup that shares the radio's number, and the
 * radio's own row can refuse the call but not admit it (issue #1008). */
static int
test_fallback_judges_by_the_target(dsd_opts* opts, dsd_state* st, uint16_t chan) {
    int rc = 0;
    uint8_t msg[96];
    build_vcall_assgn(msg, 0x04U, 0U, 7400U, 7300U, chan);
    rc |= expect_true("seed radio row", seed_exact(st, 7400U, "A", "RADIO") == 0);
    opts->trunk_use_allow_list = 1;
    rc |= expect_true("a radio's row admits nothing under the allow list", assignment_followed(opts, st, msg) == 0);
    opts->trunk_use_allow_list = 0;
    rc |= expect_true("an unlisted talkgroup is followed without it", assignment_followed(opts, st, msg) == 1);

    for (int called = 0; called < 2; called++) {
        const uint32_t id = called ? 7300U : 7400U;
        rc |= expect_true("avoid", dsd_tg_policy_session_avoid_add(st, id) == 0);
        rc |= expect_true("session avoid is the called talkgroup's", assignment_followed(opts, st, msg) == !called);
        dsd_tg_policy_session_avoid_clear(st);

        rc |= expect_true("skip", dsd_tg_policy_call_skip_arm(st, id, 0U, 0, dsd_decode_now_mono_s()) == 0);
        rc |= expect_true("call skip is the called talkgroup's", assignment_followed(opts, st, msg) == !called);
        dsd_tg_policy_call_skip_clear(st);

        (void)dsd_enc_lockout_note(st, id, 1, 0x84, 4);
        rc |=
            expect_true("encryption lockout is the called talkgroup's", assignment_followed(opts, st, msg) == !called);
        dsd_enc_lockout_clear_all(st);

        st->tg_hold = id;
        rc |= expect_true("the Hold is the called talkgroup's", assignment_followed(opts, st, msg) == called);
        st->tg_hold = 0U;
    }
    st->tg_hold = 7500U;
    rc |= expect_true("a Hold on neither party refuses", assignment_followed(opts, st, msg) == 0);
    st->tg_hold = 0U;

    rc |= expect_true("block the radio's row", seed_exact(st, 7400U, "B", "RADIO") == 0);
    rc |= expect_true("a blocked radio's call is refused", assignment_followed(opts, st, msg) == 0);
    rc |= expect_true("list the radio's row again", seed_exact(st, 7400U, "A", "RADIO") == 0);
    rc |= expect_true("followed again once the blocks are gone", assignment_followed(opts, st, msg) == 1);
    opts->trunk_use_allow_list = 1;
    return rc;
}

/* D5: an assignment naming a radio the radio list blocks is not tuned (group by its source, private by either party,
   the Type-C fallback too); a repeat of the held call's assignment naming one keeps the call it follows. */
static int
test_radio_policy_grants(dsd_opts* opts, dsd_state* st, uint16_t chan, long freq) {
    int rc = 0;
    uint8_t msg[96];
    rc |= expect_true("radio list", dsd_test_install_radio_policy(st, 7701U, "B", 0, 0, 0) == 0);
    rc |= expect_true("listed group", seed_exact(st, 7600U, "A", "GRP") == 0);
    build_vcall_assgn(msg, 0x04U, 0U, 7701U, 7600U, chan);
    reset_tune_state(opts, st);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("group assignment from a blocked radio not tuned", g_tune_count == 0);
    rc |= expect_true("the blocked radio has a group-list row", seed_exact(st, 7701U, "A", "SRC-ROW") == 0);
    opts->trunk_use_allow_list = 0;
    build_vcall_assgn(msg, 0x04U, 0U, 7700U, 7601U, chan);
    rc |= expect_true("unlisted group from another radio tuned", assignment_followed(opts, st, msg) == 1);
    build_vcall_assgn(msg, 0x04U, 0U, 7701U, 7601U, chan);
    rc |= expect_true("unlisted group from a blocked radio not tuned", assignment_followed(opts, st, msg) == 0);
    opts->trunk_use_allow_list = 1;
    rc |= expect_true("listed radio party", seed_exact(st, 7702U, "A", "UNIT") == 0);
    build_vcall_assgn(msg, 0x04U, 4U, 7702U, 7701U, chan);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("private assignment to a blocked radio not tuned", g_tune_count == 0);

    build_vcall_assgn(msg, 0x04U, 0U, 7700U, 7600U, chan);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("group assignment from another radio tuned", g_tune_count == 1 && opts->trunk_is_tuned == 1);
    build_vcall_assgn(msg, 0x04U, 0U, 7701U, 7600U, chan);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("a repeat naming a blocked talker keeps the held call",
                      opts->trunk_is_tuned == 1 && st->trunk_vc_freq[0] == freq && g_tune_count == 1);
    (void)dsd_source_alias_clear(st);
    return rc;
}

int
main(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    uint8_t msg[96];
    const uint16_t chan = 16U;
    const long freq = ASSIGNED_FREQ;

    if (!opts || !st) {
        DSD_FPRINTF(stderr, "FAIL: alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !st ? " dsd_state" : "");
        free_test_state(st);
        free(opts);
        return 1;
    }

    dsd_decode_clock_use_test(1000000000000ULL);
    opts->trunk_enable = 1;
    opts->trunk_use_allow_list = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_tune_data_calls = 1;
    st->p25_cc_freq = 935000000L;
    st->trunk_cc_freq = st->p25_cc_freq;
    st->trunk_chan_map[chan] = freq;

    dsd_trunk_tuning_hooks hooks = {
        .tune_to_freq_request = hook_tune_to_freq,
        .tune_to_cc_request = hook_tune_to_cc,
        .return_to_cc_request = hook_return_to_cc,
    };
    dsd_trunk_tuning_hooks_set(hooks);

    build_vcall_assgn(msg, 0x04U, 0U, 2100U, 1100U, chan);
    reset_tune_state(opts, st);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("group unknown blocked in allow-list", g_tune_count == 0);

    rc |= expect_true("seed group allow", seed_exact(st, 1100U, "A", "ALLOW-GRP") == 0);
    reset_tune_state(opts, st);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("group known allowed", g_tune_count == 1 && g_last_tune_freq == freq);

    build_vcall_assgn(msg, 0x04U, 4U, 9002U, 9001U, chan);
    reset_tune_state(opts, st);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("private unknown blocked in allow-list", g_tune_count == 0);

    rc |= expect_true("seed private allow source", seed_exact(st, 9002U, "A", "ALLOW-SRC") == 0);
    reset_tune_state(opts, st);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("private known source allowed", g_tune_count == 1 && g_last_tune_freq == freq);

    build_vcall_assgn(msg, 0x04U, 0U, 7200U, 7100U, chan);
    rc |= expect_true("seed the calling radio", seed_exact(st, 7200U, "A", "RADIO") == 0);
    reset_tune_state(opts, st);
    NXDN_decode_VCALL_ASSGN(opts, st, msg);
    rc |= expect_true("a listed radio's group call stays blocked in allow-list", g_tune_count == 0);

    rc |= test_fallback_judges_by_the_target(opts, st, chan);
    rc |= test_radio_policy_grants(opts, st, chan, freq);

    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_decode_clock_use_system();

    if (rc == 0) {
        printf("NXDN_GRANT_POLICY: OK\n");
    }
    free_test_state(st);
    free(opts);
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
