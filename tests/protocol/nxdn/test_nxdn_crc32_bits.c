// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * NXDN CRC32 bit-stream (MSB-first, init all-ones, no final xor) unit checks.
 */

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/nxdn/nxdn_convolution.h>
#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "nxdn_crc.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static int g_alias_reset_calls;

/* Link stubs for the message-type reset checks in this combined NXDN test. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
CNXDNConvolution_start(void) {}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
CNXDNConvolution_decode(uint8_t s0, uint8_t s1) {
    (void)s0;
    (void)s1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
CNXDNConvolution_decode_soft(uint8_t s0, uint8_t s1, uint8_t r0, uint8_t r1) {
    (void)s0;
    (void)s1;
    (void)r0;
    (void)r1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
CNXDNConvolution_chainback(unsigned char* out, unsigned int nBits) {
    (void)nBits;
    if (out != NULL) {
        DSD_MEMSET(out, 0, 32U);
    }
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
CNXDNConvolution_save(CNXDNConvolution_costs* out) {
    if (out != NULL) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
CNXDNConvolution_restore(const CNXDNConvolution_costs* saved) {
    (void)saved;
}

void
NXDN_Elements_Content_decode(dsd_opts* opts, dsd_state* state, const uint8_t* ElementsContent, size_t elements_bits) {
    (void)opts;
    (void)state;
    (void)ElementsContent;
    (void)elements_bits;
}

void
NXDN_SACCH_Full_decode(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
NXDN_decode_scch(dsd_opts* opts, dsd_state* state, const uint8_t* Message, uint8_t direction) {
    (void)opts;
    (void)state;
    (void)Message;
    (void)direction;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_alias_reset(dsd_state* state) {
    (void)state;
    g_alias_reset_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
rotate_symbol_out_file(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
trellis_decode(uint8_t result[], const uint8_t source[], int result_len) {
    (void)source;
    if (result != NULL && result_len > 0) {
        DSD_MEMSET(result, 0, (size_t)result_len * sizeof(uint8_t));
    }
}

static int
expect_u32(const char* tag, uint32_t got, uint32_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %08X want %08X\n", tag, got, want);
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
expect_float_close(const char* tag, float got, float want, float epsilon) {
    float delta = got - want;
    if (delta < 0.0f) {
        delta = -delta;
    }
    if (delta > epsilon) {
        DSD_FPRINTF(stderr, "%s: got %.6f want %.6f\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_label(const char* tag, uint8_t message_type, const char* want) {
    const char* got = nxdn_message_type_label(message_type);
    if ((got == NULL) != (want == NULL)) {
        DSD_FPRINTF(stderr, "%s: got %s want %s\n", tag, got == NULL ? "(null)" : got, want == NULL ? "(null)" : want);
        return 1;
    }
    if (got != NULL && want != NULL && strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
all_sacch_segments_are(uint8_t value, const dsd_state* state) {
    for (size_t frame = 0U; frame < 4U; frame++) {
        if (state->nxdn_sacch_frame_segcrc[frame] != value) {
            return 0;
        }
        for (size_t bit = 0U; bit < 18U; bit++) {
            if (state->nxdn_sacch_frame_segment[frame][bit] != value) {
                return 0;
            }
        }
    }
    return 1;
}

static void
seed_call_state(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->floating_point = 1;
    opts->audio_gain = 2.5f;
    state->aout_gain = 9.0f;
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 5678U,
        .policy_target_id = 5678U,
        .ota_source_id = 1234U,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    state->nxdn_cipher_type = 1;
    state->keyloader = 1;
    state->R = 42;
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 0, sizeof(state->nxdn_sacch_frame_segcrc));
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 0, sizeof(state->nxdn_sacch_frame_segment));
    state->nxdn_confirmed = 1; // the release arrives on a confirmed transmission
}

static int
expect_call_reset(const char* label, const dsd_opts* opts, const dsd_state* state, int alias_calls, int key_cleared) {
    int rc = 0;
    dsd_call_snapshot call;
    rc |= expect_int(label, alias_calls, 1);
    rc |= expect_int("call-reset-canonical-present", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("call-reset-canonical-ended", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("call-reset-cipher-reset", state->nxdn_cipher_type, 0);
    rc |= expect_int("call-reset-r-state", state->R, key_cleared ? 0 : 42);
    rc |= expect_int("call-reset-sacch-reset", all_sacch_segments_are(1U, state), 1);
    // A call end never writes the gain readout, in either output format: the voice chain sets it (issues #653, #518).
    (void)opts;
    rc |= expect_float_close("call-reset-gain-kept", state->aout_gain, 9.0f, 1e-6f);
    return rc;
}

static int
test_message_type_reset_contract(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    seed_call_state(&opts, &state);
    g_alias_reset_calls = 0;

    nxdn_message_type(&opts, &state, 0x08U);
    rc |= expect_call_reset("tx-rel-alias-reset", &opts, &state, g_alias_reset_calls, 1);

    seed_call_state(&opts, &state);
    g_alias_reset_calls = 0;
    state.keyloader = 0;
    nxdn_message_type(&opts, &state, 0x11U);
    rc |= expect_call_reset("disc-alias-reset", &opts, &state, g_alias_reset_calls, 0);

    seed_call_state(&opts, &state);
    g_alias_reset_calls = 0;
    opts.floating_point = 0;
    nxdn_message_type(&opts, &state, 0xE8U);
    dsd_call_snapshot call;
    rc |= expect_int("b54-tx-rel-alias-reset", g_alias_reset_calls, 1);
    rc |= expect_int("b54-tx-rel-call-present", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("b54-tx-rel-call-ended", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("b54-tx-rel-cipher-reset", state.nxdn_cipher_type, 0);
    rc |= expect_int("b54-tx-rel-keyloader-r-reset", state.R, 0);
    rc |= expect_int("b54-tx-rel-sacch-reset", all_sacch_segments_are(1U, &state), 1);
    rc |= expect_float_close("b54-tx-rel-floating-point-off-keeps-gain", state.aout_gain, 9.0f, 1e-6f);

    seed_call_state(&opts, &state);
    g_alias_reset_calls = 0;

    nxdn_message_type(&opts, &state, 0x07U);
    rc |= expect_int("tx-rel-ex-no-alias-reset", g_alias_reset_calls, 0);
    rc |= expect_int("tx-rel-ex-call-present", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("tx-rel-ex-call-active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_u32("tx-rel-ex-target-kept", (uint32_t)call.ota_target_id, 5678U);
    rc |= expect_int("tx-rel-ex-r-kept", state.R, 42);
    rc |= expect_float_close("tx-rel-ex-gain-kept", state.aout_gain, 9.0f, 1e-6f);

    state.aout_gain = 7.0f;
    nxdn_message_type(&opts, &state, 0x10U);
    rc |= expect_float_close("idle-gain-kept", state.aout_gain, 7.0f, 1e-6f);
    rc |= expect_int("idle-no-alias-reset", g_alias_reset_calls, 0);
    rc |= expect_int("idle-call-present", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("idle-call-active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_u32("idle-target-kept", (uint32_t)call.ota_target_id, 5678U);
    rc |= expect_int("idle-cipher-kept", state.nxdn_cipher_type, 1);
    rc |= expect_int("idle-r-kept", state.R, 42);
    rc |= expect_int("idle-sacch-kept", all_sacch_segments_are(0U, &state), 1);

    dsd_state_ext_free_all(&state);
    return rc;
}

/* A release a non-superframe SACCH carried (6-bit CRC) on a transmission not yet confirmed ends nothing and resets
 * nothing; on a confirmed one it ends an NXDN call only, never another protocol's call on slot 0. */
static int
test_message_type_reset_needs_confirmation_and_an_nxdn_call(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    dsd_call_snapshot call;

    seed_call_state(&opts, &state);
    state.nxdn_confirmed = 0;
    g_alias_reset_calls = 0;
    nxdn_message_type(&opts, &state, 0x08U);
    rc |= expect_int("unconfirmed-tx-rel-no-alias-reset", g_alias_reset_calls, 0);
    rc |= expect_int("unconfirmed-tx-rel-call-present", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("unconfirmed-tx-rel-call-active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("unconfirmed-tx-rel-cipher-kept", state.nxdn_cipher_type, 1);
    rc |= expect_int("unconfirmed-tx-rel-r-kept", state.R, 42);
    rc |= expect_int("unconfirmed-tx-rel-sacch-kept", all_sacch_segments_are(0U, &state), 1);

    seed_call_state(&opts, &state);
    const dsd_call_observation p25 = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 101U,
        .policy_target_id = 101U,
        .ota_source_id = 3840U,
    };
    (void)dsd_call_state_observe(&state, &p25, DSD_CALL_BOUNDARY_BEGIN);
    nxdn_message_type(&opts, &state, 0x11U);
    rc |= expect_int("p25-call-present", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("p25-call-is-p25", DSD_SYNC_IS_P25P1(call.protocol), 1);
    rc |= expect_int("p25-call-stays-active", call.phase, DSD_CALL_PHASE_ACTIVE);

    dsd_state_ext_free_all(&state);
    return rc;
}

int
main(void) {
    int rc = 0;

    {
        static const uint8_t msg[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
        uint8_t bits[sizeof(msg) * 8];
        DSD_UNPACK_ARRAY_TO_BITS(msg, bits, (int)sizeof(msg));
        uint32_t crc = nxdn_crc32_bits(bits, sizeof(bits));
        rc |= expect_u32("crc-123456789", crc, 0x0376E6E7U);
    }

    {
        static const uint8_t msg[] = {'A', 'R', 'I', 'B', 'T', 'E', 'S', 'T'};
        uint8_t bits[sizeof(msg) * 8];
        DSD_UNPACK_ARRAY_TO_BITS(msg, bits, (int)sizeof(msg));
        uint32_t crc = nxdn_crc32_bits(bits, sizeof(bits));
        rc |= expect_u32("crc-aribtest", crc, 0x84201F67U);
    }

    rc |= expect_u32("crc-len0", nxdn_crc32_bits((uint8_t*)"ignored", 0U), 0xFFFFFFFFU);
    rc |= expect_u32("crc-null", nxdn_crc32_bits(NULL, 8U), 0xFFFFFFFFU);

    rc |= expect_label("label-head-dly", 0x0FU, " HEAD_DLY");
    rc |= expect_label("label-reg-comm", 0x23U, " REG_COMM");
    rc |= expect_label("label-auth-inq", 0x28U, " AUTH_INQ_REQ");
    rc |= expect_label("label-arib-vcall", 0xE1U, " VCALL_STD_B54");
    rc |= expect_label("label-arib-bearer", 0xE4U, " BEARER_HEADER");
    rc |= expect_label("label-dcr-vcall-silent", 0x81U, "");
    rc |= expect_label("label-dcr-tx-rel-silent", 0x88U, "");
    rc |= expect_label("label-dcr-idle-silent", 0x90U, "");
    rc |= expect_label("label-unknown", 0xFEU, NULL);
    rc |= test_message_type_reset_contract();
    rc |= test_message_type_reset_needs_confirmation_and_an_nxdn_call();

    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
