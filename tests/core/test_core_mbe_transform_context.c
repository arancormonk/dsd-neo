// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// or invalid-value negative vectors to exercise guarded behavior.
// NOLINTBEGIN(bugprone-implicit-widening-of-multiplication-result,bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-core.CallAndMessage,clang-analyzer-core.uninitialized.Assign)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/dsp/speech_agc.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <errno.h>
#include <math.h>
#include <mbelib-neo/mbelib.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/audio/voice_chain_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "mbe_result_context.h"
#include "test_support.h"

/* The owner a protocol's own decoder passes for a frame decoded under this synctype. A test of a borrowed decoder
   (YSF, scrambled dPMR) passes the borrower's protocol instead. */

/* The 16-bit sample the voice outputs stage for an int16-scale float: clamped, then rounded to nearest (issue #861). */
static short
voice_pcm16(float v) {
    v = v > 32767.0f ? 32767.0f : (v < -32768.0f ? -32768.0f : v);
    return (short)lrintf(v);
}

static dsd_voice_protocol
owner_of(int synctype) {
    if (DSD_SYNC_IS_DMR(synctype)) {
        return DSD_VOICE_PROTOCOL_DMR;
    }
    if (DSD_SYNC_IS_P25P1(synctype)) {
        return DSD_VOICE_PROTOCOL_P25P1;
    }
    if (DSD_SYNC_IS_P25P2(synctype)) {
        return DSD_VOICE_PROTOCOL_P25P2;
    }
    if (DSD_SYNC_IS_NXDN(synctype)) {
        return DSD_VOICE_PROTOCOL_NXDN;
    }
    if (DSD_SYNC_IS_DPMR(synctype)) {
        return DSD_VOICE_PROTOCOL_DPMR;
    }
    if (DSD_SYNC_IS_YSF(synctype)) {
        return DSD_VOICE_PROTOCOL_YSF;
    }
    if (DSD_SYNC_IS_DSTAR(synctype)) {
        return DSD_VOICE_PROTOCOL_DSTAR;
    }
    if (DSD_SYNC_IS_X2TDMA(synctype)) {
        return DSD_VOICE_PROTOCOL_X2TDMA;
    }
    if (DSD_SYNC_IS_PROVOICE(synctype)) {
        return DSD_VOICE_PROTOCOL_PROVOICE;
    }
    return DSD_VOICE_PROTOCOL_NONE;
}

/* These cases check synthesis, crypto and routing against mbelib's own output: unity gain (a setting below 0, which
   no user surface reaches, skips the speech level and its limiter) with the high-pass off leaves the voice chain every
   frame runs through (issue #653) a pass-through, whatever the options were before. The chain itself is
   CORE_VOICE_CHAIN's and CORE_VOICE_LEVEL's, and its place on each path the voice-chain cases below. */
static void
pass_through_voice_chain(dsd_opts* opts) {
    opts->audio_gain = -1.0f;
    opts->audio_gainR = -1.0f;
    opts->use_hpf_d = 0;
}

static int
expect_eq_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_eq_mem(const char* tag, const void* got, const void* want, size_t size) {
    if (memcmp(got, want, size) != 0) {
        DSD_FPRINTF(stderr, "%s: buffers differ\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_any_nonzero_u8(const char* tag, const uint8_t* got, size_t size) {
    for (size_t i = 0; i < size; i++) {
        if (got[i] != 0) {
            return 0;
        }
    }
    DSD_FPRINTF(stderr, "%s: buffer is all zero\n", tag);
    return 1;
}

static uint8_t
bit_from_byte_array(const uint8_t* bytes, size_t bit) {
    return (uint8_t)((bytes[bit / 8U] >> (7U - (bit % 8U))) & 1U);
}

static int
expect_bits_match(const char* tag, const uint8_t* got, const uint8_t* bytes, size_t bits) {
    for (size_t i = 0U; i < bits; i++) {
        uint8_t want = bit_from_byte_array(bytes, i);
        if (got[i] != want) {
            DSD_FPRINTF(stderr, "%s: bit %zu got %u want %u\n", tag, i, (unsigned)got[i], (unsigned)want);
            return 1;
        }
    }
    return 0;
}

static int
expect_bits_differ(const char* tag, const uint8_t* got, const uint8_t* bytes, size_t bits) {
    for (size_t i = 0U; i < bits; i++) {
        if (got[i] != bit_from_byte_array(bytes, i)) {
            return 0;
        }
    }
    DSD_FPRINTF(stderr, "%s: bits unexpectedly matched\n", tag);
    return 1;
}

static int
expect_flag(const char* tag, unsigned flags, unsigned flag, int want_set) {
    int got_set = (flags & flag) != 0u;
    if (got_set != want_set) {
        DSD_FPRINTF(stderr, "%s: flags 0x%X flag 0x%X got %d want %d\n", tag, flags, flag, got_set, want_set);
        return 1;
    }
    return 0;
}

static void
set_bits_zero(char bits[49]) {
    for (int i = 0; i < 49; i++) {
        bits[i] = 0;
    }
}

static void
copy_ambe49(char dst[49], const char src[49]) {
    for (int i = 0; i < 49; i++) {
        dst[i] = src[i];
    }
}

static void
copy_imbe88(char dst[88], const char src[88]) {
    for (int i = 0; i < 88; i++) {
        dst[i] = src[i];
    }
}

static const char k_p25p1_rc4_expected_imbe[88] = {
    1, 1, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 1,
    0, 1, 0, 1, 0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 0, 0, 1, 1, 0, 1, 1, 1,
    0, 1, 0, 0, 1, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 0, 0,
};

static const char k_p25p1_aes128_expected_imbe[88] = {
    0, 1, 1, 1, 0, 1, 0, 1, 0, 1, 1, 1, 1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0, 1, 0, 1,
    1, 1, 0, 1, 0, 0, 0, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1, 0, 1, 0, 0, 1, 1, 1,
    0, 1, 0, 0, 1, 1, 1, 0, 1, 1, 1, 0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1, 1, 0, 0, 1, 0, 1,
};

/* Capture-derived P25P1 teardown frame: FEC yields FC000... with 10 corrections. */
static const uint32_t k_p25p1_tail_erasure_rows[8] = {
    0x0A313EU, 0x20C3CFU, 0x44347CU, 0x1FA29DU, 0x235500U, 0x208200U, 0x3C2200U, 0x000000U,
};

/* Zero-correction D800... silence and an ordinary corrected speech frame. */
static const uint32_t k_p25p1_clean_silence_rows[8] = {
    0x04001BU, 0x7DA198U, 0x018ABDU, 0x6044CDU, 0x404400U, 0x729300U, 0x1B7800U, 0x000000U,
};

static const uint32_t k_p25p1_corrected_speech_rows[8] = {
    0x08596CU, 0x0885DBU, 0x16017EU, 0x733AC5U, 0x706D60U, 0x18C13FU, 0x56DD92U, 0x625FC9U,
};

/* FEC yields dense FCC33D... with 12 corrections, outside the narrow popcount gate. */
static const uint32_t k_p25p1_dense_fc_rows[8] = {
    0x01DA2FU, 0x0CC1C2U, 0x3A1639U, 0x4DCA44U, 0x1D50D3U, 0x3B2016U, 0x5E587DU, 0x303FB8U,
};

static const char k_dmr_rc4_left_expected_ambe[49] = {
    0, 0, 0, 0, 0, 1, 1, 0, 1, 0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0, 1,
    0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0, 0, 0, 1, 1, 0,
};

static const char k_dmr_rc4_right_expected_ambe[49] = {
    1, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1, 0, 0, 1,
    0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 1,
};

static void
pack_imbe88_to_bytes(char imbe_d[88], uint8_t packed[11]) {
    int bit_index = 0;
    for (int byte_index = 0; byte_index < 11; byte_index++) {
        packed[byte_index] = 0;
        for (int bit = 0; bit < 8; bit++) {
            packed[byte_index] = (uint8_t)((packed[byte_index] << 1) | (uint8_t)(imbe_d[bit_index] & 1));
            imbe_d[bit_index++] = 0;
        }
    }
}

static void
unpack_imbe88_from_bytes(char imbe_d[88], uint8_t packed[11]) {
    int bit_index = 0;
    for (int byte_index = 0; byte_index < 11; byte_index++) {
        for (int bit = 0; bit < 8; bit++) {
            imbe_d[bit_index++] = (char)((packed[byte_index] & 0x80U) >> 7);
            packed[byte_index] = (uint8_t)(packed[byte_index] << 1);
        }
    }
}

static void
load_expected_p25p1_key_slot0(const dsd_state* state, uint8_t aes_key[32]) {
    for (int i = 0; i < 8; i++) {
        aes_key[i + 0] = (uint8_t)((state->A1[0] >> (56 - (i * 8))) & 0xFFU);
        aes_key[i + 8] = (uint8_t)((state->A2[0] >> (56 - (i * 8))) & 0xFFU);
        aes_key[i + 16] = (uint8_t)((state->A3[0] >> (56 - (i * 8))) & 0xFFU);
        aes_key[i + 24] = (uint8_t)((state->A4[0] >> (56 - (i * 8))) & 0xFFU);
    }
}

static void
apply_expected_p25p1_aes128(dsd_state* state, char imbe_d[88]) {
    uint8_t cipher[11] = {0};
    uint8_t plain[11] = {0};
    uint8_t aes_key[32] = {0};

    load_expected_p25p1_key_slot0(state, aes_key);
    if (state->p25vc == 0) {
        state->octet_counter = 11 + 16;
        DSD_MEMSET(state->ks_octetL, 0, sizeof(state->ks_octetL));
        aes_ofb_keystream_output(state->aes_iv, aes_key, state->ks_octetL, DSD_AES_KEY_128, 14);
    }

    pack_imbe88_to_bytes(imbe_d, cipher);
    for (int i = 0; i < 11; i++) {
        plain[i] = cipher[i] ^ state->ks_octetL[state->octet_counter++];
    }
    unpack_imbe88_from_bytes(imbe_d, plain);
}

static void
apply_expected_nxdn_cipher1(dsd_state* state, char ambe_d[49]) {
    char cipher[49];

    if (state->nxdn_payload_mi == 0) {
        state->nxdn_payload_mi = state->R;
    }
    copy_ambe49(cipher, ambe_d);
    set_bits_zero(ambe_d);
    LFSRN(cipher, ambe_d, state);
}

static void
set_ambe2450_b0(char ambe_d[49], int b0) {
    ambe_d[0] = (char)((b0 >> 6) & 1);
    ambe_d[1] = (char)((b0 >> 5) & 1);
    ambe_d[2] = (char)((b0 >> 4) & 1);
    ambe_d[3] = (char)((b0 >> 3) & 1);
    ambe_d[37] = (char)((b0 >> 2) & 1);
    ambe_d[38] = (char)((b0 >> 1) & 1);
    ambe_d[39] = (char)((b0 >> 0) & 1);
}

static void store_expected_decode_status(int ret, int* errs, int* errs2, const mbe_process_result* result);

static int
prepare_active_ambe2450_fixture(char ambe_fr[4][24], char ambe_d[49], int* errs, int* errs2,
                                mbe_process_result* result) {
    for (int seed = 1; seed < 96; seed++) {
        DSD_MEMSET(ambe_fr, 0, 4 * 24 * sizeof(char));
        DSD_MEMSET(ambe_d, 0, 49 * sizeof(char));
        ambe_fr[(seed + 0) % 4][(seed * 5 + 3) % 24] = 1;
        ambe_fr[(seed + 1) % 4][(seed * 7 + 11) % 24] = 1;
        ambe_fr[(seed + 2) % 4][(seed * 13 + 17) % 24] = 1;
        ambe_fr[(seed + 3) % 4][(seed * 19 + 23) % 24] = 1;

        *errs = -1;
        *errs2 = -1;
        int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, result);
        store_expected_decode_status(ret, errs, errs2, result);
        if (ret >= 0 && dmr_ambe49_should_skip_crypto(ambe_d) == 0) {
            return 0;
        }
    }
    return -1;
}

static void
init_result(mbe_process_result* result, int total_errors, int c0_errors, unsigned flags) {
    mbe_initProcessResult(result);
    result->total_errors = total_errors;
    result->flags = flags;
    result->c0_errors = c0_errors;
    result->protected_errors = total_errors - c0_errors;
}

static void
init_imbe_result(mbe_process_result* result, int total_errors, int c0_errors, int c4_errors, unsigned flags) {
    mbe_initProcessResult(result);
    result->total_errors = total_errors;
    result->flags = flags;
    result->c0_errors = c0_errors;
    result->c4_errors = c4_errors;
    result->protected_errors = total_errors - c0_errors;
}

static int
stored_errs_from_result(const mbe_process_result* result) {
    return ((result->flags & MBE_PROCESS_FLAG_C0_VALID) != 0u) ? result->c0_errors : result->total_errors;
}

static void
store_expected_decode_status(int ret, int* errs, int* errs2, const mbe_process_result* result) {
    if (ret < 0) {
        *errs = 0;
        *errs2 = 0;
        return;
    }
    *errs = stored_errs_from_result(result);
    *errs2 = result->total_errors;
}

static void
store_expected_process_status(int ret, float audio[160], int* errs, int* errs2, char* err_str, size_t err_str_size,
                              const mbe_process_result* result) {
    if (ret < 0) {
        mbe_synthesizeSilencef(audio);
        *errs = 0;
        *errs2 = 0;
        err_str[0] = '\0';
        return;
    }
    dsd_mbe_float_to_pcm16_scale(audio);
    store_expected_decode_status(ret, errs, errs2, result);
    mbe_formatProcessResult(err_str, err_str_size, result);
}

static int
result_has_marker(const mbe_process_result* result, char marker) {
    char status[96];
    mbe_formatProcessResult(status, sizeof(status), result);
    return strchr(status, marker) != NULL;
}

static int
test_keyring_tracks_aes_segment_metadata(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const int slot0_zero_key = 0x1200;
    const int slot1_zero_key = 0x1300;
    const int slot1_fallback_key = 0x1400;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.payload_keyid = slot0_zero_key;
    state.rkey_array_loaded[slot0_zero_key] = 1U;
    state.rkey_array_loaded[slot0_zero_key + 0x101] = 1U;
    state.rkey_array_loaded[slot0_zero_key + 0x201] = 1U;
    state.rkey_array_loaded[slot0_zero_key + 0x301] = 1U;

    keyring_activate_slot(&opts, &state, state.currentslot);

    rc |= expect_eq_int("keyring-slot0-zero-base", (int)state.R, 0);
    rc |= expect_eq_int("keyring-slot0-zero-a1", (int)state.A1[0], 0);
    rc |= expect_eq_int("keyring-slot0-zero-a2", (int)state.A2[0], 0);
    rc |= expect_eq_int("keyring-slot0-zero-a3", (int)state.A3[0], 0);
    rc |= expect_eq_int("keyring-slot0-zero-a4", (int)state.A4[0], 0);
    rc |= expect_eq_int("keyring-slot0-zero-present-count", state.aes_key_segments[0], 4);
    /* Imported, so present: an all-zero key is a key, as the same value entered directly is. */
    rc |= expect_eq_int("keyring-slot0-zero-loaded", state.aes_key_loaded[0], 1);
    rc |= expect_eq_int("keyring-slot0-zero-scalar-present", state.scalar_key_present[0], 1);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    state.payload_keyidR = slot1_zero_key;
    state.rkey_array_loaded[slot1_zero_key] = 1U;
    state.rkey_array_loaded[slot1_zero_key + 0x101] = 1U;
    state.rkey_array_loaded[slot1_zero_key + 0x201] = 1U;
    state.rkey_array_loaded[slot1_zero_key + 0x301] = 1U;

    keyring_activate_slot(&opts, &state, state.currentslot);

    rc |= expect_eq_int("keyring-slot1-zero-base", (int)state.RR, 0);
    rc |= expect_eq_int("keyring-slot1-zero-a1", (int)state.A1[1], 0);
    rc |= expect_eq_int("keyring-slot1-zero-a2", (int)state.A2[1], 0);
    rc |= expect_eq_int("keyring-slot1-zero-a3", (int)state.A3[1], 0);
    rc |= expect_eq_int("keyring-slot1-zero-a4", (int)state.A4[1], 0);
    rc |= expect_eq_int("keyring-slot1-zero-present-count", state.aes_key_segments[1], 4);
    /* Imported, so present: an all-zero key is a key, as the same value entered directly is. */
    rc |= expect_eq_int("keyring-slot1-zero-loaded", state.aes_key_loaded[1], 1);
    rc |= expect_eq_int("keyring-slot1-zero-scalar-present", state.scalar_key_present[1], 1);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    state.payload_keyidR = slot1_fallback_key;
    state.rkey_array[slot1_fallback_key + 0x101] = 0x111ULL;
    state.rkey_array[slot1_fallback_key + 0x301] = 0x222ULL;

    keyring_activate_slot(&opts, &state, state.currentslot);

    rc |= expect_eq_int("keyring-slot1-fallback-base", (int)state.RR, 0);
    rc |= expect_eq_int("keyring-slot1-fallback-a1", (int)state.A1[1], 0);
    rc |= expect_eq_int("keyring-slot1-fallback-a2", (int)state.A2[1], 0x111);
    rc |= expect_eq_int("keyring-slot1-fallback-a3", (int)state.A3[1], 0);
    rc |= expect_eq_int("keyring-slot1-fallback-a4", (int)state.A4[1], 0x222);
    /* The key's width is its leading present cells: with the ID's own cell empty, the cells at +0x101 and +0x301 are
     * other IDs' keys aliased onto it, so the key ID holds no AES key at all. */
    rc |= expect_eq_int("keyring-slot1-fallback-width", state.aes_key_segments[1], 0);
    rc |= expect_eq_int("keyring-slot1-fallback-not-loaded", state.aes_key_loaded[1], 0);
    /* Neither imported nor non-zero at the scalar cell: absent. */
    rc |= expect_eq_int("keyring-slot1-fallback-scalar-absent", state.scalar_key_present[1], 0);

    /* Nothing imported for the key id at all: still absent. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.payload_keyid = slot0_zero_key;
    state.scalar_key_present[0] = 1U;
    keyring_activate_slot(&opts, &state, state.currentslot);
    rc |= expect_eq_int("keyring-absent-not-loaded", state.aes_key_loaded[0], 0);
    rc |= expect_eq_int("keyring-absent-no-segments", state.aes_key_segments[0], 0);
    rc |= expect_eq_int("keyring-absent-scalar-cleared", state.scalar_key_present[0], 0);

    return rc;
}

static int
test_null_result_is_safe(void) {
    return expect_eq_int("null-imbe-result", dsd_mbe_strip_imbe_context_if_changed(NULL, NULL, NULL), 0);
}

static int
test_imbe_unchanged_preserves_c0_c4_context(void) {
    int rc = 0;
    char before[88] = {0};
    char after[88] = {0};
    mbe_process_result result;

    before[3] = 1;
    before[47] = 1;
    before[86] = 1;
    copy_imbe88(after, before);
    init_imbe_result(&result, 9, 2, 3,
                     MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_C4_VALID | MBE_PROCESS_FLAG_SOFT_INPUT
                         | MBE_PROCESS_FLAG_REPEAT);

    rc |= expect_eq_int("imbe-unchanged-return", dsd_mbe_strip_imbe_context_if_changed(before, after, &result), 0);
    rc |= expect_flag("imbe-unchanged-c0", result.flags, MBE_PROCESS_FLAG_C0_VALID, 1);
    rc |= expect_flag("imbe-unchanged-c4", result.flags, MBE_PROCESS_FLAG_C4_VALID, 1);
    rc |= expect_flag("imbe-unchanged-soft", result.flags, MBE_PROCESS_FLAG_SOFT_INPUT, 1);
    rc |= expect_flag("imbe-unchanged-repeat", result.flags, MBE_PROCESS_FLAG_REPEAT, 1);
    rc |= expect_eq_int("imbe-unchanged-c0-errors", result.c0_errors, 2);
    rc |= expect_eq_int("imbe-unchanged-c4-errors", result.c4_errors, 3);
    rc |= expect_eq_int("imbe-unchanged-protected", result.protected_errors, 7);
    rc |= expect_eq_int("imbe-unchanged-total", result.total_errors, 9);

    return rc;
}

static int
test_imbe_changed_strips_c0_c4_context(void) {
    int rc = 0;
    char before[88] = {0};
    char after[88] = {0};
    mbe_process_result result;

    before[5] = 1;
    before[40] = 1;
    copy_imbe88(after, before);
    after[87] ^= 1;
    init_imbe_result(&result, 11, 4, 2,
                     MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_C4_VALID | MBE_PROCESS_FLAG_SOFT_INPUT
                         | MBE_PROCESS_FLAG_TONE | MBE_PROCESS_FLAG_MUTE);

    rc |= expect_eq_int("imbe-changed-return", dsd_mbe_strip_imbe_context_if_changed(before, after, &result), 1);
    rc |= expect_flag("imbe-changed-c0", result.flags, MBE_PROCESS_FLAG_C0_VALID, 0);
    rc |= expect_flag("imbe-changed-c4", result.flags, MBE_PROCESS_FLAG_C4_VALID, 0);
    rc |= expect_flag("imbe-changed-soft", result.flags, MBE_PROCESS_FLAG_SOFT_INPUT, 1);
    rc |= expect_flag("imbe-changed-tone", result.flags, MBE_PROCESS_FLAG_TONE, 1);
    rc |= expect_flag("imbe-changed-mute", result.flags, MBE_PROCESS_FLAG_MUTE, 1);
    rc |= expect_eq_int("imbe-changed-c0-errors", result.c0_errors, 0);
    rc |= expect_eq_int("imbe-changed-c4-errors", result.c4_errors, 0);
    rc |= expect_eq_int("imbe-changed-protected", result.protected_errors, 11);
    rc |= expect_eq_int("imbe-changed-total", result.total_errors, 11);

    return rc;
}

static int
process_ambe2450(char ambe_d[49], mbe_process_result* result) {
    float out[160] = {0};
    mbe_parms cur = {0};
    mbe_parms prev = {0};
    mbe_parms prev_enhanced = {0};

    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    return mbe_processAmbe2450Dataf(out, result, ambe_d, &cur, &prev, &prev_enhanced);
}

/* A keystream or scrambler changes AMBE 2450 parameter bits but not the errors the channel decoder corrected, so the
   frame keeps its C0 context: with mbelib-neo 2.5's counts (parity bits included) a corrected frame totals 4 errors
   from a single C0 and three C1 bit errors, and it repeats only without that context. */
static int
test_transformed_frame_keeps_c0_repeat_rule(void) {
    int rc = 0;
    char ambe_d[49];
    mbe_process_result c0_result;
    mbe_process_result fallback_result;

    set_bits_zero(ambe_d);
    set_ambe2450_b0(ambe_d, 0);
    ambe_d[4] ^= 1;

    init_result(&c0_result, 4, 1, MBE_PROCESS_FLAG_C0_VALID);
    rc |= expect_eq_int("c0-process", process_ambe2450(ambe_d, &c0_result) < 0, 0);
    rc |= expect_eq_int("c0-no-repeat", result_has_marker(&c0_result, 'R'), 0);

    init_result(&fallback_result, 4, 0, 0U);
    rc |= expect_eq_int("fallback-process", process_ambe2450(ambe_d, &fallback_result) < 0, 0);
    rc |= expect_eq_int("fallback-repeat", result_has_marker(&fallback_result, 'R'), 1);

    return rc;
}

/* processX2TDMAvoice() tells the vocoder each timeslot's encryption before a burst's frames decode; until it does, an
   X2-TDMA frame is muted. These cases feed X2 frames straight to the vocoder, as frames of a superframe judged clear. */
static void
x2_slots_judged_clear(dsd_state* state) {
    state->x2tdma_slot_crypto[0] = DSD_X2TDMA_CRYPTO_CLEAR;
    state->x2tdma_slot_crypto[1] = DSD_X2TDMA_CRYPTO_CLEAR;
}

static void
init_mbe_state(dsd_state* state, mbe_parms* cur, mbe_parms* prev, mbe_parms* prev_enhanced, mbe_parms* cur2,
               mbe_parms* prev2, mbe_parms* prev_enhanced2) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    mbe_initMbeParms(cur, prev, prev_enhanced);
    mbe_initMbeParms(cur2, prev2, prev_enhanced2);
    state->cur_mp = cur;
    state->prev_mp = prev;
    state->prev_mp_enhanced = prev_enhanced;
    state->cur_mp2 = cur2;
    state->prev_mp2 = prev2;
    state->prev_mp_enhanced2 = prev_enhanced2;
    /* The gain stage (dsd_voice_chain_run()) runs in both output formats (issue #652): give it its output
       buffers, and unity gain so a staged frame is the decoded frame (with opts->audio_gain/R 1, a fixed gain). */
    static short out_l[100 + (160 * 256)];
    static short out_r[100 + (160 * 256)];
    state->audio_out_buf = out_l;
    state->audio_out_buf_p = out_l + 100;
    state->audio_out_bufR = out_r;
    state->audio_out_buf_pR = out_r + 100;
    x2_slots_judged_clear(state);
}

static int
create_playback_temp(char* path, size_t path_size, const char* prefix) {
    int n = DSD_SNPRINTF(path, path_size, "./%s_XXXXXX", prefix);
    if (n < 0 || (size_t)n >= path_size) {
        return -1;
    }
    return dsd_mkstemp(path);
}

static int
read_test_text_file(const char* path, char* buf, size_t buf_size) {
    if (!path || !buf || buf_size == 0U) {
        return 1;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return 1;
    }
    size_t n = fread(buf, 1U, buf_size - 1U, fp);
    if (n == 0U && ferror(fp)) {
        fclose(fp);
        return 1;
    }
    buf[n] = '\0';
    fclose(fp);
    return 0;
}

static void
load_imbe7200_rows(const uint32_t rows[8], char frame[8][23]) {
    for (int row = 0; row < 8; row++) {
        for (int bit = 0; bit < 23; bit++) {
            frame[row][bit] = (char)((rows[row] >> (22 - bit)) & 1U);
        }
    }
}

static void
load_imbe7200_soft_rows(const uint32_t rows[8], dsd_vocoder_soft_bit frame[8][23]) {
    for (int row = 0; row < 8; row++) {
        for (int bit = 0; bit < 23; bit++) {
            frame[row][bit].bit = (uint8_t)((rows[row] >> (22 - bit)) & 1U);
            frame[row][bit].reliability = 255U;
        }
    }
}

static SNDFILE*
create_wav_temp(char* path, size_t path_size, const char* prefix) {
    int fd = create_playback_temp(path, path_size, prefix);
    if (fd < 0) {
        return NULL;
    }
    dsd_close(fd);

    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = 8000;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* wav = sf_open(path, SFM_WRITE, &info);
    if (wav == NULL) {
        (void)remove(path);
    }
    return wav;
}

static int
create_mbe_playback_file(char* path, size_t path_size, const char cookie[4],
                         void (*save_fn)(dsd_opts*, const dsd_state*, const char*), const char* bits, int errs2,
                         const char* prefix) {
    int fd = create_playback_temp(path, path_size, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_mkstemp failed: %s\n", strerror(errno));
        return 1;
    }
    FILE* f = dsd_test_fdopen(fd, "wb");
    if (!f) {
        DSD_FPRINTF(stderr, "fdopen failed: %s\n", strerror(errno));
        dsd_close(fd);
        (void)remove(path);
        return 1;
    }

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    DSD_MEMSET(&state, 0, sizeof(state));
    state.errs = errs2;
    state.errs2 = errs2;
    opts.mbe_out_f = f;

    int rc = 0;
    if (fwrite(cookie, 1, 4, f) != 4) {
        DSD_FPRINTF(stderr, "fwrite cookie failed: %s\n", strerror(errno));
        rc = 1;
    } else {
        save_fn(&opts, &state, bits);
        rc |= expect_eq_int("mbe-playback-fixture-flush", fflush(f), 0);
    }

    fclose(f);
    opts.mbe_out_f = NULL;
    if (rc != 0) {
        (void)remove(path);
    }
    return rc;
}

static int
test_play_mbe_files_processes_imbe_ambe_and_dstar_records(void) {
    int rc = 0;
    char imbe_path[1024];
    char amb_path[1024];
    char dmb_path[1024];
    char imbe_bits[88] = {0};
    char ambe_bits[49] = {0};

    for (int i = 0; i < 88; i++) {
        imbe_bits[i] = (char)(((i * 5) + 1) & 1);
    }
    for (int i = 0; i < 49; i++) {
        ambe_bits[i] = (char)(((i * 7) + 3) & 1);
    }

    rc |= create_mbe_playback_file(imbe_path, sizeof imbe_path, ".imb", saveImbe4400Data, imbe_bits, 0x12,
                                   "mbe_play_imb");
    rc |=
        create_mbe_playback_file(amb_path, sizeof amb_path, ".amb", saveAmbe2450Data, ambe_bits, 0x23, "mbe_play_amb");
    rc |=
        create_mbe_playback_file(dmb_path, sizeof dmb_path, ".dmb", saveAmbe2450Data, ambe_bits, 0x34, "mbe_play_dmb");
    if (rc != 0) {
        return rc;
    }

    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.optind = 1;
    state.synctype = DSD_SYNC_P25P1_POS;

    char* imbe_argv[] = {"dsd-neo", imbe_path};
    playMbeFiles(&opts, &state, 2, imbe_argv);

    rc |= expect_eq_int("play-imbe-file-closed", opts.mbe_in_f == NULL, 1);
    rc |= expect_eq_int("play-imbe-type", state.mbe_file_type, 0);
    rc |= expect_eq_int("play-imbe-path", strcmp(opts.mbe_in_file, imbe_path), 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.optind = 1;

    char* amb_argv[] = {"dsd-neo", amb_path};
    playMbeFiles(&opts, &state, 2, amb_argv);

    rc |= expect_eq_int("play-amb-file-closed", opts.mbe_in_f == NULL, 1);
    rc |= expect_eq_int("play-amb-type", state.mbe_file_type, 1);
    rc |= expect_eq_int("play-amb-path", strcmp(opts.mbe_in_file, amb_path), 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.optind = 1;

    char* dmb_argv[] = {"dsd-neo", dmb_path};
    playMbeFiles(&opts, &state, 2, dmb_argv);

    rc |= expect_eq_int("play-dmb-file-closed", opts.mbe_in_f == NULL, 1);
    rc |= expect_eq_int("play-dmb-type", state.mbe_file_type, 2);
    rc |= expect_eq_int("play-dmb-path", strcmp(opts.mbe_in_file, dmb_path), 0);

    (void)remove(imbe_path);
    (void)remove(amb_path);
    (void)remove(dmb_path);
    return rc;
}

/* Replay @p count records of @p bits whose error byte is @p err from a file of @p cookie; returns the last frame's
   status markers in @p status. */
static int
replay_ambe_records(const char cookie[4], int count, const char* bits, unsigned char err, char* status,
                    size_t status_size, int want_type) {
    char path[1024];
    int fd = create_playback_temp(path, sizeof path, "mbe_play_amb_err");
    if (fd < 0) {
        return 1;
    }
    FILE* f = dsd_test_fdopen(fd, "wb");
    if (!f) {
        dsd_close(fd);
        (void)remove(path);
        return 1;
    }
    unsigned char record[8] = {err, 0, 0, 0, 0, 0, 0, (unsigned char)(bits[48] & 1)};
    for (int i = 0; i < 48; i++) {
        record[1 + (i / 8)] |= (unsigned char)((bits[i] & 1) << (7 - (i % 8)));
    }
    int rc = fwrite(cookie, 1, 4, f) == 4 ? 0 : 1;
    for (int i = 0; i < count && rc == 0; i++) {
        rc = fwrite(record, 1, sizeof record, f) == sizeof record ? 0 : 1;
    }
    rc |= fclose(f) != 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.optind = 1;
    char* argv[] = {"dsd-neo", path};
    playMbeFiles(&opts, &state, 2, argv);
    rc |= expect_eq_int("ambe-record-type", state.mbe_file_type, want_type);
    DSD_SNPRINTF(status, status_size, "%s", state.err_str);
    (void)remove(path);
    return rc;
}

/* A record dsd-neo writes packs the frame's C0 and total error counts behind DSD_MBE_AMB_ERR_FLAG, and replay restores
   the C0 count as C0 context, so a replayed frame repeats as it did live: a verified tone frame with 4 (uncorrectable)
   C0 errors repeats. A byte without the flag (older captures, other tools) is a total and keeps mbelib's no-context
   rule, which plays a verified tone with fewer than 6 errors in all. */
static int
test_play_amb_record_repeats_as_live(void) {
    int rc = 0;
    char tone_bits[49] = {0};
    for (int i = 0; i < 6; i++) {
        tone_bits[i] = 1; /* the tone identifier (TIA-102.BABA-1 7) */
    }
    for (int i = 0; i < 8; i++) {
        tone_bits[12 + i] = (char)((18 >> (7 - i)) & 1); /* tone ID 18 in U1[0..7] */
    }
    char status[96];
    rc |= replay_ambe_records(".amb", 1, tone_bits,
                              (unsigned char)(DSD_MBE_AMB_ERR_FLAG | (4U << DSD_MBE_AMB_ERR_C0_SHIFT) | 4U), status,
                              sizeof status, 1);
    rc |= expect_eq_int("amb-c0-tone-repeats", strchr(status, 'R') != NULL, 1);
    rc |= replay_ambe_records(".amb", 1, tone_bits, 4U, status, sizeof status, 1);
    rc |= expect_eq_int("amb-legacy-tone-plays", strchr(status, 'R') != NULL, 0);
    return rc;
}

/* D-STAR voice is decoded with soft decisions, under which mbelib does not mute AMBE 2400 on its error rate, so a long
   .dmb run of corrected frames (3 errors each) replays unmuted, as it played live. */
static int
test_play_dmb_records_as_soft_input(void) {
    char voice_bits[49] = {0};
    for (int i = 0; i < 49; i++) {
        voice_bits[i] = (char)(((i * 7) + 3) & 1);
    }
    char status[96];
    int rc = replay_ambe_records(".dmb", 40, voice_bits, 3U, status, sizeof status, 2);
    rc |= expect_eq_int("dmb-soft-not-muted", strchr(status, 'M') != NULL, 0);
    return rc;
}

/* Issue #652: -r playback under float output (-y) played through its own float mixer, which wrote no static WAV: a -w
 * recording of a replayed .imb held only its header. Playback goes through the one gain stage and the mono mixer in
 * either output format now, so the static WAV holds the same samples. */
static int
test_play_mbe_files_records_the_static_wav_in_either_format(void) {
    char imbe_path[1024];
    char imbe_bits[88] = {0};
    for (int i = 0; i < 88; i++) {
        imbe_bits[i] = (char)(((i * 5) + 1) & 1);
    }
    // No stored errors, so the frame synthesizes audible voice rather than an erasure's silence.
    int rc = create_mbe_playback_file(imbe_path, sizeof imbe_path, ".imb", saveImbe4400Data, imbe_bits, 0,
                                      "mbe_play_wav_formats");
    if (rc != 0) {
        return rc;
    }
    static short recorded[2][4096];
    sf_count_t frames[2] = {0, 0};
    for (int floating = 0; floating < 2; floating++) {
        char wav_path[1024];
        SNDFILE* wav = create_wav_temp(wav_path, sizeof wav_path, "mbe_play_wav_formats_wav");
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        if (!wav || !opts || !state) {
            if (wav) {
                sf_close(wav);
                (void)remove(wav_path);
            }
            free(opts);
            free(state);
            (void)remove(imbe_path);
            return 1;
        }
        initOpts(opts);
        initState(state);
        opts->audio_out = 0;
        opts->slot1_on = 1;
        opts->floating_point = floating;
        opts->wav_out_f = wav;
        opts->static_wav_file = 1;
        // The two formats are compared on the gain stage alone.
        opts->use_hpf_d = 0;
        state->optind = 1;

        char* argv[] = {"dsd-neo", imbe_path};
        playMbeFiles(opts, state, 2, argv);

        sf_close(wav);
        opts->wav_out_f = NULL;
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof(info));
        SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
        if (written) {
            frames[floating] = sf_read_short(written, recorded[floating], 4096);
            sf_close(written);
        }
        freeState(state);
        free(state);
        free(opts);
        (void)remove(wav_path);
    }
    int audible = 0;
    for (sf_count_t i = 0; i < frames[0]; i++) {
        audible |= recorded[0][i] != 0;
    }
    rc |= expect_eq_int("-r static wav records the frame in 16-bit output", frames[0] > 0, 1);
    rc |= expect_eq_int("-r static wav holds audible samples", audible, 1);
    rc |= expect_eq_int("-r static wav records the frame under -y", frames[1] > 0, 1);
    rc |= expect_eq_int("-r static wav: same length in both formats", (int)frames[1], (int)frames[0]);
    if (frames[0] > 0 && frames[0] == frames[1]) {
        rc |= expect_eq_mem("-r static wav: same samples in both formats", recorded[1], recorded[0],
                            (size_t)frames[0] * sizeof(short));
    }
    (void)remove(imbe_path);
    return rc;
}

/* Each file replays its own traffic. An SDRTrunk JSON export leaves its last
 * call open at EOF; a raw .imb that follows carries no identity, so the
 * talkgroup gate must not judge it on that call and mute it. */
static int
test_play_mbe_files_does_not_carry_call_identity_across_files(void) {
    char imbe_path[1024];
    char wav_path[1024];
    char imbe_bits[88] = {0};
    for (int i = 0; i < 88; i++) {
        imbe_bits[i] = (char)(((i * 5) + 1) & 1);
    }
    int rc = create_mbe_playback_file(imbe_path, sizeof imbe_path, ".imb", saveImbe4400Data, imbe_bits, 0x12,
                                      "mbe_play_carry");
    if (rc != 0) {
        return rc;
    }
    SNDFILE* wav = create_wav_temp(wav_path, sizeof wav_path, "mbe_play_carry_wav");
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!wav || !opts || !state) {
        if (wav) {
            sf_close(wav);
            (void)remove(wav_path);
        }
        free(opts);
        free(state);
        (void)remove(imbe_path);
        return 1;
    }
    initOpts(opts);
    initState(state);
    opts->audio_out = 0;
    opts->slot1_on = 1;
    opts->floating_point = 0;
    opts->wav_out_f = wav;
    opts->static_wav_file = 1;
    state->optind = 1;
    // A P25 JSON export leaves its protocol and an unclassified live crypto state behind.
    state->synctype = DSD_SYNC_P25P1_POS;
    state->lastsynctype = DSD_SYNC_P25P1_POS;
    rc |= expect_eq_int("carry blocked talkgroup row", dsd_tg_policy_set_mode(state, 123, 123, "B"), 0);
    const dsd_call_observation previous_file_call = {.protocol = DSD_SYNC_P25P1_POS,
                                                     .slot = 0U,
                                                     .kind = DSD_CALL_KIND_GROUP_VOICE,
                                                     .ota_target_id = 123U,
                                                     .policy_target_id = 123U,
                                                     .ota_source_id = 1U};
    rc |= expect_eq_int("carry previous file call open",
                        dsd_call_state_observe(state, &previous_file_call, DSD_CALL_BOUNDARY_BEGIN), 1);

    char* argv[] = {"dsd-neo", imbe_path};
    playMbeFiles(opts, state, 2, argv);

    dsd_call_snapshot call;
    rc |= expect_eq_int("carry previous file call ended",
                        dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE, 0);
    sf_close(wav);
    opts->wav_out_f = NULL;
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
    rc |= expect_eq_int("carry raw file audible in static wav", written != NULL && info.frames > 0, 1);
    if (written) {
        sf_close(written);
    }

    freeState(state);
    free(state);
    free(opts);
    (void)remove(imbe_path);
    (void)remove(wav_path);
    return rc;
}

static void
fill_imbe7200_soft_frame(dsd_vocoder_soft_bit frame[8][23]) {
    for (int row = 0; row < 8; row++) {
        for (int bit = 0; bit < 23; bit++) {
            frame[row][bit].bit = (uint8_t)(((row * 7) + bit) & 1);
            frame[row][bit].reliability = (uint8_t)(80 + ((row + bit) % 40));
        }
    }
}

static void
fill_ambe2450_soft_frame(dsd_vocoder_soft_bit frame[4][24]) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            frame[row][bit].bit = (uint8_t)(((row * 5) + bit + 1) & 1);
            frame[row][bit].reliability = (uint8_t)(90 + ((row * 3 + bit) % 50));
        }
    }
}

static void
copy_imbe7200_soft_to_mbelib(const dsd_vocoder_soft_bit src[8][23], mbe_soft_bit dst[8][23]) {
    for (int row = 0; row < 8; row++) {
        for (int bit = 0; bit < 23; bit++) {
            dst[row][bit].bit = src[row][bit].bit;
            dst[row][bit].reliability = src[row][bit].reliability;
        }
    }
}

static void
copy_ambe2450_soft_to_mbelib(const dsd_vocoder_soft_bit src[4][24], mbe_soft_bit dst[4][24]) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            dst[row][bit].bit = src[row][bit].bit;
            dst[row][bit].reliability = src[row][bit].reliability;
        }
    }
}

static int
test_process_mbe_frame_p25p1_suppresses_tail_erasure_hard(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    float silence[160] = {0};
    uint8_t history_before[64];
    mbe_parms cur_before;
    mbe_parms prev_before;
    mbe_parms prev_enhanced_before;
    char log_path[1024];
    char log_text[2048];

    int log_fd = create_playback_temp(log_path, sizeof(log_path), "p25p1_tail_erasure_log");
    FILE* mbe_out = tmpfile();
    if (log_fd < 0 || mbe_out == NULL) {
        if (log_fd >= 0) {
            dsd_close(log_fd);
            (void)remove(log_path);
        }
        if (mbe_out) {
            fclose(mbe_out);
        }
        return 1;
    }
    dsd_close(log_fd);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.mbe_out_f = mbe_out;
    DSD_SNPRINTF(opts.frame_log_file, sizeof(opts.frame_log_file), "%s", log_path);
    opts.frame_log_file[sizeof(opts.frame_log_file) - 1U] = '\0';
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25vc = 4;
    state.debug_audio_errors = 9U;
    state.errs = 31;
    state.errs2 = 32;
    DSD_SNPRINTF(state.err_str, sizeof(state.err_str), "%s", "stale");
    // Seed an existing call's samples: the first voice frame of a new epoch
    // intentionally resets the ring, while tail suppression must preserve it.
    dsd_call_observation call = {0};
    call.protocol = state.synctype;
    call.kind = DSD_CALL_KIND_VOICE;
    (void)dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN);
    state.p25_p1_voice_err_hist_count = 2;
    state.p25_p1_voice_err_hist_len = 4;
    state.p25_p1_voice_err_hist_pos = 2;
    state.p25_p1_voice_err_hist_sum = 7U;
    state.p25_p1_voice_err_hist[0] = 3U;
    state.p25_p1_voice_err_hist[1] = 4U;
    DSD_MEMSET(state.audio_out_temp_buf, 0x5A, sizeof(state.audio_out_temp_buf));
    DSD_MEMCPY(history_before, state.p25_p1_voice_err_hist, sizeof(history_before));
    DSD_MEMCPY(&cur_before, &cur, sizeof(cur_before));
    DSD_MEMCPY(&prev_before, &prev, sizeof(prev_before));
    DSD_MEMCPY(&prev_enhanced_before, &prev_enhanced, sizeof(prev_enhanced_before));
    load_imbe7200_rows(k_p25p1_tail_erasure_rows, imbe_fr);

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);

    rc |= expect_eq_mem("p25p1-tail-hard silence", state.audio_out_temp_buf, silence, sizeof(silence));
    rc |= expect_eq_mem("p25p1-tail-hard current history", &cur, &cur_before, sizeof(cur));
    rc |= expect_eq_mem("p25p1-tail-hard previous history", &prev, &prev_before, sizeof(prev));
    rc |=
        expect_eq_mem("p25p1-tail-hard enhanced history", &prev_enhanced, &prev_enhanced_before, sizeof(prev_enhanced));
    rc |= expect_eq_mem("p25p1-tail-hard rolling history", state.p25_p1_voice_err_hist, history_before,
                        sizeof(history_before));
    rc |= expect_eq_int("p25p1-tail-hard history count", state.p25_p1_voice_err_hist_count, 2);
    rc |= expect_eq_int("p25p1-tail-hard history position", state.p25_p1_voice_err_hist_pos, 2);
    rc |= expect_eq_int("p25p1-tail-hard history sum", (int)state.p25_p1_voice_err_hist_sum, 7);
    rc |= expect_eq_int("p25p1-tail-hard errs", state.errs, 0);
    rc |= expect_eq_int("p25p1-tail-hard errs2", state.errs2, 0);
    rc |= expect_eq_int("p25p1-tail-hard status", state.err_str[0], '\0');
    rc |= expect_eq_int("p25p1-tail-hard vc", state.p25vc, 5);
    rc |= expect_eq_int("p25p1-tail-hard legacy errors", (int)state.debug_audio_errors, 9);
    rc |= expect_eq_int("p25p1-tail-hard accepted", (int)state.p25_p1_accepted_frames, 0);
    rc |= expect_eq_int("p25p1-tail-hard suppressed", (int)state.p25_p1_suppressed_tail_frames, 1);
    rc |= expect_eq_int("p25p1-tail-hard excluded", (int)state.p25_p1_excluded_tail_corrections, 10);

    rc |= expect_eq_int("p25p1-tail-hard mbe flush", fflush(mbe_out), 0);
    rc |= expect_eq_int("p25p1-tail-hard mbe seek", fseek(mbe_out, 0, SEEK_END), 0);
    rc |= expect_eq_int("p25p1-tail-hard mbe empty", (int)ftell(mbe_out), 0);
    fclose(mbe_out);
    opts.mbe_out_f = NULL;

    dsd_frame_log_close(&opts);
    if (read_test_text_file(log_path, log_text, sizeof(log_text)) != 0) {
        rc = 1;
    } else {
        rc |= expect_eq_int("p25p1-tail-hard raw frame log",
                            strstr(log_text, "FRAME IMBE slot=1 data=FC00000000000000000000 err=[2] [A]") != NULL, 1);
        rc |= expect_eq_int(
            "p25p1-tail-hard event log",
            strstr(log_text, "FRAME EVENT slot=1 type=P25P1_TAIL_ERASURE action=mute excluded_corrections=10") != NULL,
            1);
    }
    (void)remove(log_path);
    return rc;
}

static int
test_process_mbe_frame_p25p1_suppresses_tail_erasure_soft(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    dsd_vocoder_soft_bit imbe_soft[8][23];
    float silence[160] = {0};
    uint8_t history_before[64];
    mbe_parms cur_before;
    mbe_parms prev_before;
    mbe_parms prev_enhanced_before;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_NEG;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25vc = 8;
    state.debug_audio_errors = 5U;
    // Seed an existing call's samples: the first voice frame of a new epoch
    // intentionally resets the ring, while tail suppression must preserve it.
    dsd_call_observation call = {0};
    call.protocol = state.synctype;
    call.kind = DSD_CALL_KIND_VOICE;
    (void)dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN);
    state.p25_p1_voice_err_hist_count = 1;
    state.p25_p1_voice_err_hist_len = 3;
    state.p25_p1_voice_err_hist_pos = 1;
    state.p25_p1_voice_err_hist_sum = 6U;
    state.p25_p1_voice_err_hist[0] = 6U;
    DSD_MEMSET(state.audio_out_temp_buf, 0xA5, sizeof(state.audio_out_temp_buf));
    DSD_MEMCPY(history_before, state.p25_p1_voice_err_hist, sizeof(history_before));
    DSD_MEMCPY(&cur_before, &cur, sizeof(cur_before));
    DSD_MEMCPY(&prev_before, &prev, sizeof(prev_before));
    DSD_MEMCPY(&prev_enhanced_before, &prev_enhanced, sizeof(prev_enhanced_before));
    load_imbe7200_soft_rows(k_p25p1_tail_erasure_rows, imbe_soft);

    processMbeFrameSoft(&opts, &state, owner_of(state.synctype), imbe_soft, NULL, NULL);

    rc |= expect_eq_mem("p25p1-tail-soft silence", state.audio_out_temp_buf, silence, sizeof(silence));
    rc |= expect_eq_mem("p25p1-tail-soft current history", &cur, &cur_before, sizeof(cur));
    rc |= expect_eq_mem("p25p1-tail-soft previous history", &prev, &prev_before, sizeof(prev));
    rc |=
        expect_eq_mem("p25p1-tail-soft enhanced history", &prev_enhanced, &prev_enhanced_before, sizeof(prev_enhanced));
    rc |= expect_eq_mem("p25p1-tail-soft rolling history", state.p25_p1_voice_err_hist, history_before,
                        sizeof(history_before));
    rc |= expect_eq_int("p25p1-tail-soft history count", state.p25_p1_voice_err_hist_count, 1);
    rc |= expect_eq_int("p25p1-tail-soft history position", state.p25_p1_voice_err_hist_pos, 1);
    rc |= expect_eq_int("p25p1-tail-soft history sum", (int)state.p25_p1_voice_err_hist_sum, 6);
    rc |= expect_eq_int("p25p1-tail-soft errs", state.errs, 0);
    rc |= expect_eq_int("p25p1-tail-soft errs2", state.errs2, 0);
    rc |= expect_eq_int("p25p1-tail-soft status", state.err_str[0], '\0');
    rc |= expect_eq_int("p25p1-tail-soft vc", state.p25vc, 9);
    rc |= expect_eq_int("p25p1-tail-soft legacy errors", (int)state.debug_audio_errors, 5);
    rc |= expect_eq_int("p25p1-tail-soft accepted", (int)state.p25_p1_accepted_frames, 0);
    rc |= expect_eq_int("p25p1-tail-soft suppressed", (int)state.p25_p1_suppressed_tail_frames, 1);
    rc |= expect_eq_int("p25p1-tail-soft excluded", (int)state.p25_p1_excluded_tail_corrections, 10);
    return rc;
}

/* The P25 Phase 1 accounting a frame may move: every counter and the error history (the P25 trunking hold reads it). */
typedef struct {
    uint64_t accepted;
    uint64_t accepted_corrections;
    uint64_t clean;
    uint64_t corrected;
    uint64_t concealed;
    uint64_t suppressed;
    uint64_t excluded;
    int hist_count;
    int hist_len;
    int hist_pos;
    uint32_t hist_sum;
    uint8_t hist[64];
    int p25vc; /* not P25 accounting: run_tail_shaped_frame() reports them here */
    int errs2;
} p25p1_accounting;

static void
take_p25p1_accounting(const dsd_state* state, p25p1_accounting* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->accepted = state->p25_p1_accepted_frames;
    out->accepted_corrections = state->p25_p1_accepted_corrections;
    out->clean = state->p25_p1_clean_frames;
    out->corrected = state->p25_p1_corrected_frames;
    out->concealed = state->p25_p1_concealed_frames;
    out->suppressed = state->p25_p1_suppressed_tail_frames;
    out->excluded = state->p25_p1_excluded_tail_corrections;
    out->hist_count = state->p25_p1_voice_err_hist_count;
    out->hist_len = state->p25_p1_voice_err_hist_len;
    out->hist_pos = state->p25_p1_voice_err_hist_pos;
    out->hist_sum = (uint32_t)state->p25_p1_voice_err_hist_sum;
    DSD_MEMCPY(out->hist, state->p25_p1_voice_err_hist, sizeof(out->hist));
}

/* Counters and an error history a frame must leave alone or move by one, each its own value. */
static void
seed_p25p1_accounting(dsd_state* state) {
    state->p25_p1_accepted_frames = 7U;
    state->p25_p1_accepted_corrections = 11U;
    state->p25_p1_clean_frames = 1U;
    state->p25_p1_corrected_frames = 2U;
    state->p25_p1_concealed_frames = 4U;
    state->p25_p1_suppressed_tail_frames = 3U;
    state->p25_p1_excluded_tail_corrections = 5U;
    state->p25_p1_voice_err_hist_count = 2;
    state->p25_p1_voice_err_hist_len = 4;
    state->p25_p1_voice_err_hist_pos = 2;
    state->p25_p1_voice_err_hist_sum = 7U;
    state->p25_p1_voice_err_hist[0] = 3U;
    state->p25_p1_voice_err_hist[1] = 4U;
}

/* What one run of the tail-shaped frame left: the accounting before and after, and the capture's bytes. */
typedef struct {
    p25p1_accounting before;
    p25p1_accounting after;
    unsigned char rec[32];
    size_t rec_len;
} tail_run_result;

/* One run of the sparse FC frame (ten corrections, clear crypto state) through the vocoder as @p ysf's (else P25's),
   @p soft or hard, the capture attached. Returns nonzero when the run could not be set up. */
static int
run_tail_shaped_frame(int ysf, int soft, tail_run_result* out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    static mbe_parms cur, prev, prev_enhanced, cur2, prev2, prev_enhanced2;
    char path[1024];
    const int fd = opts != NULL && state != NULL ? dsd_test_mkstemp(path, sizeof(path), "ysf_full_rate_tail") : -1;
    FILE* capture = fd >= 0 ? dsd_test_fdopen(fd, "w+b") : NULL;
    if (capture == NULL) {
        if (fd >= 0) {
            dsd_close(fd);
            (void)remove(path);
        }
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(opts, 0, sizeof(*opts));
    pass_through_voice_chain(opts);
    opts->floating_point = 1;
    opts->audio_gain = 1.0f;
    opts->audio_gainR = 1.0f;
    opts->mbe_out_f = capture;
    init_mbe_state(state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    /* As ysf_decode_full_rate_voice_slot() hands it over: P25 Phase 1's synctype, the frame YSF's, judged as YSF's
       under the dispatch of a verified FICH. */
    state->synctype = DSD_SYNC_P25P1_POS;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state->p25vc = 6;
    if (ysf) {
        state->frame_dispatch_active = 1;
        state->frame_dispatch_synctype = DSD_SYNC_YSF_POS;
        state->frame_dispatch_carrier_seq = state->carrier_seq;
        state->ysf_fich_confirmed = 1U;
    }
    dsd_call_observation call = {0};
    call.protocol = ysf ? DSD_SYNC_YSF_POS : DSD_SYNC_P25P1_POS;
    call.kind = DSD_CALL_KIND_VOICE;
    (void)dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN);
    seed_p25p1_accounting(state);
    take_p25p1_accounting(state, &out->before);

    const dsd_voice_protocol owner = ysf ? DSD_VOICE_PROTOCOL_YSF : DSD_VOICE_PROTOCOL_P25P1;
    if (soft) {
        dsd_vocoder_soft_bit imbe_soft[8][23];
        load_imbe7200_soft_rows(k_p25p1_tail_erasure_rows, imbe_soft);
        processMbeFrameSoft(opts, state, owner, imbe_soft, NULL, NULL);
    } else {
        char imbe_fr[8][23];
        load_imbe7200_rows(k_p25p1_tail_erasure_rows, imbe_fr);
        processMbeFrame(opts, state, owner, imbe_fr, NULL, NULL);
    }

    take_p25p1_accounting(state, &out->after);
    out->after.p25vc = state->p25vc;
    out->after.errs2 = state->errs2;
    (void)fflush(capture);
    (void)fseek(capture, 0, SEEK_SET);
    out->rec_len = fread(out->rec, 1U, sizeof(out->rec), capture);
    fclose(capture);
    opts->mbe_out_f = NULL;
    (void)remove(path);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return 0;
}

/* Issue #1123 (B4): YSF full rate borrows the P25 Phase 1 decoder, but P25's tail-erasure rule and its accounting are
 * P25's. The sparse FC frame with ten corrections, clear crypto state, is muted and counted as a P25 call's tail; as a
 * YSF frame it reaches synthesis (which repeats it: the FC pitch is invalid) and its capture, an .imc record with its
 * total and context, and moves no P25 counter and no entry of the error history. Hard and soft input alike. */
static int
test_process_mbe_frame_ysf_full_rate_is_no_p25_tail(void) {
    int rc = 0;
    for (int run = 0; run < 4; run++) {
        const int soft = run & 1;
        const int ysf = run < 2;
        char tag[96];
        tail_run_result r;
        if (run_tail_shaped_frame(ysf, soft, &r) != 0) {
            return 1;
        }
        const char* who = ysf ? "ysf" : "p25";
        const char* how = soft ? "soft" : "hard";
        const int p25vc = r.after.p25vc;
        const int errs2 = r.after.errs2;
        r.after.p25vc = r.before.p25vc;
        r.after.errs2 = r.before.errs2;
        if (ysf) {
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s full-rate tail: P25 accounting untouched", who, how);
            rc |= expect_eq_mem(tag, &r.after, &r.before, sizeof(r.after));
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s full-rate tail: synthesized with its corrections", who, how);
            rc |= expect_eq_int(tag, errs2, 10);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s full-rate tail: one .imc record", who, how);
            rc |= expect_eq_int(tag, (int)r.rec_len, 13);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s full-rate tail: record total", who, how);
            rc |= expect_eq_int(tag, r.rec_len >= 13U ? r.rec[0] : -1, 10);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s full-rate tail: record context", who, how);
            rc |=
                expect_eq_int(tag, r.rec_len >= 13U ? (int)(r.rec[12] & (DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT)) : -1,
                              (int)(DSD_MBE_IMC_CONTEXT | (soft ? DSD_MBE_IMC_SOFT : 0U)));
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s full-rate tail: P25 voice count untouched", who, how);
            rc |= expect_eq_int(tag, p25vc, 6);
        } else {
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s tail: suppressed", who, how);
            rc |= expect_eq_int(tag, (int)r.after.suppressed, 4);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s tail: corrections excluded", who, how);
            rc |= expect_eq_int(tag, (int)r.after.excluded, 15);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s tail: not accepted", who, how);
            rc |= expect_eq_int(tag, (int)r.after.accepted, 7);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s tail: history untouched", who, how);
            rc |= expect_eq_mem(tag, r.after.hist, r.before.hist, sizeof(r.after.hist));
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s tail: not recorded", who, how);
            rc |= expect_eq_int(tag, (int)r.rec_len, 0);
            DSD_SNPRINTF(tag, sizeof(tag), "%s-%s tail: keystream position advanced", who, how);
            rc |= expect_eq_int(tag, p25vc, 7);
        }
    }
    return rc;
}

static int
test_process_mbe_frame_p25p1_tail_erasure_requires_exact_clear_state(void) {
    int rc = 0;
    const dsd_p25_crypto_state crypto_states[] = {
        DSD_P25_CRYPTO_DECRYPTABLE,
        DSD_P25_CRYPTO_ENCRYPTED_PENDING,
        DSD_P25_CRYPTO_BLOCKED,
    };

    for (size_t i = 0; i < sizeof(crypto_states) / sizeof(crypto_states[0]); i++) {
        static dsd_opts opts;
        static dsd_state state;
        static mbe_parms cur;
        static mbe_parms prev;
        static mbe_parms prev_enhanced;
        static mbe_parms cur2;
        static mbe_parms prev2;
        static mbe_parms prev_enhanced2;
        char imbe_fr[8][23] = {{0}};

        DSD_MEMSET(&opts, 0, sizeof(opts));
        pass_through_voice_chain(&opts);
        pass_through_voice_chain(&opts);
        opts.floating_point = 1;
        opts.audio_gain = 1.0f;
        opts.audio_gainR = 1.0f;
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        state.synctype = DSD_SYNC_P25P1_POS;
        state.p25_crypto_state[0] = crypto_states[i];
        load_imbe7200_rows(k_p25p1_tail_erasure_rows, imbe_fr);

        processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);

        rc |= expect_eq_int("p25p1-tail-nonclear errs2", state.errs2, 10);
        rc |= expect_eq_int("p25p1-tail-nonclear vc", state.p25vc, 1);
        rc |= expect_eq_int("p25p1-tail-nonclear history", state.p25_p1_voice_err_hist_pos, 1);
        rc |= expect_eq_int("p25p1-tail-nonclear accepted", (int)state.p25_p1_accepted_frames, 1);
        rc |= expect_eq_int("p25p1-tail-nonclear concealed", (int)state.p25_p1_concealed_frames, 1);
        rc |= expect_eq_int("p25p1-tail-nonclear corrections", (int)state.p25_p1_accepted_corrections, 10);
        rc |= expect_eq_int("p25p1-tail-nonclear suppressed", (int)state.p25_p1_suppressed_tail_frames, 0);
        rc |= expect_eq_int("p25p1-tail-nonclear excluded", (int)state.p25_p1_excluded_tail_corrections, 0);
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

static int
test_process_mbe_frame_p25p1_normalized_metrics_and_nonmatches(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;

    load_imbe7200_rows(k_p25p1_clean_silence_rows, imbe_fr);
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);
    rc |= expect_eq_int("p25p1-metrics clean accepted", (int)state.p25_p1_accepted_frames, 1);
    rc |= expect_eq_int("p25p1-metrics clean", (int)state.p25_p1_clean_frames, 1);
    rc |= expect_eq_int("p25p1-metrics clean corrections", (int)state.p25_p1_accepted_corrections, 0);

    load_imbe7200_rows(k_p25p1_corrected_speech_rows, imbe_fr);
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);
    rc |= expect_eq_int("p25p1-metrics corrected accepted", (int)state.p25_p1_accepted_frames, 2);
    rc |= expect_eq_int("p25p1-metrics corrected", (int)state.p25_p1_corrected_frames, 1);
    rc |= expect_eq_int("p25p1-metrics corrected corrections", (int)state.p25_p1_accepted_corrections, 8);

    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    load_imbe7200_rows(k_p25p1_tail_erasure_rows, imbe_fr);
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);
    rc |= expect_eq_int("p25p1-metrics concealed accepted", (int)state.p25_p1_accepted_frames, 3);
    rc |= expect_eq_int("p25p1-metrics concealed", (int)state.p25_p1_concealed_frames, 1);
    rc |= expect_eq_int("p25p1-metrics accepted corrections", (int)state.p25_p1_accepted_corrections, 18);
    rc |=
        expect_eq_int("p25p1-metrics category sum",
                      (int)(state.p25_p1_clean_frames + state.p25_p1_corrected_frames + state.p25_p1_concealed_frames),
                      (int)state.p25_p1_accepted_frames);
    rc |= expect_eq_int("p25p1-metrics vc", state.p25vc, 3);
    rc |= expect_eq_int("p25p1-metrics history", state.p25_p1_voice_err_hist_pos, 3);
    rc |= expect_eq_int("p25p1-metrics no suppression", (int)state.p25_p1_suppressed_tail_frames, 0);

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    load_imbe7200_rows(k_p25p1_dense_fc_rows, imbe_fr);
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);
    rc |= expect_eq_int("p25p1-dense-fc errs2", state.errs2, 12);
    rc |= expect_eq_int("p25p1-dense-fc accepted", (int)state.p25_p1_accepted_frames, 1);
    rc |= expect_eq_int("p25p1-dense-fc not suppressed", (int)state.p25_p1_suppressed_tail_frames, 0);
    rc |= expect_eq_int("p25p1-dense-fc not excluded", (int)state.p25_p1_excluded_tail_corrections, 0);
    return rc;
}

/* Issue #652: float output (-y) skipped the gain stage and the short staging and copied the raw frame to its own
 * mixers. One gain stage serves both formats now: the vocoder stages the same gained short frame in either format, on
 * the mono (P25 Phase 1) and the DMR slot path, so every mixer, recording and the float sink read the same samples. */
static int
test_process_mbe_frame_float_output_runs_the_gain_stage(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur, prev, prev_enhanced, cur2, prev2, prev_enhanced2;
    static short staged[2][2][160];
    for (int path = 0; path < 2; path++) {
        char imbe_fr[8][23] = {{0}};
        char ambe_fr[4][24] = {{0}};
        char decoded[88] = {0};
        float expected_audio[160] = {0};
        char expected_err_str[96] = {0};
        int expected_errs = -1;
        int expected_errs2 = -1;
        mbe_process_result result;
        int ret;
        if (path == 0) {
            imbe_fr[0][3] = 1;
            imbe_fr[2][9] = 1;
            imbe_fr[5][1] = 1;
            ret = mbe_decodeImbe7200x4400Frame((const char (*)[23])imbe_fr, decoded, &result);
        } else {
            ambe_fr[1][4] = 1;
            ambe_fr[3][19] = 1;
            ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, decoded, &result);
        }
        store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = (path == 0) ? mbe_processImbe4400Dataf(expected_audio, &result, decoded, &cur, &prev, &prev_enhanced)
                          : mbe_processAmbe2450Dataf(expected_audio, &result, decoded, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("float gain stage fixture processes", ret >= 0, 1);
        for (int floating = 0; floating < 2; floating++) {
            char tag[96];
            DSD_MEMSET(&opts, 0, sizeof(opts));
            opts.floating_point = floating;
            opts.audio_out = 1;
            opts.audio_out_type = 9;
            opts.audio_gain = 2.0f;
            opts.audio_gainR = 2.0f;
            init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
            state.aout_gain = 2.0f;
            state.aout_gainR = 2.0f;
            state.mbe_short_silenced[0] = 1U;
            if (path == 0) {
                state.synctype = DSD_SYNC_P25P1_POS;
                state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
                processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);
            } else {
                opts.dmr_stereo = 1;
                state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
                state.currentslot = 0;
                processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
            }
            int gained = 1;
            for (int i = 0; i < 160; i++) {
                float want = 2.0f * expected_audio[i];
                want = want > 32767.0f ? 32767.0f : (want < -32768.0f ? -32768.0f : want);
                const short want_s = voice_pcm16(want);
                gained &= state.s_l[i] == want_s;
            }
            DSD_SNPRINTF(tag, sizeof(tag), "%s %s: short frame staged through the gain stage", path ? "dmr" : "p25p1",
                         floating ? "-y" : "s16");
            rc |= expect_eq_int(tag, gained, 1);
            DSD_SNPRINTF(tag, sizeof(tag), "%s %s: short frame marked staged", path ? "dmr" : "p25p1",
                         floating ? "-y" : "s16");
            rc |= expect_eq_int(tag, state.mbe_short_silenced[0], 0);
            DSD_MEMCPY(staged[path][floating], state.s_l, sizeof(staged[path][floating]));
            dsd_state_ext_free_all(&state);
        }
        rc |=
            expect_eq_mem(path ? "dmr: both formats stage the same frame" : "p25p1: both formats stage the same frame",
                          staged[path][0], staged[path][1], sizeof(staged[path][0]));
    }
    return rc;
}

static int
test_process_mbe_frame_p25p1_updates_error_history(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char imbe_d[88] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    int decoded_errs2 = -1;
    mbe_process_result result;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    int ret = mbe_decodeImbe7200x4400Frame((const char (*)[23])imbe_fr, imbe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("hard-p25 fixture decodes", ret >= 0, 1);
    decoded_errs2 = expected_errs2;
    if (ret >= 0) {
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processImbe4400Dataf(expected_audio, &result, imbe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("hard-p25 fixture processes", ret >= 0, 1);
    }

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);

    rc |= expect_eq_int("hard-p25 errs", state.errs, expected_errs);
    rc |= expect_eq_int("hard-p25 errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("hard-p25 debug errors", (int)state.debug_audio_errors, decoded_errs2);
    rc |= expect_eq_int("hard-p25 history length", state.p25_p1_voice_err_hist_len, 50);
    rc |= expect_eq_int("hard-p25 history position", state.p25_p1_voice_err_hist_pos, 1);
    rc |= expect_eq_int("hard-p25 history value", state.p25_p1_voice_err_hist[0], state.errs2 & 0xFF);
    rc |= expect_eq_int("hard-p25 history sum", (int)state.p25_p1_voice_err_hist_sum, state.errs2 & 0xFF);

    return rc;
}

static int
test_process_mbe_frame_soft_p25p1_copies_soft_imbe_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    dsd_vocoder_soft_bit imbe_soft[8][23];
    mbe_soft_bit direct_soft[8][23];
    char imbe_d[88] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    fill_imbe7200_soft_frame(imbe_soft);
    copy_imbe7200_soft_to_mbelib((const dsd_vocoder_soft_bit(*)[23])imbe_soft, direct_soft);

    int ret = mbe_decodeImbe7200x4400SoftFrame((const mbe_soft_bit(*)[23])direct_soft, imbe_d, &result);
    rc |= expect_eq_int("frame-soft-p25 decode", ret >= 0, 1);
    if (ret >= 0) {
        expected_errs = stored_errs_from_result(&result);
        expected_errs2 = result.total_errors;
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processImbe4400Dataf(expected_audio, &result, imbe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("frame-soft-p25 process", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;

    processMbeFrameSoft(&opts, &state, owner_of(state.synctype), imbe_soft, NULL, NULL);

    rc |= expect_eq_int("frame-soft-p25 errs", state.errs, expected_errs);
    rc |= expect_eq_int("frame-soft-p25 errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("frame-soft-p25 status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("frame-soft-p25 temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_int("frame-soft-p25 vc", state.p25vc, 1);
    rc |= expect_eq_int("frame-soft-p25 history len", state.p25_p1_voice_err_hist_len, 50);
    rc |= expect_eq_int("frame-soft-p25 history pos", state.p25_p1_voice_err_hist_pos, 1);
    rc |= expect_eq_int("frame-soft-p25 history sum", (int)state.p25_p1_voice_err_hist_sum, state.errs2 & 0xFF);
    rc |= expect_eq_int("frame-soft-p25 debug errors", (int)state.debug_audio_errors, state.errs2);

    return rc;
}

static int
test_process_mbe_frame_soft_nxdn_copies_soft_ambe_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    dsd_vocoder_soft_bit ambe_soft[4][24];
    mbe_soft_bit direct_soft[4][24];
    char ambe_d[49] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    fill_ambe2450_soft_frame(ambe_soft);
    copy_ambe2450_soft_to_mbelib((const dsd_vocoder_soft_bit(*)[24])ambe_soft, direct_soft);

    int ret = mbe_decodeAmbe3600x2450SoftFrame((const mbe_soft_bit(*)[24])direct_soft, ambe_d, &result);
    rc |= expect_eq_int("frame-soft-nxdn decode", ret >= 0, 1);
    if (ret >= 0) {
        expected_errs = stored_errs_from_result(&result);
        expected_errs2 = result.total_errors;
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, ambe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("frame-soft-nxdn process", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_NXDN_POS;

    processMbeFrameSoft(&opts, &state, owner_of(state.synctype), NULL, ambe_soft, NULL);

    rc |= expect_eq_int("frame-soft-nxdn errs", state.errs, expected_errs);
    rc |= expect_eq_int("frame-soft-nxdn errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("frame-soft-nxdn status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("frame-soft-nxdn temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_int("frame-soft-nxdn no p25 history", state.p25_p1_voice_err_hist_len, 0);
    rc |= expect_eq_int("frame-soft-nxdn debug errors", (int)state.debug_audio_errors, state.errs2);

    return rc;
}

static int
test_process_mbe_frame_p25p1_rc4_transforms_imbe_payload(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static dsd_state expected_state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char decoded_imbe_d[88] = {0};
    char expected_imbe_d[88] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    imbe_fr[0][2] = 1;
    imbe_fr[2][7] = 1;
    imbe_fr[5][13] = 1;

    int ret = mbe_decodeImbe7200x4400Frame((const char (*)[23])imbe_fr, decoded_imbe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("p25p1-rc4 fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        copy_imbe88(expected_imbe_d, k_p25p1_rc4_expected_imbe);
        DSD_MEMSET(&expected_state, 0, sizeof(expected_state));
        expected_state.dropL = 16;
        rc |= expect_eq_int("p25p1-rc4 drop", expected_state.dropL, 16);
        rc |= expect_eq_int("p25p1-rc4 transformed",
                            memcmp(expected_imbe_d, decoded_imbe_d, sizeof(expected_imbe_d)) != 0, 1);

        (void)dsd_mbe_strip_imbe_context_if_changed(decoded_imbe_d, expected_imbe_d, &result);
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processImbe4400Dataf(expected_audio, &result, expected_imbe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("p25p1-rc4 fixture processes", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.payload_algid = 0xAA;
    state.R = 0x0102030405ULL;
    state.payload_miP = 0x1122334455667788ULL;
    state.dropL = 5;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("p25p1-rc4 state drop", state.dropL, 16);
    rc |= expect_eq_int("p25p1-rc4 vc", state.p25vc, 1);
    rc |= expect_eq_int("p25p1-rc4 errs", state.errs, expected_errs);
    rc |= expect_eq_int("p25p1-rc4 errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("p25p1-rc4 status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("p25p1-rc4 temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_int("p25p1-rc4 history len", state.p25_p1_voice_err_hist_len, 50);
    rc |= expect_eq_int("p25p1-rc4 history pos", state.p25_p1_voice_err_hist_pos, 1);

    return rc;
}

static int
test_process_mbe_frame_p25p1_multicrypt_transforms_imbe_payload(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static dsd_state expected_state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char decoded_imbe_d[88] = {0};
    char expected_imbe_d[88] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    imbe_fr[0][3] = 1;
    imbe_fr[3][8] = 1;
    imbe_fr[6][17] = 1;

    // First build an independent AES128 oracle from the decoded IMBE bits so
    // the processMbeFrame assertions do not mirror production side effects.
    int ret = mbe_decodeImbe7200x4400Frame((const char (*)[23])imbe_fr, decoded_imbe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("p25p1-multicrypt fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        copy_imbe88(expected_imbe_d, decoded_imbe_d);
        DSD_MEMSET(&expected_state, 0, sizeof(expected_state));
        expected_state.payload_algid = 0x89;
        expected_state.aes_key_loaded[0] = 1;
        expected_state.A1[0] = 0x0011223344556677ULL;
        expected_state.A2[0] = 0x8899AABBCCDDEEFFULL;
        expected_state.A3[0] = 0x1021324354657687ULL;
        expected_state.A4[0] = 0x98A9BACBDCEDFE0FULL;
        expected_state.aes_iv[0] = 0xA5;
        expected_state.aes_iv[15] = 0x5A;
        apply_expected_p25p1_aes128(&expected_state, expected_imbe_d);
        rc |= expect_eq_mem("p25p1-multicrypt aes128 vector", expected_imbe_d, k_p25p1_aes128_expected_imbe,
                            sizeof(expected_imbe_d));
        rc |= expect_eq_int("p25p1-multicrypt aes128 counter", expected_state.octet_counter, 38);
        rc |= expect_any_nonzero_u8("p25p1-multicrypt aes128 keystream", expected_state.ks_octetL,
                                    sizeof(expected_state.ks_octetL));
        rc |= expect_eq_int("p25p1-multicrypt aes128 transformed",
                            memcmp(expected_imbe_d, decoded_imbe_d, sizeof(expected_imbe_d)) != 0, 1);

        (void)dsd_mbe_strip_imbe_context_if_changed(decoded_imbe_d, expected_imbe_d, &result);
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processImbe4400Dataf(expected_audio, &result, expected_imbe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("p25p1-multicrypt aes128 fixture processes", ret >= 0, 1);
    }

    // Run the full P25p1 AES128 path and compare counters, keystream emission,
    // vocoder status, and staged float audio against the oracle above.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.payload_algid = 0x89;
    state.aes_key_loaded[0] = 1;
    state.A1[0] = expected_state.A1[0];
    state.A2[0] = expected_state.A2[0];
    state.A3[0] = expected_state.A3[0];
    state.A4[0] = expected_state.A4[0];
    state.aes_iv[0] = expected_state.aes_iv[0];
    state.aes_iv[15] = expected_state.aes_iv[15];

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("p25p1-multicrypt aes128 state counter", state.octet_counter, expected_state.octet_counter);
    rc |= expect_eq_int("p25p1-multicrypt aes128 vc", state.p25vc, 1);
    rc |= expect_any_nonzero_u8("p25p1-multicrypt aes128 state keystream", state.ks_octetL, sizeof(state.ks_octetL));
    rc |= expect_eq_int("p25p1-multicrypt aes128 errs", state.errs, expected_errs);
    rc |= expect_eq_int("p25p1-multicrypt aes128 errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("p25p1-multicrypt aes128 status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("p25p1-multicrypt aes128 temp audio", state.audio_out_temp_buf, expected_audio,
                        sizeof(expected_audio));
    rc |= expect_eq_int("p25p1-multicrypt aes128 history len", state.p25_p1_voice_err_hist_len, 50);
    rc |= expect_eq_int("p25p1-multicrypt aes128 history pos", state.p25_p1_voice_err_hist_pos, 1);

    // DES-XL shares the P25p1 IMBE transform entry point but has a distinct
    // MI/key schedule and octet counter progression, so keep it in this fixture.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.payload_algid = 0x9F;
    state.R = 0x0102030405ULL;
    state.payload_miP = 0x1122334455667788ULL;
    state.xl_is_hdu = 1;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("p25p1-multicrypt desxl counter", state.octet_counter, 22);
    rc |= expect_eq_int("p25p1-multicrypt desxl vc", state.p25vc, 1);
    rc |= expect_any_nonzero_u8("p25p1-multicrypt desxl keystream", state.ks_octetL, sizeof(state.ks_octetL));

    return rc;
}

static int
test_process_mbe_frame_nxdn_cipher1_transforms_ambe_payload(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static dsd_state expected_state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char decoded_ambe_d[49] = {0};
    char expected_ambe_d[49] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    ambe_fr[0][3] = 1;
    ambe_fr[1][11] = 1;
    ambe_fr[3][19] = 1;

    int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, decoded_ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("nxdn-cipher1 fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        copy_ambe49(expected_ambe_d, decoded_ambe_d);
        DSD_MEMSET(&expected_state, 0, sizeof(expected_state));
        expected_state.R = 0x12345ULL;
        apply_expected_nxdn_cipher1(&expected_state, expected_ambe_d);
        rc |= expect_eq_int("nxdn-cipher1 advances mi", (int)expected_state.nxdn_payload_mi, 0x0EE5);
        rc |= expect_eq_int("nxdn-cipher1 transformed",
                            memcmp(expected_ambe_d, decoded_ambe_d, sizeof(expected_ambe_d)) != 0, 1);

        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, expected_ambe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("nxdn-cipher1 fixture processes", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_NXDN_POS;
    state.nxdn_cipher_type = 0x01;
    state.R = 0x12345ULL;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("nxdn-cipher1 state mi", (int)state.nxdn_payload_mi, (int)expected_state.nxdn_payload_mi);
    rc |= expect_eq_int("nxdn-cipher1 errs", state.errs, expected_errs);
    rc |= expect_eq_int("nxdn-cipher1 errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("nxdn-cipher1 status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("nxdn-cipher1 temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_int("nxdn-cipher1 no p25 history", state.p25_p1_voice_err_hist_len, 0);

    return rc;
}

static int
test_process_mbe_frame_nxdn_cipher2_initializes_and_advances_keystream(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char decoded_ambe_d[49] = {0};
    char expected_ambe_d[49] = {0};
    uint8_t expected_keystream[26U * 8U] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    ambe_fr[0][4] = 1;
    ambe_fr[2][13] = 1;
    ambe_fr[3][20] = 1;

    des_ofb_keystream_output(0x1122334455667788ULL, 0x0102030405ULL, expected_keystream, 26);

    int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, decoded_ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("nxdn-cipher2 fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        copy_ambe49(expected_ambe_d, decoded_ambe_d);
        for (size_t i = 0U; i < 49U; i++) {
            expected_ambe_d[i] ^= (char)bit_from_byte_array(expected_keystream + 8U, i);
        }
        rc |= expect_eq_int("nxdn-cipher2 transformed",
                            memcmp(expected_ambe_d, decoded_ambe_d, sizeof(expected_ambe_d)) != 0, 1);

        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, expected_ambe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("nxdn-cipher2 fixture processes", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_NXDN_POS;
    state.nxdn_cipher_type = 0x02;
    state.nxdn_new_iv = 1;
    state.R = 0x0102030405ULL;
    state.nxdn_payload_mi = 0x1122334455667788ULL;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("nxdn-cipher2 state new-iv", state.nxdn_new_iv, 0);
    rc |= expect_eq_int("nxdn-cipher2 state bit-counter", state.bit_counterL, 49);
    rc |= expect_eq_mem("nxdn-cipher2 state octets", state.ks_octetL, expected_keystream, sizeof(expected_keystream));
    rc |= expect_bits_match("nxdn-cipher2 state offset", state.ks_bitstreamL, expected_keystream + 8U, 49U);
    rc |= expect_any_nonzero_u8("nxdn-cipher2 state keystream", state.ks_bitstreamL, sizeof(state.ks_bitstreamL));
    rc |= expect_eq_int("nxdn-cipher2 errs", state.errs, expected_errs);
    rc |= expect_eq_int("nxdn-cipher2 errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("nxdn-cipher2 status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("nxdn-cipher2 temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));

    return rc;
}

static int
test_process_mbe_frame_nxdn_cipher2_mutes_stale_bit_counter(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    float expected_audio[160] = {0};
    short expected_short[160] = {0};

    ambe_fr[0][9] = 1;
    ambe_fr[1][18] = 1;
    ambe_fr[3][5] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_NXDN_POS;
    state.nxdn_cipher_type = 0x02;
    state.R = 1U;
    state.bit_counterL = 2000;
    DSD_MEMSET(state.ks_bitstreamL, 1, sizeof(state.ks_bitstreamL));
    for (size_t i = 0; i < 160U; i++) {
        state.audio_out_temp_buf[i] = 1000.0f;
        state.s_l[i] = 1000;
    }

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    // An exhausted session cannot reuse its final word. Preserve the exhausted
    // cursor and replace any previous audio with silence until a fresh IV arrives.
    rc |= expect_eq_int("nxdn-cipher2-exhausted state bit-counter", state.bit_counterL, 2000);
    rc |= expect_eq_int("nxdn-cipher2-exhausted errs", state.errs, 0);
    rc |= expect_eq_int("nxdn-cipher2-exhausted errs2", state.errs2, 0);
    rc |= expect_eq_int("nxdn-cipher2-exhausted status", state.err_str[0], '\0');
    rc |= expect_eq_int("nxdn-cipher2-exhausted silenced", state.mbe_short_silenced[0], 1);
    rc |= expect_eq_mem("nxdn-cipher2-exhausted temp audio", state.audio_out_temp_buf, expected_audio,
                        sizeof(expected_audio));
    rc |= expect_eq_mem("nxdn-cipher2-exhausted staged left", state.s_l, expected_short, sizeof(expected_short));

    return rc;
}

static int
test_process_mbe_frame_nxdn_cipher3_uses_aes_voice_offset(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    uint8_t expected_keystream[15U * 16U] = {0};

    ambe_fr[0][4] = 1;
    ambe_fr[2][13] = 1;
    ambe_fr[3][20] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_NXDN_POS;
    state.nxdn_cipher_type = 0x03U;
    state.nxdn_new_iv = 1U;
    state.nxdn_part_of_frame = 0U;
    state.aes_key_loaded[0] = 1U;
    for (size_t i = 0U; i < sizeof(state.aes_iv); i++) {
        state.aes_iv[i] = (uint8_t)(0x10U + i);
    }
    for (size_t i = 0U; i < sizeof(state.aes_key); i++) {
        state.aes_key[i] = (uint8_t)(0xA0U + (i * 3U));
    }
    aes_ofb_keystream_output(state.aes_iv, state.aes_key, expected_keystream, DSD_AES_KEY_256, 15);

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("nxdn-cipher3 state new-iv", state.nxdn_new_iv, 0);
    rc |= expect_eq_int("nxdn-cipher3 state bit-counter", state.bit_counterL, 49);
    rc |= expect_eq_mem("nxdn-cipher3 state octets", state.ks_octetL, expected_keystream, sizeof(expected_keystream));
    rc |= expect_bits_match("nxdn-cipher3 state voice offset", state.ks_bitstreamL, expected_keystream + 16U,
                            14U * 16U * 8U);
    rc |= expect_bits_differ("nxdn-cipher3 rejects old offset", state.ks_bitstreamL, expected_keystream + 8U, 64U);

    return rc;
}

static int
test_process_mbe_frame_hard_dstar_stages_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char ambe_d[49] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    ambe_fr[0][0] = 1;
    ambe_fr[2][9] = 1;

    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    int ret = mbe_processAmbe3600x2400Framef(expected_audio, &result, (const char (*)[24])ambe_fr, ambe_d, &cur, &prev,
                                             &prev_enhanced);
    store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                  sizeof(expected_err_str), &result);
    rc |= expect_eq_int("frame-hard-dstar process", ret >= 0, 1);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DSTAR_VOICE_POS;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("frame-hard-dstar errs", state.errs, expected_errs);
    rc |= expect_eq_int("frame-hard-dstar errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("frame-hard-dstar status", strcmp(state.err_str, expected_err_str), 0);
    rc |=
        expect_eq_mem("frame-hard-dstar temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_int("frame-hard-dstar debug errors", (int)state.debug_audio_errors, state.errs2);

    return rc;
}

/* D-STAR voice parameters for a test frame, varied by `variant`. b0's top bit is clear, so the frame is never one of
 * the tone or silence patterns ((b0 & 0x7E) == 0x7E) and synthesizes speech. */
static void
fill_dstar_voice_params(char ambe_d[49], int variant) {
    for (int i = 0; i < 49; i++) {
        ambe_d[i] = (char)((((i * 7) + variant) % 3) == 1);
    }
    ambe_d[0] = 0;
}

/* An AMBE 3600x2400 frame in the decoder's plane layout. The encoder is the hard decoder's inverse: every parameter
 * bit round-trips except ambe_d[24], the spare, which decodes as the second Golay word's scrambled parity. */
static int
build_dstar_voice_frame(int variant, char frame[4][24]) {
    char ambe_d[49];
    fill_dstar_voice_params(ambe_d, variant);
    return mbe_encodeAmbe3600x2400Frame(ambe_d, frame);
}

static int
audio_frames_differ(const float* a, const float* b) {
    for (int i = 0; i < 160; i++) {
        if (fabsf(a[i] - b[i]) > 1e-3f) {
            return 1;
        }
    }
    return 0;
}

/* Issue #890: the scan's voice credit is what the vocoder made of a frame, not the media mark the frame gets before it
 * is decoded. Six D-STAR frames whose C0 Golay word is uncorrectable (120 ms, past the voice probe's 100 ms span) mark
 * the call's media, yet raise no checked media; good frames after them do, from the first good one. A frame read
 * across a carrier boundary raises none. */
static int
test_process_mbe_frame_dstar_checked_media_follows_the_decode(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char bad[4][24];
    char good[4][24];
    rc |= expect_eq_int("dstar-checked fixture encodes", build_dstar_voice_frame(1, good), 0);
    DSD_MEMCPY(bad, good, sizeof(bad));
    /* Four errors in the extended Golay(24,12) C0 word: detected, never corrected. */
    for (int i = 0; i < 4; i++) {
        bad[0][i * 5] = (char)(bad[0][i * 5] ^ 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DSTAR_VOICE_POS;
    dsd_decode_clock_use_test(1000000000000ULL);
    uint64_t now_ns = 1000000000000ULL;
    dsd_call_snapshot call;
    /* No scan running: nobody reads checked media, so the vocoder keeps none (no lock, no clock read for it). */
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, good, NULL);
    rc |= expect_eq_int("dstar-checked no scan: a call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_eq_int("dstar-checked no scan: no checked media", call.checked_media_updated_m > 0.0, 0);
    /* A paused trunk scan keeps its configured flag, but its manual session has no reader either. */
    opts.trunk_scan_enabled = 1;
    state.trunk_scan_paused = 1U;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, good, NULL);
    rc |= expect_eq_int("dstar-checked paused scan: a call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_eq_int("dstar-checked paused scan: no checked media", call.checked_media_updated_m > 0.0, 0);
    state.trunk_scan_paused = 0U;
    for (int f = 0; f < 6; f++) {
        now_ns += 20000000ULL;
        dsd_decode_clock_test_set_ns(now_ns);
        processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, bad, NULL);
    }
    rc |= expect_eq_int("dstar-checked call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_eq_int("dstar-checked uncorrectable frames still mark media",
                        call.media_updated_m - call.media_started_m > 0.099, 1);
    rc |=
        expect_eq_int("dstar-checked uncorrectable frames are no checked media", call.checked_media_updated_m > 0.0, 0);

    for (int f = 0; f < 3; f++) {
        now_ns += 20000000ULL;
        dsd_decode_clock_test_set_ns(now_ns);
        processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, good, NULL);
    }
    rc |= expect_eq_int("dstar-checked call after good frames", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_eq_int("dstar-checked good frames are checked media",
                        fabs(call.checked_media_updated_m - call.checked_media_started_m - 0.040) < 1e-6, 1);

    /* A frame whose read a carrier boundary cut raises nothing. */
    const double checked_before = call.checked_media_updated_m;
    state.frame_dispatch_active = 1;
    state.frame_dispatch_synctype = state.synctype;
    state.frame_dispatch_carrier_seq = state.carrier_seq;
    state.carrier_seq++;
    now_ns += 20000000ULL;
    dsd_decode_clock_test_set_ns(now_ns);
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, good, NULL);
    state.frame_dispatch_active = 0;
    rc |= expect_eq_int("dstar-checked cut call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
    rc |= expect_eq_int("dstar-checked a cut frame raises nothing",
                        fabs(call.checked_media_updated_m - checked_before) < 1e-9, 1);
    dsd_decode_clock_use_system();
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Issue #890: P25 speech the decoder cannot decrypt (encrypted, no key, played under the unmute override) earns no
 * scan voice credit, however cleanly mbelib decodes the ciphertext: --scan-voice-only counts decoded speech only. The
 * same frames of a clear call do earn it. */
static int
test_process_mbe_frame_p25_undecryptable_speech_earns_no_checked_media(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur, prev, prev_enhanced, cur2, prev2, prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    for (int clear = 0; clear <= 1; clear++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        pass_through_voice_chain(&opts);
        opts.floating_point = 1;
        opts.audio_gain = 1.0f;
        opts.audio_gainR = 1.0f;
        opts.trunk_scan_enabled = 1;
        opts.trunk_tune_enc_calls = 1;
        opts.unmute_encrypted_p25 = 1;
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        state.synctype = DSD_SYNC_P25P1_POS;
        state.p25_crypto_state[0] = clear ? DSD_P25_CRYPTO_CLEAR : DSD_P25_CRYPTO_BLOCKED;
        dsd_decode_clock_use_test(2000000000000ULL);
        for (int f = 0; f < 8; f++) {
            dsd_decode_clock_test_set_ns(2000000000000ULL + ((uint64_t)f * 20000000ULL));
            load_imbe7200_rows(k_p25p1_corrected_speech_rows, imbe_fr);
            processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, NULL, NULL);
        }
        dsd_call_snapshot call;
        rc |= expect_eq_int("p25-undecryptable: a call", dsd_call_state_get(&state, 0U, &call) > 0, 1);
        rc |= expect_eq_int("p25-undecryptable: speech marks media", call.media_updated_m > 0.0, 1);
        rc |= expect_eq_int(clear ? "p25-undecryptable: clear speech is checked media"
                                  : "p25-undecryptable: undecryptable speech is no checked media",
                            call.checked_media_updated_m > 0.0, clear);
        dsd_decode_clock_use_system();
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

enum { DSTAR_ROUTE_FRAMES = 3 };

/* processDSTAR_HD() hands the superframe behind a D-STAR header to processDSTAR() without changing the synctype, so
 * those voice frames reach the vocoder as DSD_SYNC_DSTAR_HD_*. They are AMBE 3600x2400 like any other D-STAR voice.
 * The 2450 decoder shares the ECC, so the parameters and error counts would agree whichever codec ran; only the
 * synthesis shows the difference, and the model it leaves for the next frame. So two frames behind a header and one
 * after it are compared with mbelib's own 2400 frame chain, and the 2450 chain must differ from it. */
static int
test_process_mbe_frame_dstar_header_voice_decodes_as_ambe2400(void) {
    static const int sequences[][DSTAR_ROUTE_FRAMES] = {
        {DSD_SYNC_DSTAR_VOICE_POS, DSD_SYNC_DSTAR_VOICE_POS, DSD_SYNC_DSTAR_VOICE_POS},
        {DSD_SYNC_DSTAR_HD_POS, DSD_SYNC_DSTAR_HD_POS, DSD_SYNC_DSTAR_VOICE_POS},
        {DSD_SYNC_DSTAR_HD_NEG, DSD_SYNC_DSTAR_HD_NEG, DSD_SYNC_DSTAR_VOICE_NEG},
    };
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    static mbe_parms ref_cur;
    static mbe_parms ref_prev;
    static mbe_parms ref_prev_enhanced;
    static float ref_audio[DSTAR_ROUTE_FRAMES][160];
    static float ambe2450_audio[DSTAR_ROUTE_FRAMES][160];
    static char ref_err_str[DSTAR_ROUTE_FRAMES][96];
    int ref_errs[DSTAR_ROUTE_FRAMES];
    int ref_errs2[DSTAR_ROUTE_FRAMES];
    char frames[DSTAR_ROUTE_FRAMES][4][24];
    char ambe_d[49];
    char label[96];
    mbe_process_result result;
    int ambe2450_differs = 0;

    for (int f = 0; f < DSTAR_ROUTE_FRAMES; f++) {
        rc |= expect_eq_int("dstar-route fixture encodes", build_dstar_voice_frame(f, frames[f]), 0);
    }

    mbe_initMbeParms(&ref_cur, &ref_prev, &ref_prev_enhanced);
    for (int f = 0; f < DSTAR_ROUTE_FRAMES; f++) {
        mbe_setThreadRngSeed(599U + (uint32_t)f);
        int ret = mbe_processAmbe3600x2400Framef(ref_audio[f], &result, (const char (*)[24])frames[f], ambe_d, &ref_cur,
                                                 &ref_prev, &ref_prev_enhanced);
        store_expected_process_status(ret, ref_audio[f], &ref_errs[f], &ref_errs2[f], ref_err_str[f],
                                      sizeof(ref_err_str[f]), &result);
        rc |= expect_eq_int("dstar-route reference processes", ret >= 0, 1);
    }
    static const float silence[160] = {0.0f};
    rc |= expect_eq_int("dstar-route reference is not silence", audio_frames_differ(ref_audio[1], silence), 1);

    mbe_initMbeParms(&ref_cur, &ref_prev, &ref_prev_enhanced);
    for (int f = 0; f < DSTAR_ROUTE_FRAMES; f++) {
        mbe_setThreadRngSeed(599U + (uint32_t)f);
        int ret = mbe_processAmbe3600x2450Framef(ambe2450_audio[f], &result, (const char (*)[24])frames[f], ambe_d,
                                                 &ref_cur, &ref_prev, &ref_prev_enhanced);
        // Compared on the scale of the reference, which the vocoder's int16 scaling applies to.
        if (ret >= 0) {
            dsd_mbe_float_to_pcm16_scale(ambe2450_audio[f]);
        }
        if (ret >= 0 && audio_frames_differ(ambe2450_audio[f], ref_audio[f])) {
            ambe2450_differs = 1;
        }
    }
    rc |= expect_eq_int("dstar-route 2450 synthesis differs", ambe2450_differs, 1);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    for (size_t s = 0; s < sizeof(sequences) / sizeof(sequences[0]); s++) {
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        for (int f = 0; f < DSTAR_ROUTE_FRAMES; f++) {
            state.synctype = sequences[s][f];
            mbe_setThreadRngSeed(599U + (uint32_t)f);
            processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, frames[f], NULL);

            DSD_SNPRINTF(label, sizeof(label), "dstar-route synctype %d frame %d audio", sequences[s][f], f);
            rc |= expect_eq_mem(label, state.audio_out_temp_buf, ref_audio[f], sizeof(ref_audio[f]));
            // The gain stage (unity here) stages the frame's short samples in either output format (issue #652).
            int staged = 1;
            for (int i = 0; i < 160; i++) {
                const short want_s = voice_pcm16(ref_audio[f][i]);
                staged &= state.s_l[i] == want_s;
            }
            DSD_SNPRINTF(label, sizeof(label), "dstar-route synctype %d frame %d staged left", sequences[s][f], f);
            rc |= expect_eq_int(label, staged, 1);
            DSD_SNPRINTF(label, sizeof(label), "dstar-route synctype %d frame %d errs", sequences[s][f], f);
            rc |= expect_eq_int(label, state.errs, ref_errs[f]);
            DSD_SNPRINTF(label, sizeof(label), "dstar-route synctype %d frame %d errs2", sequences[s][f], f);
            rc |= expect_eq_int(label, state.errs2, ref_errs2[f]);
            DSD_SNPRINTF(label, sizeof(label), "dstar-route synctype %d frame %d status", sequences[s][f], f);
            rc |= expect_eq_int(label, strcmp(state.err_str, ref_err_str[f]), 0);
        }
        dsd_state_ext_free_all(&state);
    }

    return rc;
}

/* The talkgroup policies a recording test runs its call (talkgroup 123) under, in order: two that block recording, then
 * two that record. --record-unknown-only (issue #708) blocks a talkgroup with a row and records one without. */
enum {
    RECORD_POLICY_MODE_B,
    RECORD_POLICY_KNOWN_UNKNOWN_ONLY,
    RECORD_POLICY_UNKNOWN_UNKNOWN_ONLY,
    RECORD_POLICY_NO_ROW,
    RECORD_POLICY_CASES
};

static int
apply_record_policy(dsd_opts* opts, dsd_state* state, int policy) {
    opts->record_unknown_only =
        policy == RECORD_POLICY_KNOWN_UNKNOWN_ONLY || policy == RECORD_POLICY_UNKNOWN_UNKNOWN_ONLY;
    if (policy == RECORD_POLICY_MODE_B) {
        return expect_eq_int("record policy blocked row", dsd_tg_policy_set_mode(state, 123, 123, "B"), 0);
    }
    if (policy == RECORD_POLICY_KNOWN_UNKNOWN_ONLY) {
        return expect_eq_int("record policy listed row", dsd_tg_policy_set_mode(state, 123, 123, "A"), 0);
    }
    return 0;
}

/* X2-TDMA and D-STAR write their WAV straight from the MBE post-processing;
 * like every other protocol there, it honours the call's talkgroup policy.
 * X2-TDMA writes the per-call WAV of the timeslot it decodes (issue #654). */
static int
test_process_mbe_frame_x2_dstar_wav_honors_talkgroup_policy(void) {
    // D-STAR publishes on slot 0 even when a TDMA decode left currentslot at 1;
    // X2-TDMA records the slot it is decoding.
    static const struct {
        int protocol;
        uint8_t call_slot;
        int current_slot;
    } cases[] = {
        {DSD_SYNC_X2TDMA_VOICE_POS, 0U, 0},
        {DSD_SYNC_X2TDMA_VOICE_POS, 1U, 1},
        {DSD_SYNC_DSTAR_VOICE_POS, 0U, 0},
        {DSD_SYNC_DSTAR_VOICE_POS, 0U, 1},
    };

    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    ambe_fr[0][0] = 1;
    ambe_fr[2][9] = 1;
    int rc = 0;
    for (size_t p = 0; p < sizeof(cases) / sizeof(cases[0]); p++) {
        for (int policy = 0; policy < RECORD_POLICY_CASES; ++policy) {
            const int blocked = policy <= RECORD_POLICY_KNOWN_UNKNOWN_ONLY;
            char wav_path[1024];
            SNDFILE* wav = create_wav_temp(wav_path, sizeof(wav_path), "x2_dstar_wav_policy");
            if (!wav) {
                return 1;
            }
            DSD_MEMSET(&opts, 0, sizeof(opts));
            pass_through_voice_chain(&opts);
            opts.floating_point = 1;
            const int slot2_file = DSD_SYNC_IS_X2TDMA(cases[p].protocol) && cases[p].current_slot == 1;
            if (slot2_file) {
                opts.wav_out_fR = wav;
            } else {
                opts.wav_out_f = wav;
            }
            opts.dmr_stereo_wav = 1;
            init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
            state.synctype = cases[p].protocol;
            state.currentslot = cases[p].current_slot;
            rc |= apply_record_policy(&opts, &state, policy);
            const dsd_call_observation call = {.protocol = cases[p].protocol,
                                               .slot = cases[p].call_slot,
                                               .kind = DSD_CALL_KIND_GROUP_VOICE,
                                               .ota_target_id = 123U,
                                               .policy_target_id = 123U,
                                               .ota_source_id = 1U};
            rc |= expect_eq_int("wav policy call", dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN), 1);

            processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

            sf_close(wav);
            opts.wav_out_f = NULL;
            opts.wav_out_fR = NULL;
            SF_INFO info;
            DSD_MEMSET(&info, 0, sizeof(info));
            SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
            if (written) {
                sf_close(written);
            }
            rc |= expect_eq_int(blocked ? "wav omits blocked talkgroup" : "wav records allowed talkgroup",
                                written != NULL && info.frames > 0, !blocked);
            (void)remove(wav_path);
        }
    }
    dsd_state_ext_free_all(&state);
    return rc;
}

/* MBE capture (-d) is a recording too: every save point skips a call whose
 * talkgroup policy blocks recording and keeps an allowed one, on the slot the
 * protocol publishes. */
static int
test_process_mbe_frame_mbe_capture_honors_record_policy(void) {
    static const struct {
        const char* tag;
        int protocol;
        uint8_t call_slot;
        int current_slot;
        int right_file;
        int slot1_blocked; /* --slot-block 1 (issue #637): X2 judges its slot 2 frames as slot 2, in the one file. */
    } cases[] = {
        {"p25p1", DSD_SYNC_P25P1_POS, 0U, 0, 0, 0},
        {"nxdn", DSD_SYNC_NXDN_POS, 0U, 0, 0, 0},
        {"dstar stale slot", DSD_SYNC_DSTAR_VOICE_POS, 0U, 1, 0, 0},
        {"x2 slot 1", DSD_SYNC_X2TDMA_VOICE_POS, 1U, 1, 0, 0},
        {"x2 slot 2 past a blocked slot 1", DSD_SYNC_X2TDMA_VOICE_POS, 1U, 1, 0, 1},
        {"dmr slot 1", DSD_SYNC_DMR_BS_VOICE_POS, 1U, 1, 1, 0},
    };

    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    ambe_fr[0][0] = 1;
    ambe_fr[2][9] = 1;
    int rc = 0;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (int policy = 0; policy < RECORD_POLICY_CASES; ++policy) {
            const int blocked = policy <= RECORD_POLICY_KNOWN_UNKNOWN_ONLY;
            FILE* out = tmpfile();
            if (!out) {
                return 1;
            }
            DSD_MEMSET(&opts, 0, sizeof(opts));
            pass_through_voice_chain(&opts);
            opts.floating_point = 1;
            opts.audio_gain = 1.0f;
            opts.audio_gainR = 1.0f;
            opts.slot1_on = 1;
            opts.slot2_on = 1;
            if (cases[c].right_file) {
                opts.mbe_out_fR = out;
            } else {
                opts.mbe_out_f = out;
            }
            if (cases[c].slot1_blocked) {
                opts.receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
                opts.receive.filters[DSD_RECEIVE_SLOT].block.bits[0] = UINT64_C(1) << 1;
            }
            init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
            state.synctype = cases[c].protocol;
            state.lastsynctype = cases[c].protocol;
            state.currentslot = cases[c].current_slot;
            state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
            rc |= apply_record_policy(&opts, &state, policy);
            const dsd_call_observation call = {.protocol = cases[c].protocol,
                                               .slot = cases[c].call_slot,
                                               .kind = DSD_CALL_KIND_GROUP_VOICE,
                                               .ota_target_id = 123U,
                                               .policy_target_id = 123U,
                                               .ota_source_id = 1U};
            rc |= expect_eq_int("capture call", dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN), 1);

            processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

            (void)fflush(out);
            (void)fseek(out, 0, SEEK_END);
            const long saved = ftell(out);
            fclose(out);
            opts.mbe_out_f = NULL;
            opts.mbe_out_fR = NULL;
            if ((saved > 0) != !blocked) {
                DSD_FPRINTF(stderr, "mbe capture %s policy %d (%s): saved %ld bytes\n", cases[c].tag, policy,
                            blocked ? "blocked" : "allowed", saved);
                rc = 1;
            }
        }
    }
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Reverse mute (-q) keeps a clear live P25 call out of MBE capture as it keeps it
 * off the speakers; YSF full rate borrowing the Phase 1 decoder is not a P25 call. */
static int
test_process_mbe_frame_p25p1_capture_honors_reverse_mute(void) {
    static const struct {
        const char* tag;
        int call_protocol;
        int reverse_mute;
        int want_saved;
    } cases[] = {
        {"clear p25 under -q", DSD_SYNC_P25P1_POS, 1, 0},
        {"clear p25 without -q", DSD_SYNC_P25P1_POS, 0, 1},
        {"ysf full rate under -q", DSD_SYNC_YSF_POS, 1, 1},
    };

    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    int rc = 0;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        FILE* out = tmpfile();
        if (!out) {
            return 1;
        }
        DSD_MEMSET(&opts, 0, sizeof(opts));
        pass_through_voice_chain(&opts);
        pass_through_voice_chain(&opts);
        opts.floating_point = 1;
        opts.audio_gain = 1.0f;
        opts.audio_gainR = 1.0f;
        opts.reverse_mute = cases[c].reverse_mute;
        opts.mbe_out_f = out;
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        state.synctype = DSD_SYNC_P25P1_POS;
        state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        const dsd_call_observation call = {.protocol = cases[c].call_protocol,
                                           .slot = 0U,
                                           .kind = DSD_CALL_KIND_GROUP_VOICE,
                                           .ota_target_id = 123U,
                                           .policy_target_id = 123U,
                                           .ota_source_id = 1U};
        rc |= expect_eq_int("reverse capture call", dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN), 1);

        processMbeFrame(&opts, &state, owner_of(cases[c].call_protocol), imbe_fr, NULL, NULL);

        (void)fflush(out);
        (void)fseek(out, 0, SEEK_END);
        rc |= expect_eq_int(cases[c].tag, ftell(out) > 0, cases[c].want_saved);
        fclose(out);
        opts.mbe_out_f = NULL;
    }
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_mbe_frame_hard_dmr_left_stages_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char ambe_d[49] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    ambe_fr[1][4] = 1;
    ambe_fr[3][19] = 1;

    int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("frame-hard-dmr decode", ret >= 0, 1);
    if (ret >= 0) {
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, ambe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("frame-hard-dmr process", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_mono = 1;
    opts.dmr_stereo = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("frame-hard-dmr errs", state.errs, expected_errs);
    rc |= expect_eq_int("frame-hard-dmr errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("frame-hard-dmr status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("frame-hard-dmr temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_int("frame-hard-dmr enc flag", state.mbe_slot_muted[0], 0);
    rc |= expect_eq_int("frame-hard-dmr inactive right muted", state.mbe_slot_muted[1], 1);
    rc |= expect_eq_int("frame-hard-dmr debug errors", (int)state.debug_audio_errors, state.errs2);

    return rc;
}

/* A DMR voice frame no LC named (an over-the-air-encrypted call, a missed header): the vocoder opens the identity-less
 * DMR epoch and stamps its media on the decode clock, so the call reads as fresh anonymous voice
 * (dsd_call_snapshot_anonymous_voice()); a frame the held encryption class mutes still counts; a frame the receive
 * policy refuses opens nothing. */
static int
run_anonymous_dmr_frame(const char* tag, int held, int blocked, dsd_call_snapshot* out) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        return 1;
    }
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    ambe_fr[1][4] = 1;
    ambe_fr[3][19] = 1;
    int rc = 0;

    pass_through_voice_chain(opts);
    opts->floating_point = 1;
    opts->audio_gain = 1.0f;
    opts->audio_gainR = 1.0f;
    opts->slot1_on = 1;
    opts->slot2_on = 1;
    opts->dmr_stereo = 1;
    if (held) {
        opts->dmr_mute_encL = 1; /* dual-slot decoder: the held class applies */
    }
    if (blocked) {
        opts->receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
        opts->receive.filters[DSD_RECEIVE_SLOT].block.bits[0] = UINT64_C(1) << 1;
    }
    init_mbe_state(state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->currentslot = 0;
    state->dmr_enc_class_held[0] = held ? 1U : 0U;

    dsd_decode_clock_use_test(3000000000000ULL);
    processMbeFrame(opts, state, owner_of(state->synctype), imbe_fr, ambe_fr, imbe7100_fr);
    const double now_m = dsd_decode_now_mono_s();
    DSD_MEMSET(out, 0, sizeof(*out));
    const int found = dsd_call_state_get(state, 0U, out) > 0;
    if (blocked) {
        rc |= expect_eq_int(tag, found && out->phase == DSD_CALL_PHASE_ACTIVE, 0);
    } else {
        rc |= expect_eq_int(tag, found && out->phase == DSD_CALL_PHASE_ACTIVE && DSD_SYNC_IS_DMR(out->protocol), 1);
        rc |= expect_eq_int(tag, out->media_updated_m > now_m - 1e-9 && out->media_updated_m < now_m + 1e-9, 1);
        rc |= expect_eq_int(tag, dsd_call_snapshot_anonymous_voice(out, now_m), 1);
        if (held) {
            rc |= expect_eq_int(tag, state->mbe_slot_muted[0], 1);
        }
    }
    dsd_decode_clock_use_system();
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_process_mbe_frame_dmr_anonymous_voice_is_fresh(void) {
    int rc = 0;
    dsd_call_snapshot call;
    rc |= run_anonymous_dmr_frame("dmr-anonymous admitted", 0, 0, &call);
    rc |= run_anonymous_dmr_frame("dmr-anonymous held class muted", 1, 0, &call);
    rc |= run_anonymous_dmr_frame("dmr-anonymous receive denied", 0, 1, &call);
    return rc;
}

static int
test_process_mbe_frame_trunked_mono_bs_fallback_gates_to_granted_slot(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    mbe_parms expected_cur;
    mbe_parms expected_prev;
    mbe_parms expected_prev_enhanced;
    char ambe_fr[4][24] = {{0}};
    char ambe_d[49] = {0};
    float expected_audio[160] = {0};
    short silent_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;
    char wav_path_l[1024];
    char wav_path_r[1024];
    SNDFILE* wav_out_l = create_wav_temp(wav_path_l, sizeof(wav_path_l), "dmr_bs_fallback_l");
    SNDFILE* wav_out_r = create_wav_temp(wav_path_r, sizeof(wav_path_r), "dmr_bs_fallback_r");

    ambe_fr[0][11] = 1;
    ambe_fr[2][20] = 1;

    int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("dmr-bs-fallback fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        mbe_initMbeParms(&expected_cur, &expected_prev, &expected_prev_enhanced);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, ambe_d, &expected_cur, &expected_prev,
                                       &expected_prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("dmr-bs-fallback fixture processes", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_mono = 1;
    opts.dmr_stereo = 1;
    opts.dmr_stereo_wav = 1;
    opts.wav_out_f = wav_out_l;
    opts.wav_out_fR = wav_out_r;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.dmr_stereo = 1;
    state.dmr_mono_slot = 1;

    state.currentslot = 0;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);

    rc |= expect_eq_int("dmr-bs-fallback adjacent slot muted", state.mbe_slot_muted[0], 1);
    rc |= expect_eq_mem("dmr-bs-fallback adjacent slot not staged", state.s_l, silent_audio, sizeof(silent_audio));
    rc |= expect_eq_int("dmr-bs-fallback adjacent slot debug errors", (int)state.debug_audio_errors, 0);

    state.currentslot = 1;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);

    rc |= expect_eq_int("dmr-bs-fallback errs", state.errsR, expected_errs);
    rc |= expect_eq_int("dmr-bs-fallback errs2", state.errs2R, expected_errs2);
    rc |= expect_eq_int("dmr-bs-fallback status", strcmp(state.err_strR, expected_err_str), 0);
    rc |=
        expect_eq_mem("dmr-bs-fallback temp audio", state.audio_out_temp_bufR, expected_audio, sizeof(expected_audio));
    {
        int staged = 1;
        for (int i = 0; i < 160; i++) {
            const short want_s = voice_pcm16(expected_audio[i]);
            staged &= state.s_r[i] == want_s;
        }
        // Float output (-y) stages the slot's short frame through the gain stage too (issue #652).
        rc |= expect_eq_int("dmr-bs-fallback staged right", staged, 1);
    }
    rc |= expect_eq_int("dmr-bs-fallback enc flag", state.mbe_slot_muted[1], 0);
    rc |= expect_eq_int("dmr-bs-fallback debug errors", (int)state.debug_audio_errorsR, state.errs2R);

    if (wav_out_l) {
        sf_write_sync(wav_out_l);
        rc |= expect_eq_int("dmr-bs-fallback slot1 wav frames", (int)sf_seek(wav_out_l, 0, SEEK_END), 0);
        rc |= expect_eq_int("dmr-bs-fallback slot1 wav close", sf_close(wav_out_l), 0);
        (void)remove(wav_path_l);
        opts.wav_out_f = NULL;
    } else {
        rc |= 1;
    }
    if (wav_out_r) {
        sf_write_sync(wav_out_r);
        rc |= expect_eq_int("dmr-bs-fallback slot2 wav frames", (int)sf_seek(wav_out_r, 0, SEEK_END), 160);
        rc |= expect_eq_int("dmr-bs-fallback slot2 wav close", sf_close(wav_out_r), 0);
        (void)remove(wav_path_r);
        opts.wav_out_fR = NULL;
    } else {
        rc |= 1;
    }

    return rc;
}

// A P25 Phase 2 frame on slot 2 is recorded into slot 2's per-call WAV whatever opts->dmr_stereo says (issue #651):
// with dmr_stereo 0 (an AUTO config applied over a -fr session) the mono post path wrote the slot-1 buffer into slot
// 1's file and left slot 2's file empty.
static int
test_process_mbe_frame_p25p2_mono_path_records_slot2_wav(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char ambe_fr[4][24] = {{0}};
    char wav_path_l[1024];
    char wav_path_r[1024];
    SNDFILE* wav_out_l = create_wav_temp(wav_path_l, sizeof(wav_path_l), "p25p2_mono_wav_l");
    SNDFILE* wav_out_r = create_wav_temp(wav_path_r, sizeof(wav_path_r), "p25p2_mono_wav_r");

    ambe_fr[0][11] = 1;
    ambe_fr[2][20] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.dmr_stereo = 0;
    opts.dmr_stereo_wav = 1;
    opts.static_wav_file = 0;
    opts.wav_out_f = wav_out_l;
    opts.wav_out_fR = wav_out_r;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P2_POS;
    state.dmr_stereo = 1;
    state.p25_p2_audio_allowed[1] = 1;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    state.currentslot = 1;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);

    if (wav_out_l) {
        sf_write_sync(wav_out_l);
        rc |= expect_eq_int("p25p2-mono slot1 wav untouched", (int)sf_seek(wav_out_l, 0, SEEK_END), 0);
        rc |= expect_eq_int("p25p2-mono slot1 wav close", sf_close(wav_out_l), 0);
        (void)remove(wav_path_l);
        opts.wav_out_f = NULL;
    } else {
        rc |= 1;
    }
    if (wav_out_r) {
        sf_write_sync(wav_out_r);
        rc |= expect_eq_int("p25p2-mono slot2 wav frames", (int)sf_seek(wav_out_r, 0, SEEK_END), 160);
        rc |= expect_eq_int("p25p2-mono slot2 wav close", sf_close(wav_out_r), 0);
        (void)remove(wav_path_r);
        opts.wav_out_fR = NULL;
    } else {
        rc |= 1;
    }
    return rc;
}

// dsd_state::mbe_short_silenced says whether the current frame's short samples are in s_l/s_r (issue #651): 0 after
// short staging took them, 1 when the vocoder staged silence or skipped short staging.
static int
test_process_mbe_frame_p25p2_short_staging_provenance(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    static short out_s[2][2048];
    static float out_f[2][2048];
    char ambe_fr[4][24] = {{0}};
    ambe_fr[0][11] = 1;
    ambe_fr[2][20] = 1;

    // Stereo post path, clear slot 2: staged, so audio.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.dmr_stereo = 1;
    opts.audio_out = 1;
    opts.dmr_mute_encL = 1;
    opts.dmr_mute_encR = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.audio_out_buf = out_s[0];
    state.audio_out_bufR = out_s[1];
    state.audio_out_buf_p = out_s[0] + 100;
    state.audio_out_buf_pR = out_s[1] + 100;
    state.audio_out_float_buf = out_f[0];
    state.audio_out_float_bufR = out_f[1];
    state.audio_out_float_buf_p = out_f[0] + 100;
    state.audio_out_float_buf_pR = out_f[1] + 100;
    state.synctype = DSD_SYNC_P25P2_POS;
    state.p2_wacn = 1;
    state.p2_sysid = 1;
    state.p2_cc = 1;
    state.payload_algidR = 0x80;
    state.p25_p2_audio_allowed[1] = 1;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    state.mbe_short_silenced[1] = 1U;
    state.currentslot = 1;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("p25p2 clear slot2 short staged", state.mbe_short_silenced[1], 0);

    // Issue #655: the service options' encryption bit with ALGID 0x80 is a clear call by P25's classification, and
    // P25 decides P25: the DMR service-options rule no longer silences it.
    state.dmr_soR = 0x40;
    state.mbe_short_silenced[1] = 1U;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("p25p2 SO 0x40 ALGID 0x80 clear slot2 short staged", state.mbe_short_silenced[1], 0);
    state.dmr_soR = 0;

    // The vocoder mutes an encrypted slot it cannot decrypt: silence, so not audio.
    state.payload_algidR = 0x84;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_BLOCKED;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("p25p2 encrypted slot2 short silenced", state.mbe_short_silenced[1], 1);

    // Mono post path (dmr_stereo 0) with every output off: short staging is skipped, so not this frame's audio.
    opts.dmr_stereo = 0;
    opts.audio_out = 0;
    state.payload_algidR = 0x80;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[1] = 1;
    state.mbe_short_silenced[1] = 0U;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("p25p2 mono skipped short staging", state.mbe_short_silenced[1], 1);

    // Mono post path with output on: staged.
    opts.audio_out = 1;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("p25p2 mono short staged", state.mbe_short_silenced[1], 0);
    return rc;
}

static int
test_process_mbe_frame_dmr_rc4_transforms_left_and_right_slots(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static dsd_state expected_state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char decoded_ambe_d[49] = {0};
    char expected_ambe_d[49] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    // Decode a known active voice frame once so both slots share the same fixture payload.
    int ret = prepare_active_ambe2450_fixture(ambe_fr, decoded_ambe_d, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("dmr-rc4 active fixture", ret, 0);
    if (ret == 0) {
        // The expected left-slot bits are a fixed vector for this RC4/key/drop fixture.
        copy_ambe49(expected_ambe_d, k_dmr_rc4_left_expected_ambe);
        DSD_MEMSET(&expected_state, 0, sizeof(expected_state));
        expected_state.dropL = 11;
        rc |= expect_eq_int("dmr-rc4-left expected drop", expected_state.dropL, 11);
        rc |= expect_eq_int("dmr-rc4-left transformed",
                            memcmp(expected_ambe_d, decoded_ambe_d, sizeof(expected_ambe_d)) != 0, 1);

        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, expected_ambe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("dmr-rc4-left fixture processes", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.payload_algid = 0x21;
    state.R = 0x0102030405ULL;
    state.payload_mi = 0xA1B2C3D4ULL;
    state.dropL = 4;

    // Production processing performs the left-slot transform and stages decoded audio.
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("dmr-rc4-left state drop", state.dropL, expected_state.dropL);
    rc |= expect_eq_int("dmr-rc4-left errs", state.errs, expected_errs);
    rc |= expect_eq_int("dmr-rc4-left errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("dmr-rc4-left status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_int("dmr-rc4-left decryptable", state.mbe_slot_muted[0], 0);
    rc |= expect_eq_mem("dmr-rc4-left temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));

    expected_errs = -1;
    expected_errs2 = -1;
    DSD_MEMSET(decoded_ambe_d, 0, sizeof(decoded_ambe_d));
    DSD_MEMSET(expected_ambe_d, 0, sizeof(expected_ambe_d));
    DSD_MEMSET(expected_audio, 0, sizeof(expected_audio));
    DSD_MEMSET(expected_err_str, 0, sizeof(expected_err_str));
    ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, decoded_ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("dmr-rc4-right fixture decodes", ret >= 0, 1);
    rc |= expect_eq_int("dmr-rc4-right fixture active voice", dmr_ambe49_should_skip_crypto(decoded_ambe_d), 0);
    if (ret >= 0) {
        // The right-slot vector uses an independent key/MI/drop tuple from the left slot.
        copy_ambe49(expected_ambe_d, k_dmr_rc4_right_expected_ambe);
        DSD_MEMSET(&expected_state, 0, sizeof(expected_state));
        expected_state.dropR = 16;
        rc |= expect_eq_int("dmr-rc4-right expected drop", expected_state.dropR, 16);
        rc |= expect_eq_int("dmr-rc4-right transformed",
                            memcmp(expected_ambe_d, decoded_ambe_d, sizeof(expected_ambe_d)) != 0, 1);

        mbe_initMbeParms(&cur2, &prev2, &prev_enhanced2);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, expected_ambe_d, &cur2, &prev2, &prev_enhanced2);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("dmr-rc4-right fixture processes", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 1;
    state.payload_algidR = 0x21;
    state.RR = 0x0A0B0C0D0EULL;
    state.payload_miR = 0x55667788ULL;
    state.dropR = 9;

    // The second production pass verifies right-slot state, error counters, and audio staging.
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("dmr-rc4-right state drop", state.dropR, expected_state.dropR);
    rc |= expect_eq_int("dmr-rc4-right errs", state.errsR, expected_errs);
    rc |= expect_eq_int("dmr-rc4-right errs2", state.errs2R, expected_errs2);
    rc |= expect_eq_int("dmr-rc4-right status", strcmp(state.err_strR, expected_err_str), 0);
    rc |= expect_eq_int("dmr-rc4-right decryptable", state.mbe_slot_muted[1], 0);
    rc |= expect_eq_mem("dmr-rc4-right temp audio", state.audio_out_temp_bufR, expected_audio, sizeof(expected_audio));

    return rc;
}

/* Issue #1123 D5: the DMR RC4 step (ALG 0x21) decrypts a frame unless the vocoder plays it as lost, by the frame's own
   decode result: a soft frame the decoder rejected (MBE_PROCESS_FLAG_SOFT_REJECTED), whatever its reliability-weighted
   C0 count, or one with a C0 count of 4 or more, which a hard frame's verdict alone always was. A frame left as
   received still takes its 7 bytes of keystream, so the trusted frame after it decrypts at its own place. The bits are
   read back from the slot's MBE capture, which records the parameters synthesis got. The parameter vector is no
   silence pattern and has bit 24 set, so the silence and zero-tail test (dmr_ambe49_should_skip_crypto()) lets every
   frame reach the RC4 step. */
enum { RC4_GATE_FRAMES = 2 };

typedef struct {
    int soft;
    char hard[4][24];
    dsd_vocoder_soft_bit soft_fr[4][24];
} rc4_gate_frame;

/* RC4 written out here, apart from the decoder's: @p drop keystream bytes dropped, then 7 XORed over the 49 bits
   packed MSB first (the last bit in the top of the seventh byte). */
static void
rc4_gate_reference_xor(int drop, const uint8_t key[9], const char in[49], char out[49]) {
    uint8_t s[256];
    for (int i = 0; i < 256; i++) {
        s[i] = (uint8_t)i;
    }
    for (int i = 0, j = 0; i < 256; i++) {
        j = (j + s[i] + key[i % 9]) & 0xFF;
        const uint8_t t = s[i];
        s[i] = s[j];
        s[j] = t;
    }
    uint8_t ks[7] = {0};
    for (int n = 0, i = 0, j = 0; n < drop + 7; n++) {
        i = (i + 1) & 0xFF;
        j = (j + s[i]) & 0xFF;
        const uint8_t t = s[i];
        s[i] = s[j];
        s[j] = t;
        if (n >= drop) {
            ks[n - drop] = s[(s[i] + s[j]) & 0xFF];
        }
    }
    for (int k = 0; k < 49; k++) {
        out[k] = (char)((in[k] & 1) ^ ((ks[k / 8] >> (7 - (k % 8))) & 1));
    }
}

static void
rc4_gate_key(uint64_t key, uint32_t mi, uint8_t out[9]) {
    for (int i = 0; i < 5; i++) {
        out[i] = (uint8_t)((key >> (8 * (4 - i))) & 0xFFU);
    }
    for (int i = 0; i < 4; i++) {
        out[5 + i] = (uint8_t)((mi >> (8 * (3 - i))) & 0xFFU);
    }
}

static void
rc4_gate_to_mbelib(dsd_vocoder_soft_bit src[4][24], mbe_soft_bit dst[4][24]) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            dst[row][bit].bit = src[row][bit].bit;
            dst[row][bit].reliability = src[row][bit].reliability;
        }
    }
}

/* The parameters a frame decodes to and whether the vocoder plays it as lost, from mbelib's own decoders. */
static int
rc4_gate_decode(rc4_gate_frame* frame, char params[49], int* lost) {
    mbe_process_result result;
    int ret;
    if (frame->soft) {
        mbe_soft_bit fr[4][24];
        rc4_gate_to_mbelib(frame->soft_fr, fr);
        ret = mbe_decodeAmbe3600x2450SoftFrame((const mbe_soft_bit(*)[24])fr, params, &result);
    } else {
        ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])frame->hard, params, &result);
    }
    *lost = (result.flags & MBE_PROCESS_FLAG_SOFT_REJECTED) != 0U || result.c0_errors >= 4;
    return ret;
}

/* The @p count records of the slot's MBE capture @p out (closed here) hold the bits @p want says, frame by frame. */
static int
expect_rc4_gate_records(const char* tag, FILE* out, char want[RC4_GATE_FRAMES][49], int count) {
    char label[128];
    int rc = 0;
    uint8_t record[8 * RC4_GATE_FRAMES] = {0};
    size_t got = 0U;
    if (fflush(out) == 0 && fseek(out, 0, SEEK_SET) == 0) {
        got = fread(record, 1U, sizeof(record), out);
    }
    fclose(out);
    DSD_SNPRINTF(label, sizeof(label), "%s records", tag);
    rc |= expect_eq_int(label, (int)got, 8 * count);
    for (int f = 0; f < count && ((size_t)f * 8U) + 8U <= got; f++) {
        char bits[49];
        for (int k = 0; k < 48; k++) {
            bits[k] = (char)((record[8 * f + 1 + (k / 8)] >> (7 - (k % 8))) & 1U);
        }
        bits[48] = (char)(record[8 * f + 7] & DSD_MBE_AMB_TAIL_BIT);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d recorded bits", tag, f);
        rc |= expect_eq_mem(label, bits, want[f], sizeof(bits));
    }
    return rc;
}

/* Runs @p frames through slot @p slot's RC4 step, positioned from @p pos (positions pos, pos + 1, ...) or, with @p pos
   below 0, sequentially from the slot's keystream offset @p drop; checks each frame's recorded bits and the offset
   after it. */
static int
run_rc4_gate(const char* tag, int slot, int pos, int drop, rc4_gate_frame* frames, int count) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char label[128];
    int rc = 0;
    char path[1024];
    const int fd = opts != NULL && state != NULL ? dsd_test_mkstemp(path, sizeof(path), "dmr_rc4_gate") : -1;
    FILE* out = fd >= 0 ? dsd_test_fdopen(fd, "w+b") : NULL;
    if (out == NULL) {
        if (fd >= 0) {
            dsd_close(fd);
            (void)remove(path);
        }
        free(state);
        free(opts);
        return expect_eq_int("rc4-gate capture file", 0, 1);
    }

    const uint64_t key = slot ? 0x0A0B0C0D0EULL : 0x0102030405ULL;
    const uint32_t mi = slot ? 0x55667788U : 0xA1B2C3D4U;
    uint8_t rckey[9];
    rc4_gate_key(key, mi, rckey);

    DSD_MEMSET(opts, 0, sizeof(*opts));
    pass_through_voice_chain(opts);
    opts->floating_point = 1;
    opts->dmr_stereo = 1;
    init_mbe_state(state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->currentslot = slot;
    if (slot) {
        opts->mbe_out_fR = out;
        state->payload_algidR = 0x21;
        state->RR = key;
        state->payload_miR = mi;
        state->dropR = drop;
    } else {
        opts->mbe_out_f = out;
        state->payload_algid = 0x21;
        state->R = key;
        state->payload_mi = mi;
        state->dropL = drop;
    }

    char want[RC4_GATE_FRAMES][49];
    int want_drop[RC4_GATE_FRAMES];
    int keystream_at = drop;
    for (int f = 0; f < count && f < RC4_GATE_FRAMES; f++) {
        char params[49];
        int lost = 0;
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d decodes", tag, f);
        rc |= expect_eq_int(label, rc4_gate_decode(&frames[f], params, &lost) >= 0, 1);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d reaches the RC4 step", tag, f);
        rc |= expect_eq_int(label, dmr_ambe49_should_skip_crypto(params), 0);
        if (pos >= 0) {
            keystream_at = 256 + 7 * (pos + f);
            state->dmr_voice_ks_pos[slot] = pos + f + 1;
        }
        if (lost) {
            DSD_MEMCPY(want[f], params, sizeof(want[f]));
        } else {
            rc4_gate_reference_xor(keystream_at, rckey, params, want[f]);
        }
        keystream_at += 7;
        want_drop[f] = keystream_at;

        if (frames[f].soft) {
            processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_DMR, NULL, frames[f].soft_fr, NULL);
        } else {
            processMbeFrame(opts, state, DSD_VOICE_PROTOCOL_DMR, NULL, frames[f].hard, NULL);
        }
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d keystream offset", tag, f);
        rc |= expect_eq_int(label, slot ? state->dropR : state->dropL, want_drop[f]);
    }

    rc |= expect_rc4_gate_records(tag, out, want, count);
    opts->mbe_out_f = NULL;
    opts->mbe_out_fR = NULL;
    (void)remove(path);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static void
rc4_gate_soft_frame(rc4_gate_frame* frame, char fr[4][24], uint8_t reliability) {
    frame->soft = 1;
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            frame->soft_fr[row][bit].bit = (uint8_t)(fr[row][bit] & 1);
            frame->soft_fr[row][bit].reliability = reliability;
        }
    }
}

static void
rc4_gate_hard_frame(rc4_gate_frame* frame, char fr[4][24]) {
    frame->soft = 0;
    DSD_MEMCPY(frame->hard, fr, sizeof(frame->hard));
}

static int
test_process_mbe_frame_dmr_rc4_gate_follows_the_frames_verdict(void) {
    int rc = 0;
    char params[49] = {0};
    for (int i = 0; i < 49; i++) {
        params[i] = (char)((i * 7 + 3) % 5 == 0);
    }
    params[2] = 1;
    params[8] = 1;
    params[24] = 1;
    char clean[4][24] = {{0}};
    char next_clean[4][24] = {{0}};
    rc |= expect_eq_int("rc4-gate encodes", mbe_encodeAmbe3600x2450Frame(params, clean) >= 0, 1);
    params[30] ^= 1;
    rc |= expect_eq_int("rc4-gate encodes the next", mbe_encodeAmbe3600x2450Frame(params, next_clean) >= 0, 1);

    /* (a) Three C0 and three C1 cells changed at full confidence: both words decode, C0 counts 3, and the soft decoder
       rejects the frame. (b) Four C0 cells changed at 230: the soft decode recovers the frame and counts 4, with no
       verdict against it. (d) The hard frames with three and four C0 errors. */
    static const int c0_three[3] = {1, 3, 7};
    static const int c1_three[3] = {1, 3, 7};
    static const int c0_four[4] = {1, 3, 7, 8};
    char damaged[4][24];
    rc4_gate_frame frames[RC4_GATE_FRAMES];
    rc4_gate_soft_frame(&frames[1], next_clean, 255U);

    struct {
        const char* tag;
        int kind;
        int lost;
    } cases[] = {
        {"rc4-gate rejected soft", 0, 1},
        {"rc4-gate soft c0 four", 1, 1},
        {"rc4-gate hard c0 three", 2, 0},
        {"rc4-gate hard c0 four", 3, 1},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        DSD_MEMCPY(damaged, clean, sizeof(damaged));
        if (cases[c].kind == 0) {
            for (int i = 0; i < 3; i++) {
                damaged[0][c0_three[i]] ^= 1;
                damaged[1][c1_three[i]] ^= 1;
            }
            rc4_gate_soft_frame(&frames[0], damaged, 255U);
        } else if (cases[c].kind == 1) {
            rc4_gate_soft_frame(&frames[0], clean, 255U);
            for (int i = 0; i < 4; i++) {
                frames[0].soft_fr[0][c0_four[i]].bit ^= 1U;
                frames[0].soft_fr[0][c0_four[i]].reliability = 230U;
            }
        } else {
            const int n = cases[c].kind == 2 ? 3 : 4;
            for (int i = 0; i < n; i++) {
                damaged[0][c0_four[i]] ^= 1;
            }
            rc4_gate_hard_frame(&frames[0], damaged);
        }

        /* The fixture is what it says: the frame's verdict, from mbelib's decoder. */
        char decoded[49];
        int lost = -1;
        (void)rc4_gate_decode(&frames[0], decoded, &lost);
        char label[128];
        DSD_SNPRINTF(label, sizeof(label), "%s fixture verdict", cases[c].tag);
        rc |= expect_eq_int(label, lost, cases[c].lost);
        if (cases[c].kind == 0) {
            mbe_soft_bit fr[4][24];
            mbe_process_result result;
            rc4_gate_to_mbelib(frames[0].soft_fr, fr);
            (void)mbe_decodeAmbe3600x2450SoftFrame((const mbe_soft_bit(*)[24])fr, decoded, &result);
            rc |= expect_eq_int("rc4-gate rejected soft counts C0 under 4", result.c0_errors < 4, 1);
        }

        for (int slot = 0; slot < 2; slot++) {
            DSD_SNPRINTF(label, sizeof(label), "%s slot %d positioned", cases[c].tag, slot + 1);
            rc |= run_rc4_gate(label, slot, 4, 0, frames, RC4_GATE_FRAMES);
            DSD_SNPRINTF(label, sizeof(label), "%s slot %d sequential", cases[c].tag, slot + 1);
            rc |= run_rc4_gate(label, slot, -1, 11 + slot, frames, RC4_GATE_FRAMES);
        }
    }
    return rc;
}

/* Ordinary BP follows signalling; forced BP also transforms frames marked clear.
 * Exercise the production voice path in both slots with the same decoded fixture. */
static int
test_process_mbe_frame_mixed_clear_and_bp(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    static mbe_parms cur, prev, enhanced, cur2, prev2, enhanced2;
    mbe_parms expected_cur, expected_prev, expected_enhanced;
    char imbe[8][23] = {{0}}, ambe[4][24] = {{0}}, imbe7100[7][24] = {{0}};
    int rc = 0;
    for (int slot = 0; slot < 2; slot++) {
        for (int scenario = 0; scenario < 3; scenario++) {
            char decoded[49], expected[49];
            int errs = 0, errs2 = 0;
            mbe_process_result result;
            rc |= prepare_active_ambe2450_fixture(ambe, decoded, &errs, &errs2, &result);
            DSD_MEMCPY(expected, decoded, sizeof(expected));
            if (scenario != 0) {
                rc |= dmr_basic_privacy_apply_frame49(1, expected) != 1;
            }
            float expected_audio[160];
            char expected_error[96];
            mbe_initMbeParms(&expected_cur, &expected_prev, &expected_enhanced);
            int ret = mbe_processAmbe2450Dataf(expected_audio, &result, expected, &expected_cur, &expected_prev,
                                               &expected_enhanced);
            store_expected_process_status(ret, expected_audio, &errs, &errs2, expected_error, sizeof(expected_error),
                                          &result);
            init_mbe_state(state, &cur, &prev, &enhanced, &cur2, &prev2, &enhanced2);
            pass_through_voice_chain(opts);
            opts->floating_point = 1;
            opts->audio_gain = 1.0f;
            opts->audio_gainR = 1.0f;
            opts->dmr_stereo = 1;
            state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
            state->currentslot = slot;
            state->K = 1;
            state->M = scenario == 2;
            state->dmr_fid = state->dmr_fidR = 0x10;
            state->dmr_so = state->dmr_soR = scenario == 1 ? 0x40 : 0;
            processMbeFrame(opts, state, owner_of(state->synctype), imbe, ambe, imbe7100);
            rc |= expect_eq_int("mixed clear/BP errs", slot ? state->errsR : state->errs, errs);
            rc |= expect_eq_int("mixed clear/BP errs2", slot ? state->errs2R : state->errs2, errs2);
            rc |= expect_eq_int("mixed clear/BP status",
                                strcmp(slot ? state->err_strR : state->err_str, expected_error), 0);
            const float* actual = slot ? state->audio_out_temp_bufR : state->audio_out_temp_buf;
            const short* staged = slot ? state->s_r : state->s_l;
            for (int sample = 0; sample < 160; sample++) {
                float difference = actual[sample] - expected_audio[sample];
                const short want_s = voice_pcm16(expected_audio[sample]);
                if (!(difference >= -0.000001f && difference <= 0.000001f) || staged[sample] != want_s) {
                    rc = 1;
                }
            }
            rc |= state->mbe_slot_muted[slot] != 0;
        }
    }
    if (rc) {
        DSD_FPRINTF(stderr, "mixed clear/BP production processing regression\n");
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #890: the scan's voice credit is decoded speech the chain could play, in every protocol. A DMR frame whose call
 * is encrypted with no key decodes as speech (the FEC holds on the ciphertext) but cannot be decrypted: no checked
 * media, whatever --scan-voice-only would make of it. The same frame clear, or decrypted with its Basic Privacy key,
 * is checked media. */
static int
test_process_mbe_frame_dmr_undecryptable_speech_earns_no_checked_media(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    static mbe_parms cur, prev, enhanced, cur2, prev2, enhanced2;
    char imbe[8][23] = {{0}}, ambe[4][24] = {{0}}, imbe7100[7][24] = {{0}};
    int rc = 0;
    static const char* const names[] = {"dmr clear", "dmr encrypted, no key", "dmr encrypted, key"};
    for (int scenario = 0; scenario < 3; scenario++) {
        char decoded[49];
        int errs = 0, errs2 = 0;
        mbe_process_result result;
        rc |= prepare_active_ambe2450_fixture(ambe, decoded, &errs, &errs2, &result);
        init_mbe_state(state, &cur, &prev, &enhanced, &cur2, &prev2, &enhanced2);
        DSD_MEMSET(opts, 0, sizeof(*opts));
        pass_through_voice_chain(opts);
        opts->floating_point = 1;
        opts->audio_gain = 1.0f;
        opts->audio_gainR = 1.0f;
        opts->trunk_scan_enabled = 1;
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state->currentslot = 0;
        state->K = scenario == 2 ? 1 : 0;
        state->dmr_fid = state->dmr_fidR = 0x10;
        state->dmr_so = state->dmr_soR = scenario == 0 ? 0 : 0x40;
        dsd_decode_clock_use_test(3000000000000ULL);
        for (int f = 0; f < 8; f++) {
            dsd_decode_clock_test_set_ns(3000000000000ULL + ((uint64_t)f * 20000000ULL));
            processMbeFrame(opts, state, owner_of(state->synctype), imbe, ambe, imbe7100);
        }
        dsd_call_snapshot call;
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "%s: a call with media", names[scenario]);
        rc |= expect_eq_int(label, dsd_call_state_get(state, 0U, &call) > 0 && call.media_updated_m > 0.0, 1);
        DSD_SNPRINTF(label, sizeof label, "%s: checked media", names[scenario]);
        rc |= expect_eq_int(label, call.checked_media_updated_m > 0.0, scenario != 1);
        dsd_decode_clock_use_system();
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
    return rc;
}

static int
test_process_mbe_frame_dmr_reverse_mute_preserves_p25_override(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};

    ambe_fr[0][2] = 1;
    ambe_fr[2][15] = 1;

    // Issue #657: -q flips the frame's verdict and leaves the user's encrypted-audio mute options as set.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.reverse_mute = 1;
    opts.unmute_encrypted_p25 = 1;
    opts.dmr_mute_encL = 0;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    // -q mutes the clear call and writes no option (issue #655).
    rc |= expect_eq_int("reverse-mute-left-enc", state.mbe_slot_muted[0], 1);
    rc |= expect_eq_int("reverse-mute-left-mute", opts.dmr_mute_encL, 0);
    rc |= expect_eq_int("reverse-mute-left-preserves-p25-override", opts.unmute_encrypted_p25, 1);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.reverse_mute = 1;
    opts.dmr_mute_encR = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 1;
    state.dmr_soR = 0x40;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("reverse-mute-right-enc", state.mbe_slot_muted[1], 0);
    rc |= expect_eq_int("reverse-mute-right-mute", opts.dmr_mute_encR, 1);
    rc |= expect_eq_int("reverse-mute-right-preserves-p25-override", opts.unmute_encrypted_p25, 0);

    return rc;
}

static int
test_process_mbe_frame_dmr_missing_alg_key_unmutes_slots(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};

    ambe_fr[0][6] = 1;
    ambe_fr[2][18] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.dmr_mute_encL = 1;
    opts.dmr_mute_encR = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.dmr_so = 0x40;
    state.R = 0x123456789AULL;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    // No ALG ID: loaded scalar material counts as decrypting the call, as the LC and PI classification count it
    // (dsd_dmr_missing_alg_key_can_decrypt()), with encrypted audio muted; the mute stays the user's.
    rc |= expect_eq_int("missing-alg-left-unmuted", state.mbe_slot_muted[0], 0);
    rc |= expect_eq_int("missing-alg-left-mute-flag", opts.dmr_mute_encL, 1);
    rc |= expect_eq_int("missing-alg-left-debug", (int)state.debug_audio_errors, state.errs2);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.dmr_mute_encL = 1;
    opts.dmr_mute_encR = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 1;
    state.dmr_soR = 0x40;
    state.RR = 0x2233445566ULL;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("missing-alg-right-unmuted", state.mbe_slot_muted[1], 0);
    rc |= expect_eq_int("missing-alg-right-mute-flag", opts.dmr_mute_encR, 1);
    rc |= expect_eq_int("missing-alg-right-debug", (int)state.debug_audio_errorsR, state.errs2R);

    return rc;
}

static int
test_process_mbe_frame_dmr_post_decode_gates_override_enc_flags(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};

    ambe_fr[1][8] = 1;
    ambe_fr[3][21] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.payload_algid = 0x7E;
    state.baofeng_ap = 1;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("forced-clear-left-enc", state.mbe_slot_muted[0], 0);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P2_POS;
    state.currentslot = 1;
    state.payload_algidR = 0x80;
    state.p25_p2_audio_allowed[1] = 1;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    // P25 Phase 2 is judged by P25's rule: a call it has not classified clear or decryptable stays muted.
    rc |= expect_eq_int("p25p2-metadata-gate-right-enc", state.mbe_slot_muted[1], 1);
    rc |= expect_eq_int("p25p2-metadata-gate-history-len", state.p25_p2_voice_err_hist_len, 50);
    rc |= expect_eq_int("p25p2-metadata-gate-history-pos", state.p25_p2_voice_err_hist_pos[1], 1);

    return rc;
}

/* Issue #574: whether the code under test noted the audible-audio stamp since dmr_stamp_clear(). main() arms it. */
static void
dmr_stamp_clear(void) {
    dsd_audio_activity_reset();
}

static int
dmr_stamp_noted(void) {
    uint64_t stamp = 0U;
    dsd_audio_activity_read(&stamp, NULL);
    return stamp != 0U;
}

/* What a stereo DMR mix emitted: its blocks, and per channel the signs its samples took (1 positive, 2 negative). A
   one-channel 16-bit mix also keeps its samples. */
static int g_dmr_mix_blocks = 0;
static int g_dmr_mix_signs[2];
static short g_dmr_mix_mono[3 * 160];
static size_t g_dmr_mix_mono_count = 0;

static void
dmr_mix_capture_blast(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)state;
    g_dmr_mix_blocks++;
    if (data == NULL) {
        return;
    }
    const size_t width = opts->floating_point ? sizeof(float) : sizeof(short);
    if (!opts->floating_point && opts->pulse_digi_out_channels == 1 && nsam == 160U * sizeof(short)
        && g_dmr_mix_mono_count + 160U <= sizeof(g_dmr_mix_mono) / sizeof(g_dmr_mix_mono[0])) {
        DSD_MEMCPY(&g_dmr_mix_mono[g_dmr_mix_mono_count], data, nsam);
        g_dmr_mix_mono_count += 160U;
    }
    for (size_t i = 0U; i < nsam / width; i++) {
        const float v = opts->floating_point ? ((const float*)data)[i] : (float)((const short*)data)[i];
        if (v > 1e-6f) {
            g_dmr_mix_signs[i & 1U] |= 1;
        } else if (v < -1e-6f) {
            g_dmr_mix_signs[i & 1U] |= 2;
        }
    }
}

static void
dmr_mix_run(dsd_opts* opts, dsd_state* state) {
    dsd_udp_audio_hooks hooks = {0};
    hooks.blast = dmr_mix_capture_blast;
    g_dmr_mix_blocks = 0;
    g_dmr_mix_signs[0] = 0;
    g_dmr_mix_signs[1] = 0;
    g_dmr_mix_mono_count = 0;
    dmr_stamp_clear();
    dsd_udp_audio_hooks_set(hooks);
    playSynthesizedVoiceSS3(opts, state);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
}

static dsd_opts*
dmr_mix_new_opts(int floating_point, int reverse_mute) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (opts) {
        initOpts(opts);
        opts->audio_out = 1;
        opts->audio_out_type = 8;
        opts->use_hpf_d = 0;
        opts->floating_point = floating_point;
        opts->reverse_mute = reverse_mute;
    }
    return opts;
}

// One frame through the vocoder on @p slot, staged as the DMR BS voice burst stages it for the stereo mixes.
static void
dmr_mix_stage_frame(dsd_opts* opts, dsd_state* state, int slot, int frame) {
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    ambe_fr[0][2] = 1;
    ambe_fr[2][15] = 1;
    state->currentslot = slot;
    processMbeFrame(opts, state, owner_of(state->synctype), imbe_fr, ambe_fr, imbe7100_fr);
    dsd_dmr_mix_store_frame(state, slot, frame);
}

static short
dmr_mix_abs_s16(short v) {
    return v < -32767 ? (short)32767 : (short)(v < 0 ? -v : v);
}

// Marks what each slot staged by sign, slot 1 positive and slot 2 negative, so the mix shows which slot each channel
// carries. Samples the vocoder never staged stay zero.
static void
dmr_mix_tag_slots(dsd_state* state) {
    for (int j = 0; j < 3; j++) {
        for (int i = 0; i < 160; i++) {
            state->s_l4[j][i] = dmr_mix_abs_s16(state->s_l4[j][i]);
            state->s_r4[j][i] = (short)-dmr_mix_abs_s16(state->s_r4[j][i]);
        }
    }
}

/* Issues #574 and #655: the shared stereo DMR mixer follows the vocoder's slot verdict in both output formats.
 * Without -q a clear slot plays and an encrypted one without a key does not, unless the user turned the encrypted-audio
 * mute off (dmr_mute_encL/R 0), which both mixes honor alike. -q plays an encrypted slot, decryptable or not, and mutes
 * a clear one. Forced privacy (Baofeng AP, CSI EE, the Kenwood scrambler) decrypts a slot whose voice carries the
 * encryption bit, so it plays with or without -q; a slot without the bit is clear, and -q mutes it. Each channel is
 * checked for the slot it carries: its own when audible, the audible companion's when muted (the mixes mirror one
 * audible slot into both channels). */
static const char* const k_dmr_mix_modes[] = {"clear/encrypted", "baofeng_ap", "csi_ee", "ken_sc"};

// One row: @p mode indexes k_dmr_mix_modes, @p so holds each slot's service options.
static int
dmr_mix_check_row(int mode, int reverse_mute, int unmute_encrypted, int floating_point, const int so[2]) {
    dsd_opts* opts = dmr_mix_new_opts(floating_point, reverse_mute);
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    opts->dmr_mute_encL = unmute_encrypted ? 0 : 1;
    opts->dmr_mute_encR = unmute_encrypted ? 0 : 1;
    initState(state);
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->dmrburstL = 16;
    state->dmrburstR = 16;
    state->baofeng_ap = mode == 1 ? 1 : 0;
    state->csi_ee = mode == 2 ? 1 : 0;
    state->ken_sc = mode == 3 ? 1 : 0;
    state->dmr_so = so[0];
    state->dmr_soR = so[1];
    for (int slot = 0; slot < 2; slot++) {
        for (int frame = 0; frame < 3; frame++) {
            dmr_mix_stage_frame(opts, state, slot, frame);
        }
    }
    dmr_mix_tag_slots(state);
    dmr_mix_run(opts, state);

    int audible[2];
    for (int slot = 0; slot < 2; slot++) {
        const int clear = so[slot] == 0;
        // A forced mode decrypts an encrypted call, which -q then keeps audible as an encrypted call (issue #655).
        const int decryptable = !clear && mode != 0;
        audible[slot] = reverse_mute ? !clear : (clear || decryptable || unmute_encrypted);
    }
    const int any = audible[0] || audible[1];
    const int want_left = audible[0] ? 1 : (audible[1] ? 2 : 0);
    const int want_right = audible[1] ? 2 : (audible[0] ? 1 : 0);
    char tag[128];
    DSD_SNPRINTF(tag, sizeof(tag), "dmr mix %s %s so=0x%02X/0x%02X reverse_mute=%d unmute_encrypted=%d",
                 k_dmr_mix_modes[mode], floating_point ? "SS3 -y" : "SS3", so[0], so[1], reverse_mute,
                 unmute_encrypted);
    char check[192];
    int rc = 0;
    DSD_SNPRINTF(check, sizeof(check), "%s blocks", tag);
    rc |= expect_eq_int(check, g_dmr_mix_blocks, any ? 3 : 0);
    DSD_SNPRINTF(check, sizeof(check), "%s left channel slot signs", tag);
    rc |= expect_eq_int(check, g_dmr_mix_signs[0], want_left);
    DSD_SNPRINTF(check, sizeof(check), "%s right channel slot signs", tag);
    rc |= expect_eq_int(check, g_dmr_mix_signs[1], want_right);
    // The mix stamps audible audio exactly when it plays a slot the vocoder just staged.
    DSD_SNPRINTF(check, sizeof(check), "%s stamp", tag);
    rc |= expect_eq_int(check, dmr_stamp_noted(), any);
    freeState(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_dmr_stereo_mixes_follow_vocoder_slot_verdict(void) {
    static const int service_options[][2] = {{0x00, 0x00}, {0x40, 0x40}, {0x00, 0x40}, {0x40, 0x00}};
    int rc = 0;
    for (int mode = 0; mode < 4; mode++) {
        for (int reverse_mute = 0; reverse_mute <= 1; reverse_mute++) {
            for (int unmute_encrypted = 0; unmute_encrypted <= 1; unmute_encrypted++) {
                for (int floating_point = 1; floating_point >= 0; floating_point--) {
                    for (size_t so = 0U; so < sizeof(service_options) / sizeof(service_options[0]); so++) {
                        rc |= dmr_mix_check_row(mode, reverse_mute, unmute_encrypted, floating_point,
                                                service_options[so]);
                    }
                }
            }
        }
    }
    return rc;
}

static void remove_capture_dir(const char* dir);

// Where the slot 1 MBE capture (-d) stands: its file's write position, or -1 while no frame created it.
static long
dmr_capture_position(const dsd_opts* opts) {
    return opts->mbe_out_f ? ftell(opts->mbe_out_f) : -1L;
}

/* Issue #657: a call the vocoder decrypts (AES keystream, or the talkgroup key autoload) leaves the user's
 * encrypted-audio mute options as set, so the next call on the slot, encrypted with a key that is not loaded, stays
 * muted: FS3 and SS3 play nothing of it, the vocoder stages it as silence, its per-call WAV gate denies it and MBE
 * capture (-d) writes none of its frames. Before, the decrypted call cleared dmr_mute_encL for the rest of the
 * session. */
static int
dmr_decrypted_then_undecryptable_row(int floating_point, int autoload) {
    dsd_opts* opts = dmr_mix_new_opts(floating_point, 0);
    dsd_state* state = calloc(1, sizeof(*state));
    char dir[DSD_TEST_PATH_MAX];
    if (!opts || !state || !dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_657_capture")) {
        free(opts);
        free(state);
        return 1;
    }
    DSD_SNPRINTF(opts->mbe_out_dir, sizeof opts->mbe_out_dir, "%s", dir);
    initState(state);
    char tag[160];
    int rc = 0;
    const char* mix = floating_point ? "SS3 -y" : "SS3";
    const char* how = autoload ? "autoload" : "aes";
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->dmrburstL = 16;
    state->dmrburstR = 16;
    // Slot 2 carries an encrypted call nothing decrypts, so it never plays and only slot 1 can.
    state->mbe_slot_muted[1] = 1;
    if (autoload) {
        // Basic privacy (no ALG ID) on a talkgroup with a key row: the autoload loads the row's key.
        const dsd_call_observation call = {
            .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 4242U,
            .ota_source_id = 77U,
        };
        (void)dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN);
        state->rkey_array[4242U] = 0x1122334455ULL;
        state->dmr_so = 0x40;
        state->dmr_fid = 0x10;
    } else {
        state->payload_algid = 0x24;
        state->aes_key_loaded[0] = 1;
        state->A1[0] = 0x0011223344556677ULL;
        state->A2[0] = 0x8899AABBCCDDEEFFULL;
        state->A3[0] = 0x1021324354657687ULL;
        state->A4[0] = 0x98A9BACBDCEDFE0FULL;
    }
    for (int frame = 0; frame < 3; frame++) {
        dmr_mix_stage_frame(opts, state, 0, frame);
    }
    dmr_mix_tag_slots(state);
    dmr_mix_run(opts, state);
    DSD_SNPRINTF(tag, sizeof(tag), "%s %s decrypted call plays", mix, how);
    rc |= expect_eq_int(tag, g_dmr_mix_signs[0] & 1, 1);
    DSD_SNPRINTF(tag, sizeof(tag), "%s %s decrypted call keeps mute options", mix, how);
    rc |= expect_eq_int(tag, opts->dmr_mute_encL == 1 && opts->dmr_mute_encR == 1, 1);
    const long captured = dmr_capture_position(opts);
    DSD_SNPRINTF(tag, sizeof(tag), "%s %s decrypted call captured", mix, how);
    rc |= expect_eq_int(tag, captured > 0L, 1);

    // The next call on the slot: RC4 (ALG 0x21) with no key loaded.
    if (autoload) {
        (void)dsd_call_state_end(state, 0U, 0.0);
        state->K = 0ULL;
        state->basic_key_present = 0U;
        state->K1 = 0ULL;
        state->H = 0ULL;
        state->hytera_key_segments = 0U;
        state->rkey_array[4242U] = 0ULL;
    }
    state->payload_algid = 0x21;
    state->dmr_so = 0x40;
    state->R = 0ULL;
    state->scalar_key_present[0] = 0;
    state->aes_key_loaded[0] = 0;
    for (int frame = 0; frame < 3; frame++) {
        dmr_mix_stage_frame(opts, state, 0, frame);
    }
    DSD_SNPRINTF(tag, sizeof(tag), "%s %s undecryptable call flagged", mix, how);
    rc |= expect_eq_int(tag, state->mbe_slot_muted[0], 1);
    DSD_SNPRINTF(tag, sizeof(tag), "%s %s undecryptable call not captured", mix, how);
    rc |= expect_eq_int(tag, dmr_capture_position(opts) == captured, 1);
    if (!floating_point) {
        DSD_SNPRINTF(tag, sizeof(tag), "%s %s undecryptable call staged as silence", mix, how);
        rc |= expect_eq_int(tag, state->mbe_short_silenced[0], 1);
    }
    int allow = -1;
    state->currentslot = 0;
    (void)dsd_audio_record_gate_mono(opts, state, &allow);
    DSD_SNPRINTF(tag, sizeof(tag), "%s %s undecryptable call not recorded", mix, how);
    rc |= expect_eq_int(tag, allow, 0);
    dmr_mix_tag_slots(state);
    dmr_mix_run(opts, state);
    DSD_SNPRINTF(tag, sizeof(tag), "%s %s undecryptable call not heard", mix, how);
    rc |= expect_eq_int(tag, g_dmr_mix_blocks, 0);
    closeMbeOutFile(opts, state);
    closeMbeOutFileR(opts, state);
    freeState(state);
    free(state);
    free(opts);
    remove_capture_dir(dir);
    return rc;
}

/* Issue #657: reverse mute (-q) with the user's encrypted-audio mute off still mutes a clear call and plays an
 * undecryptable one, in the vocoder's staging, MBE capture and the per-call WAV gate, without writing the option. */
static int
test_dmr_reverse_mute_with_mute_option_off(void) {
    int rc = 0;
    for (int encrypted = 0; encrypted <= 1; encrypted++) {
        dsd_opts* opts = dmr_mix_new_opts(0, 1);
        dsd_state* state = calloc(1, sizeof(*state));
        char dir[DSD_TEST_PATH_MAX];
        if (!opts || !state || !dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_657_rmute")) {
            free(opts);
            free(state);
            return 1;
        }
        DSD_SNPRINTF(opts->mbe_out_dir, sizeof opts->mbe_out_dir, "%s", dir);
        opts->dmr_mute_encL = 0;
        opts->dmr_mute_encR = 0;
        initState(state);
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state->dmr_so = encrypted ? 0x40 : 0x00;
        dmr_mix_stage_frame(opts, state, 0, 0);
        const char* what = encrypted ? "undecryptable" : "clear";
        char tag[128];
        DSD_SNPRINTF(tag, sizeof(tag), "-q mute option off: %s call staged", what);
        rc |= expect_eq_int(tag, state->mbe_short_silenced[0], encrypted ? 0 : 1);
        DSD_SNPRINTF(tag, sizeof(tag), "-q mute option off: %s call captured", what);
        rc |= expect_eq_int(tag, dmr_capture_position(opts) > 0L, encrypted);
        int allow = -1;
        state->currentslot = 0;
        (void)dsd_audio_record_gate_mono(opts, state, &allow);
        DSD_SNPRINTF(tag, sizeof(tag), "-q mute option off: %s call recorded", what);
        rc |= expect_eq_int(tag, allow, encrypted);
        DSD_SNPRINTF(tag, sizeof(tag), "-q mute option off: %s call keeps the option", what);
        rc |= expect_eq_int(tag, opts->dmr_mute_encL, 0);
        closeMbeOutFile(opts, state);
        freeState(state);
        free(state);
        free(opts);
        remove_capture_dir(dir);
    }
    return rc;
}

/* The Basic Privacy talkgroup key autoload takes an imported zero key as a key, as the same value entered directly is;
 * a talkgroup with nothing imported loads none. */
static int
test_dmr_bp_autoload_imported_zero_key(void) {
    int rc = 0;
    for (int imported = 1; imported >= 0; imported--) {
        dsd_opts* opts = dmr_mix_new_opts(0, 0);
        dsd_state* state = calloc(1, sizeof(*state));
        char dir[DSD_TEST_PATH_MAX];
        if (!opts || !state || !dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_bp_zero")) {
            free(opts);
            free(state);
            return 1;
        }
        DSD_SNPRINTF(opts->mbe_out_dir, sizeof opts->mbe_out_dir, "%s", dir);
        initState(state);
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state->dmrburstL = 16;
        const dsd_call_observation call = {
            .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 4242U,
            .ota_source_id = 77U,
        };
        (void)dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN);
        state->rkey_array[4242U] = 0ULL;
        state->rkey_array_loaded[4242U] = (unsigned char)imported;
        state->dmr_so = 0x40;
        state->dmr_fid = 0x10;
        dmr_mix_stage_frame(opts, state, 0, 0);
        const char* what = imported ? "imported zero" : "absent";
        char tag[128];
        DSD_SNPRINTF(tag, sizeof(tag), "BP autoload %s key present", what);
        rc |= expect_eq_int(tag, dsd_key_basic_present(state), imported);
        DSD_SNPRINTF(tag, sizeof(tag), "BP autoload %s key decrypts the frame", what);
        rc |= expect_eq_int(tag, state->mbe_slot_muted[0], imported ? 0 : 1);
        closeMbeOutFile(opts, state);
        freeState(state);
        free(state);
        free(opts);
        remove_capture_dir(dir);
    }
    return rc;
}

static int
test_dmr_decrypted_call_leaves_mute_options(void) {
    int rc = 0;
    for (int floating_point = 1; floating_point >= 0; floating_point--) {
        for (int autoload = 0; autoload <= 1; autoload++) {
            rc |= dmr_decrypted_then_undecryptable_row(floating_point, autoload);
        }
    }
    return rc;
}

/* Issue #574: the DMR mixes stamp audible audio for the media the vocoder staged on a slot since they last ran, only
 * where that slot plays. dmr_stamp_case() builds a fresh state per case: @p setup stages and gates, the mix runs. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} dmr_stamp_fixture;

static int
dmr_stamp_fixture_open(dmr_stamp_fixture* fx, int floating_point) {
    fx->opts = dmr_mix_new_opts(floating_point, 0);
    fx->state = calloc(1, sizeof(*fx->state));
    if (!fx->opts || !fx->state) {
        free(fx->opts);
        free(fx->state);
        return 0;
    }
    initState(fx->state);
    fx->state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    fx->state->dmrburstL = 16;
    fx->state->dmrburstR = 16;
    return 1;
}

static void
dmr_stamp_fixture_close(dmr_stamp_fixture* fx) {
    freeState(fx->state);
    free(fx->state);
    free(fx->opts);
}

static void
dmr_stamp_stage_burst(dmr_stamp_fixture* fx, int slot) {
    for (int frame = 0; frame < 3; frame++) {
        dmr_mix_stage_frame(fx->opts, fx->state, slot, frame);
    }
}

static int
dmr_stamp_seed_group_call(dsd_state* state, int slot, uint64_t target) {
    const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                       .slot = (uint8_t)slot,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = target,
                                       .policy_target_id = target,
                                       .ota_source_id = 1U};
    return dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) > 0;
}

static int
dmr_stamp_check(const char* mix, const char* what, int want_blocks, int want_stamp) {
    char tag[160];
    DSD_SNPRINTF(tag, sizeof(tag), "dmr stamp %s %s: blocks", mix, what);
    int rc = expect_eq_int(tag, g_dmr_mix_blocks, want_blocks);
    DSD_SNPRINTF(tag, sizeof(tag), "dmr stamp %s %s: stamp", mix, what);
    rc |= expect_eq_int(tag, dmr_stamp_noted(), want_stamp);
    return rc;
}

enum {
    DMR_STAMP_CLEAR = 0,
    DMR_STAMP_ZERO_PCM,
    DMR_STAMP_IDENTITY_LESS,
    DMR_STAMP_SLOT_OFF,
    DMR_STAMP_MONO_OTHER,
    DMR_STAMP_LOCKOUT,
    DMR_STAMP_ENC_LOCKOUT,
    DMR_STAMP_ALLOW_MISS,
    DMR_STAMP_CALL_SKIP,
    DMR_STAMP_MUTED_OUTPUT,
    DMR_STAMP_PURGED,
    DMR_STAMP_REINIT,
    DMR_STAMP_CASES
};

static const char* const k_dmr_stamp_cases[DMR_STAMP_CASES] = {
    "clear slot 1 burst",
    "slot 1 burst of decoded zero samples",
    "identity-less voice epoch",
    "slot 1 switched off",
    "DMR mono playing slot 2",
    "blocked talkgroup",
    "encryption-lockout talkgroup",
    "allow-list miss",
    "skipped call",
    "output muted",
    "slot 1 audio purged",
    "state initialized again",
};

static int
dmr_stamp_case(int c, int floating_point) {
    dmr_stamp_fixture fx;
    if (!dmr_stamp_fixture_open(&fx, floating_point)) {
        return 1;
    }
    dsd_opts* opts = fx.opts;
    dsd_state* state = fx.state;
    int rc = 0;
    int want_blocks = 3;
    int want_stamp = 0;
    if (c == DMR_STAMP_MONO_OTHER) {
        opts->dmr_mono = 1;
        state->dmr_mono_slot = 1;
    }
    if (c == DMR_STAMP_IDENTITY_LESS) {
        // Voice confirmed before any link control names the call: the epoch has no talkgroup yet.
        const dsd_call_observation voice = {
            .protocol = DSD_SYNC_DMR_BS_VOICE_POS, .slot = 0U, .kind = DSD_CALL_KIND_VOICE};
        rc |= expect_eq_int("dmr stamp identity-less epoch",
                            dsd_call_state_observe(state, &voice, DSD_CALL_BOUNDARY_BEGIN) > 0, 1);
        (void)dsd_call_state_update_media(state, 0U, 1, 0.0);
    } else if (c >= DMR_STAMP_LOCKOUT && c <= DMR_STAMP_CALL_SKIP) {
        rc |= expect_eq_int("dmr stamp group call", dmr_stamp_seed_group_call(state, 0, 123U), 1);
    }
    switch (c) {
        case DMR_STAMP_LOCKOUT:
            rc |= expect_eq_int("dmr stamp block", dsd_tg_policy_set_mode(state, 123, 123, "B"), 0);
            break;
        case DMR_STAMP_ENC_LOCKOUT:
            rc |= expect_eq_int("dmr stamp enc lockout", dsd_tg_policy_set_mode(state, 123, 123, "DE"), 0);
            break;
        case DMR_STAMP_ALLOW_MISS:
            // The idle slot 2 (no talkgroup) misses the allow-list too, so nothing plays at all.
            opts->trunk_use_allow_list = 1;
            want_blocks = 0;
            break;
        case DMR_STAMP_CALL_SKIP:
            rc |= expect_eq_int("dmr stamp skip",
                                dsd_tg_policy_call_skip_arm(state, 123U, 1U, 0, dsd_decode_now_mono_s()), 0);
            break;
        default: break;
    }

    dmr_stamp_stage_burst(&fx, 0);

    switch (c) {
        case DMR_STAMP_CLEAR:
        case DMR_STAMP_IDENTITY_LESS: want_stamp = 1; break;
        case DMR_STAMP_ZERO_PCM:
            DSD_MEMSET(state->s_l4, 0, sizeof(state->s_l4));
            want_stamp = 1;
            break;
        case DMR_STAMP_SLOT_OFF: opts->slot1_on = 0; break;
        case DMR_STAMP_MUTED_OUTPUT:
            opts->audio_out = 0;
            want_blocks = 0;
            break;
        case DMR_STAMP_PURGED: dsd_mbe_purge_slot_audio(state, 0); break;
        case DMR_STAMP_REINIT:
            freeState(state);
            initState(state);
            state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
            break;
        default: break;
    }

    dmr_mix_run(opts, state);
    rc |= dmr_stamp_check(floating_point ? "SS3 -y" : "SS3", k_dmr_stamp_cases[c], want_blocks, want_stamp);
    if (want_stamp) {
        // The mix took the slot's media: run again on nothing new, as the skipped-burst path does, it stamps nothing.
        dmr_mix_run(opts, state);
        char what[128];
        DSD_SNPRINTF(what, sizeof(what), "%s, mixed again with nothing new", k_dmr_stamp_cases[c]);
        rc |= dmr_stamp_check(floating_point ? "SS3 -y" : "SS3", what, 3, 0);
    }
    dmr_stamp_fixture_close(&fx);
    return rc;
}

/* A held talkgroup unmutes a slot the vocoder muted. After a clear burst, the call on slot 1 turns encrypted with no
 * key under a hold: SS3 plays the silence the vocoder staged for the muted slot and stamps nothing, in either output
 * format (#652: FS3 played the float frames the vocoder still staged). */
static int
dmr_stamp_held_muted_slot(int floating_point) {
    dmr_stamp_fixture fx;
    if (!dmr_stamp_fixture_open(&fx, floating_point)) {
        return 1;
    }
    const char* mix = floating_point ? "SS3 -y" : "SS3";
    int rc = expect_eq_int("dmr stamp held call", dmr_stamp_seed_group_call(fx.state, 0, 123U), 1);
    fx.state->tg_hold = 123U;
    dmr_stamp_stage_burst(&fx, 0);
    dmr_mix_run(fx.opts, fx.state);
    rc |= dmr_stamp_check(mix, "held clear burst", 3, 1);

    fx.state->dmr_so = 0x40;
    dmr_stamp_stage_burst(&fx, 0);
    rc |= expect_eq_int("dmr stamp held slot muted by the vocoder", fx.state->mbe_slot_muted[0], 1);
    dmr_mix_run(fx.opts, fx.state);
    // A hold decides the talkgroup policy, never encryption (issue #655): the held slot stays muted, and the idle
    // companion is not the held talkgroup, so nothing plays.
    rc |= dmr_stamp_check(mix, "held burst the vocoder muted", 0, 0);
    dmr_stamp_fixture_close(&fx);
    return rc;
}

static int
test_dmr_mixes_stamp_vocoder_media(void) {
    int rc = 0;
    for (int floating_point = 1; floating_point >= 0; floating_point--) {
        for (int c = 0; c < DMR_STAMP_CASES; c++) {
            rc |= dmr_stamp_case(c, floating_point);
        }
        rc |= dmr_stamp_held_muted_slot(floating_point);
    }
    return rc;
}

/* Issue #657: both DMR mixes read the slot switches and the slot preference and never write them. A hold on a
 * switched-off slot's talkgroup leaves it silent (the switch mutes last); with both slots carrying clear voice, the
 * preferred slot plays on both channels in either format, and Auto plays them side by side. Before, SS3 turned the held
 * slot's switch back on and reset the preference to Auto every mix, and FS3 let the hold play the switched-off slot and
 * never applied the preference. */
static int
dmr_mix_hold_and_preference_row(int floating_point, int hold, int pref) {
    dmr_stamp_fixture fx;
    if (!dmr_stamp_fixture_open(&fx, floating_point)) {
        return 1;
    }
    const char* mix = floating_point ? "SS3 -y" : "SS3";
    char tag[160];
    int rc = 0;
    rc |= expect_eq_int("hold/preference slot 1 call", dmr_stamp_seed_group_call(fx.state, 0, 100U), 1);
    rc |= expect_eq_int("hold/preference slot 2 call", dmr_stamp_seed_group_call(fx.state, 1, 200U), 1);
    fx.opts->slot_preference = pref;
    if (hold) {
        fx.state->tg_hold = 100U;
        fx.opts->slot1_on = 0;
    }
    dmr_stamp_stage_burst(&fx, 0);
    dmr_stamp_stage_burst(&fx, 1);
    dmr_mix_tag_slots(fx.state);
    dmr_mix_run(fx.opts, fx.state);
    if (hold) {
        // Slot 2's talkgroup is not held and slot 1 is off: nothing plays.
        DSD_SNPRINTF(tag, sizeof(tag), "%s hold on a switched-off slot plays nothing", mix);
        rc |= expect_eq_int(tag, g_dmr_mix_blocks, 0);
    } else {
        const int want_left = (pref == 1) ? 2 : 1;
        const int want_right = (pref == 0) ? 1 : 2;
        DSD_SNPRINTF(tag, sizeof(tag), "%s preference %d left channel", mix, pref);
        rc |= expect_eq_int(tag, g_dmr_mix_signs[0], want_left);
        DSD_SNPRINTF(tag, sizeof(tag), "%s preference %d right channel", mix, pref);
        rc |= expect_eq_int(tag, g_dmr_mix_signs[1], want_right);
    }
    DSD_SNPRINTF(tag, sizeof(tag), "%s hold=%d preference %d keeps the switches", mix, hold, pref);
    rc |= expect_eq_int(tag, fx.opts->slot1_on == (hold ? 0 : 1) && fx.opts->slot2_on == 1, 1);
    DSD_SNPRINTF(tag, sizeof(tag), "%s hold=%d preference %d keeps the preference", mix, hold, pref);
    rc |= expect_eq_int(tag, fx.opts->slot_preference, pref);
    dmr_stamp_fixture_close(&fx);
    return rc;
}

static int
test_dmr_mixes_keep_slot_switches_and_preference(void) {
    int rc = 0;
    for (int floating_point = 1; floating_point >= 0; floating_point--) {
        for (int pref = 0; pref <= 2; pref++) {
            rc |= dmr_mix_hold_and_preference_row(floating_point, 0, pref);
        }
        rc |= dmr_mix_hold_and_preference_row(floating_point, 1, 2);
    }
    return rc;
}

/* Issue #574: SS3 stamps only what a channel it emits carries. Its output policy can copy one slot over the other: a
 * slot preferred over its companion (by a talkgroup hold, or as the only one on a voice burst) plays on both channels,
 * so the companion's fresh frames it overwrote stamp nothing when the preferred slot staged no media of its own. The
 * mono sink mixes the same buffers after that copy and follows the same rule. */
enum { DMR_SS3_STAGE_NONE = 0, DMR_SS3_STAGE_CLEAR, DMR_SS3_STAGE_MUTED };

static int
test_dmr_ss3_stamps_the_slot_each_channel_carries(void) {
    static const struct {
        const char* tag;
        int hold; // Both slots on the held talkgroup; else no hold and only slot 1 on a voice burst.
        int stage[2];
        int want_stamp;
    } cases[] = {
        // A hold never unmutes a slot the vocoder muted (issue #655), so clear slot 2 fills both channels.
        {"hold on both slots, slot 1 muted by the vocoder, clear slot 2 plays",
         1,
         {DMR_SS3_STAGE_MUTED, DMR_SS3_STAGE_CLEAR},
         1},
        {"slot 1's voice burst preferred, nothing new on it, over clear slot 2",
         0,
         {DMR_SS3_STAGE_NONE, DMR_SS3_STAGE_CLEAR},
         0},
        {"hold prefers clear slot 1 over muted slot 2", 1, {DMR_SS3_STAGE_CLEAR, DMR_SS3_STAGE_MUTED}, 1},
        {"slot 1's voice burst preferred, clear, over clear slot 2", 0, {DMR_SS3_STAGE_CLEAR, DMR_SS3_STAGE_CLEAR}, 1},
    };

    int rc = 0;
    for (int channels = 2; channels >= 1; channels--) {
        for (size_t c = 0U; c < sizeof(cases) / sizeof(cases[0]); c++) {
            dmr_stamp_fixture fx;
            if (!dmr_stamp_fixture_open(&fx, 0)) {
                return 1;
            }
            fx.opts->pulse_digi_out_channels = channels;
            if (cases[c].hold) {
                rc |= expect_eq_int("dmr ss3 copy held call 1", dmr_stamp_seed_group_call(fx.state, 0, 123U), 1);
                rc |= expect_eq_int("dmr ss3 copy held call 2", dmr_stamp_seed_group_call(fx.state, 1, 123U), 1);
                fx.state->tg_hold = 123U;
            } else {
                fx.state->dmrburstR = 0;
            }
            for (int slot = 0; slot < 2; slot++) {
                if (cases[c].stage[slot] == DMR_SS3_STAGE_NONE) {
                    continue;
                }
                const int so = cases[c].stage[slot] == DMR_SS3_STAGE_MUTED ? 0x40 : 0;
                if (slot == 0) {
                    fx.state->dmr_so = so;
                } else {
                    fx.state->dmr_soR = so;
                }
                dmr_stamp_stage_burst(&fx, slot);
            }
            dmr_mix_run(fx.opts, fx.state);
            char tag[192];
            DSD_SNPRINTF(tag, sizeof(tag), "dmr ss3 copy %s, %d channel(s): plays", cases[c].tag, channels);
            rc |= expect_eq_int(tag, g_dmr_mix_blocks, 3);
            DSD_SNPRINTF(tag, sizeof(tag), "dmr ss3 copy %s, %d channel(s): audio emitted", cases[c].tag, channels);
            rc |= expect_eq_int(tag, (g_dmr_mix_signs[0] | g_dmr_mix_signs[1]) != 0, cases[c].want_stamp);
            DSD_SNPRINTF(tag, sizeof(tag), "dmr ss3 copy %s, %d channel(s): stamp", cases[c].tag, channels);
            rc |= expect_eq_int(tag, dmr_stamp_noted(), cases[c].want_stamp);
            dmr_stamp_fixture_close(&fx);
        }
    }
    return rc;
}

/* Three loud voiced AMBE+2 frames on @p slot, staged as the DMR BS voice burst stages them: pitch index 40 and gain
   index 26, which the vocoder synthesizes at about -30 dBFS RMS with a peak near 5300, so two of them still sum under
   the mixer's ceiling. */
static void
dmr_ss3_stage_loud_burst(dmr_stamp_fixture* fx, int slot) {
    char ambe_d[49] = {0};
    char ambe_fr[4][24];
    char imbe_fr[8][23] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    set_ambe2450_b0(ambe_d, 40);
    /* b2, the gain index: ambe_d[8..11] then ambe_d[36], MSB first. */
    static const int k_gain_bits[5] = {8, 9, 10, 11, 36};
    for (int i = 0; i < 5; i++) {
        ambe_d[k_gain_bits[i]] = (char)((26 >> (4 - i)) & 1);
    }
    DSD_MEMSET(ambe_fr, 0, sizeof ambe_fr);
    (void)mbe_encodeAmbe3600x2450Frame(ambe_d, ambe_fr);
    for (int frame = 0; frame < 3; frame++) {
        fx->state->currentslot = slot;
        processMbeFrame(fx->opts, fx->state, owner_of(fx->state->synctype), imbe_fr, ambe_fr, imbe7100_fr);
        dsd_dmr_mix_store_frame(fx->state, slot, frame);
    }
}

static double
s16_level_db(const short* x, size_t n) {
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        sum += (double)x[i] * (double)x[i];
    }
    return 10.0 * log10((sum / (double)n) + 1e-12);
}

/* Issue #518: the one-channel SS3 mix plays the vocoder's frames at their level. A clear talker beside a companion that
 * staged nothing this burst (its last frame clear, so still audible) plays alone at its own level, not averaged with
 * that silence; two clear talkers play their sum, 6.02 dB over one. The frames are loud, so nearly every sample tells
 * a sum from an average, and the level is checked as well as each sample. */
static int
test_dmr_ss3_mono_plays_the_vocoder_level(void) {
    int rc = 0;
    for (int both = 0; both <= 1; both++) {
        dmr_stamp_fixture fx;
        if (!dmr_stamp_fixture_open(&fx, 0)) {
            return 1;
        }
        fx.opts->pulse_digi_out_channels = 1;
        dmr_ss3_stage_loud_burst(&fx, 0);
        if (both) {
            dmr_ss3_stage_loud_burst(&fx, 1);
        }
        static short talker[3 * 160];
        static short want[3 * 160];
        int peak = 0;
        int telling = 0;
        for (int k = 0; k < 3; k++) {
            for (int i = 0; i < 160; i++) {
                const int v = fx.state->s_l4[k][i] + (both ? fx.state->s_r4[k][i] : 0);
                talker[(k * 160) + i] = fx.state->s_l4[k][i];
                want[(k * 160) + i] = (short)v;
                peak = abs(v) > peak ? abs(v) : peak;
                telling += abs(v) >= 2 ? 1 : 0; /* a sum and an average of it differ here */
            }
        }
        const char* tag = both ? "dmr ss3 mono two clear talkers" : "dmr ss3 mono one talker beside a silent slot";
        char check[128];
        // Under the mixer's ceiling, so the limiter leaves the sum as it is.
        DSD_SNPRINTF(check, sizeof(check), "%s: voice staged, under the ceiling", tag);
        rc |= expect_eq_int(check, peak > 0 && peak <= 29204, 1);
        DSD_SNPRINTF(check, sizeof(check), "%s: most samples tell a sum from an average", tag);
        rc |= expect_eq_int(check, telling >= (3 * 160 * 8) / 10, 1);
        dmr_mix_run(fx.opts, fx.state);
        DSD_SNPRINTF(check, sizeof(check), "%s: samples", tag);
        rc |= expect_eq_int(check, (int)g_dmr_mix_mono_count, 3 * 160);
        int mismatches = 0;
        for (size_t i = 0; i < g_dmr_mix_mono_count; i++) {
            mismatches += g_dmr_mix_mono[i] != want[i] ? 1 : 0;
        }
        DSD_SNPRINTF(check, sizeof(check), "%s: at the vocoder's level", tag);
        rc |= expect_eq_int(check, mismatches, 0);
        /* The level over one talker's: 0 dB alone, 6.02 dB for two identical talkers summed (an average would read
           -6.02 and 0 dB). */
        const double over_db = s16_level_db(g_dmr_mix_mono, 3U * 160U) - s16_level_db(talker, 3U * 160U);
        const double want_db = both ? 6.0206 : 0.0;
        if (!(fabs(over_db - want_db) < 0.05)) {
            DSD_FPRINTF(stderr, "%s: level %+.3f dB over one talker, want %+.3f dB\n", tag, over_db, want_db);
            rc = 1;
        }
        dmr_stamp_fixture_close(&fx);
    }
    return rc;
}

/* Issue #574: a Vertex Standard call (ALG 0x07) with a mapped keystream plays in both output formats. The vocoder
 * applies the keystream, clears the slot's encryption flag and also the encryption bit of the service options, so the
 * mix follows it. */
static int
test_dmr_stereo_mixes_play_a_vertex_keystream_call(void) {
    int rc = 0;
    for (int floating_point = 1; floating_point >= 0; floating_point--) {
        dsd_opts* opts = dmr_mix_new_opts(floating_point, 0);
        dsd_state* state = calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initState(state);
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state->dmrburstL = 16;
        state->dmrburstR = 16;
        // One mapped keystream of all-zero bits: applying it leaves the voice as decoded.
        state->vertex_ks_count = 1;
        state->vertex_ks_key[0] = 0x123456ULL;
        state->vertex_ks_mod[0] = 49;
        state->R = 0x123456ULL;
        state->RR = 0x123456ULL;
        state->payload_algid = 0x07;
        state->payload_algidR = 0x07;
        state->dmr_so = 0x40;
        state->dmr_soR = 0x40;
        for (int slot = 0; slot < 2; slot++) {
            for (int frame = 0; frame < 3; frame++) {
                dmr_mix_stage_frame(opts, state, slot, frame);
            }
        }
        const char* mix = floating_point ? "SS3 -y" : "SS3";
        char tag[96];
        DSD_SNPRINTF(tag, sizeof(tag), "vertex %s slot flags cleared", mix);
        rc |= expect_eq_int(tag, state->mbe_slot_muted[0] == 0 && state->mbe_slot_muted[1] == 0, 1);
        DSD_SNPRINTF(tag, sizeof(tag), "vertex %s service-options encryption bits cleared", mix);
        rc |= expect_eq_int(tag, (state->dmr_so & 0x40) == 0 && (state->dmr_soR & 0x40) == 0, 1);
        dmr_mix_tag_slots(state);
        dmr_mix_run(opts, state);
        DSD_SNPRINTF(tag, sizeof(tag), "vertex %s blocks", mix);
        rc |= expect_eq_int(tag, g_dmr_mix_blocks, 3);
        DSD_SNPRINTF(tag, sizeof(tag), "vertex %s left channel carries slot 1", mix);
        rc |= expect_eq_int(tag, g_dmr_mix_signs[0], 1);
        DSD_SNPRINTF(tag, sizeof(tag), "vertex %s right channel carries slot 2", mix);
        rc |= expect_eq_int(tag, g_dmr_mix_signs[1], 2);
        freeState(state);
        free(state);
        free(opts);
    }
    return rc;
}

static int
dmr_mix_any_nonzero_s16(const short* samples, size_t n) {
    for (size_t i = 0U; i < n; i++) {
        if (samples[i] != 0) {
            return 1;
        }
    }
    return 0;
}

/* Issue #574: a DMR slot the vocoder mutes stages silence, never its last frame. The stereo mixes copy each slot's
 * short frame into their superframe buffers every frame, so an unrefreshed frame would replay the last call audio
 * staged on that slot. A talkgroup hold no longer unmutes the slot (issue #655), so the held encrypted slot stays
 * muted; the silence also retires the clear frame's media mark, and a clear frame staged after it marks again. */
static int
test_dmr_muted_slot_stages_silence_not_its_last_frame(void) {
    int rc = 0;
    for (int slot = 0; slot < 2; slot++) {
        dsd_opts* opts = dmr_mix_new_opts(0, 0);
        dsd_state* state = calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initState(state);
        // The fixture's frames decode to near silence after a reset (peaks under one int16 unit by the third): a fixed
        // gain keeps every staged frame audible, which is what the case reads. The level is not what it checks.
        opts->audio_gain = 50.0f;
        opts->audio_gainR = 50.0f;
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        const short* staged = slot == 0 ? state->s_l : state->s_r;
        const char* name = slot == 0 ? "slot 1" : "slot 2";
        char tag[96];

        dmr_mix_stage_frame(opts, state, slot, 0);
        DSD_SNPRINTF(tag, sizeof(tag), "%s clear frame stages samples", name);
        rc |= expect_eq_int(tag, dmr_mix_any_nonzero_s16(staged, 160), 1);

        // The slot's call turns encrypted with no key loaded, and a talkgroup hold covers it.
        if (slot == 0) {
            state->dmr_so = 0x40;
        } else {
            state->dmr_soR = 0x40;
        }
        const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                           .slot = (uint8_t)slot,
                                           .kind = DSD_CALL_KIND_GROUP_VOICE,
                                           .ota_target_id = 123U,
                                           .policy_target_id = 123U,
                                           .ota_source_id = 1U};
        (void)dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN);
        dsd_call_snapshot held;
        DSD_SNPRINTF(tag, sizeof(tag), "%s held call is active", name);
        rc |= expect_eq_int(tag,
                            dsd_call_state_get(state, (uint8_t)slot, &held) > 0 && held.phase == DSD_CALL_PHASE_ACTIVE
                                && held.ota_target_id == 123U,
                            1);
        state->tg_hold = 123U;
        for (int frame = 0; frame < 3; frame++) {
            dmr_mix_stage_frame(opts, state, slot, frame);
        }
        DSD_SNPRINTF(tag, sizeof(tag), "%s encrypted frame is muted", name);
        rc |= expect_eq_int(tag, state->mbe_slot_muted[slot], 1);
        DSD_SNPRINTF(tag, sizeof(tag), "%s muted frame stages silence", name);
        rc |= expect_eq_int(tag, dmr_mix_any_nonzero_s16(staged, 160), 0);

        // The hold decides the talkgroup policy only (issue #655): the held encrypted slot stays muted.
        dmr_mix_run(opts, state);
        DSD_SNPRINTF(tag, sizeof(tag), "%s held muted slot stays muted", name);
        rc |= expect_eq_int(tag, g_dmr_mix_blocks, 0);
        DSD_SNPRINTF(tag, sizeof(tag), "%s held muted slot plays silence, not its last frame", name);
        rc |= expect_eq_int(tag, g_dmr_mix_signs[0] | g_dmr_mix_signs[1], 0);
        DSD_SNPRINTF(tag, sizeof(tag), "%s held muted slot stamps none of the silence it plays", name);
        rc |= expect_eq_int(tag, dmr_stamp_noted(), 0);

        // The call turns clear again: its next frame replaces the silence and is media once more.
        if (slot == 0) {
            state->dmr_so = 0;
        } else {
            state->dmr_soR = 0;
        }
        for (int frame = 0; frame < 2; frame++) {
            dmr_mix_stage_frame(opts, state, slot, frame);
        }
        DSD_SNPRINTF(tag, sizeof(tag), "%s clear again", name);
        rc |= expect_eq_int(tag, state->mbe_slot_muted[slot], 0);
        dmr_mix_run(opts, state);
        DSD_SNPRINTF(tag, sizeof(tag), "%s held slot clear again plays its frames", name);
        rc |= expect_eq_int(tag, g_dmr_mix_blocks == 3 && (g_dmr_mix_signs[0] | g_dmr_mix_signs[1]) != 0, 1);
        DSD_SNPRINTF(tag, sizeof(tag), "%s held slot clear again stamps", name);
        rc |= expect_eq_int(tag, dmr_stamp_noted(), 1);
        freeState(state);
        free(state);
        free(opts);
    }
    return rc;
}

/* Issue #655: the generic -S keystream clears the slot's service options and ALG ID on every frame, so a burst's later
 * frames arrive with no encryption evidence. Under -q every frame -S ran on counts as an encrypted call it decrypted:
 * the whole burst stays audible on both slots, in both mixes, rather than the first frame alone. */
static int
test_dmr_straight_keystream_burst_stays_audible_under_reverse_mute(void) {
    int rc = 0;
    for (int floating_point = 1; floating_point >= 0; floating_point--) {
        dsd_opts* opts = dmr_mix_new_opts(floating_point, 1);
        dsd_state* state = calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initState(state);
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state->dmrburstL = 16;
        state->dmrburstR = 16;
        // An all-zero keystream: applying it leaves the voice as decoded.
        state->straight_ks = 1;
        state->straight_mod = 49;
        state->dmr_so = 0x40;
        state->dmr_soR = 0x40;
        state->payload_algid = 0x21;
        state->payload_algidR = 0x21;
        const char* mix = floating_point ? "SS3 -y" : "SS3";
        char tag[128];
        for (int slot = 0; slot < 2; slot++) {
            for (int frame = 0; frame < 3; frame++) {
                dmr_mix_stage_frame(opts, state, slot, frame);
                DSD_SNPRINTF(tag, sizeof(tag), "-S -q %s slot %d frame %d audible", mix, slot + 1, frame + 1);
                rc |= expect_eq_int(tag, state->mbe_slot_muted[slot], 0);
            }
        }
        dmr_mix_tag_slots(state);
        dmr_mix_run(opts, state);
        DSD_SNPRINTF(tag, sizeof(tag), "-S -q %s blocks", mix);
        rc |= expect_eq_int(tag, g_dmr_mix_blocks, 3);
        DSD_SNPRINTF(tag, sizeof(tag), "-S -q %s left channel", mix);
        rc |= expect_eq_int(tag, g_dmr_mix_signs[0], 1);
        DSD_SNPRINTF(tag, sizeof(tag), "-S -q %s right channel", mix);
        rc |= expect_eq_int(tag, g_dmr_mix_signs[1], 2);
        freeState(state);
        free(state);
        free(opts);
    }
    return rc;
}

/* Issue #574: with DMR mono output (--dmr-mono) the vocoder mutes the slot that is not playing and stages silence for
 * it, as for any muted slot, so its last short frame is never copied into the mix again. */
static int
test_dmr_mono_disabled_slot_stages_silence(void) {
    int rc = 0;
    for (int slot = 0; slot < 2; slot++) {
        dsd_opts* opts = dmr_mix_new_opts(0, 0);
        dsd_state* state = calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initState(state);
        opts->dmr_mono = 1;
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state->dmr_mono_slot = (short)slot;
        const short* staged = slot == 0 ? state->s_l : state->s_r;
        const char* name = slot == 0 ? "slot 1" : "slot 2";
        char tag[96];

        dmr_mix_stage_frame(opts, state, slot, 0);
        DSD_SNPRINTF(tag, sizeof(tag), "dmr mono %s playing stages samples", name);
        rc |= expect_eq_int(tag, dmr_mix_any_nonzero_s16(staged, 160), 1);

        state->dmr_mono_slot = (short)(slot ^ 1);
        dmr_mix_stage_frame(opts, state, slot, 1);
        DSD_SNPRINTF(tag, sizeof(tag), "dmr mono %s off is muted", name);
        rc |= expect_eq_int(tag, state->mbe_slot_muted[slot], 1);
        DSD_SNPRINTF(tag, sizeof(tag), "dmr mono %s off stages silence", name);
        rc |= expect_eq_int(tag, dmr_mix_any_nonzero_s16(staged, 160), 0);
        freeState(state);
        free(state);
        free(opts);
    }
    return rc;
}

static int
test_process_mbe_frame_dmr_aes_stream_advances_slot_state(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};

    ambe_fr[0][7] = 1;
    ambe_fr[1][12] = 1;
    ambe_fr[3][22] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.dmr_mute_encL = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.payload_algid = 0x24;
    state.aes_key_loaded[0] = 1;
    state.A1[0] = 0x0011223344556677ULL;
    state.A2[0] = 0x8899AABBCCDDEEFFULL;
    state.A3[0] = 0x1021324354657687ULL;
    state.A4[0] = 0x98A9BACBDCEDFE0FULL;
    state.aes_iv[0] = 0xA5;
    state.aes_iv[15] = 0x5A;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("aes-left-vc", state.DMRvcL, 1);
    rc |= expect_eq_int("aes-left-bit-counter", state.bit_counterL, 56);
    // The keystream decrypts the slot; the user's encrypted-audio mute is left as it was (issue #655).
    rc |= expect_eq_int("aes-left-keeps-mute-option", opts.dmr_mute_encL, 1);
    rc |= expect_eq_int("aes-left-enc-cleared", state.mbe_slot_muted[0], 0);
    rc |= expect_any_nonzero_u8("aes-left-keystream-ready", state.ks_octetL, sizeof(state.ks_octetL));

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.dmr_mute_encR = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 1;
    state.payload_algidR = 0x25;
    state.aes_key_loaded[1] = 1;
    state.A1[1] = 0xFFEEDDCCBBAA9988ULL;
    state.A2[1] = 0x7766554433221100ULL;
    state.A3[1] = 0x0F1E2D3C4B5A6978ULL;
    state.A4[1] = 0x8796A5B4C3D2E1F0ULL;
    state.aes_ivR[0] = 0x3C;
    state.aes_ivR[15] = 0xC3;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("aes-right-vc", state.DMRvcR, 1);
    rc |= expect_eq_int("aes-right-bit-counter", state.bit_counterR, 56);
    rc |= expect_eq_int("aes-right-keeps-mute-option", opts.dmr_mute_encR, 1);
    rc |= expect_eq_int("aes-right-enc-cleared", state.mbe_slot_muted[1], 0);
    rc |= expect_any_nonzero_u8("aes-right-keystream-ready", state.ks_octetR, sizeof(state.ks_octetR));

    return rc;
}

// Issue #351 follow-up review (task 2, finding "important 2"): mbe_prepare_frame_state()'s
// `state->keyloader == 1 && algid != 0 && algid != 0x80` gate decides whether the DMR TG key
// map resolver runs at all, and keyring_dmr_slot_kid_for_call() has no visibility into
// payload_algid to cover that gate itself -- no other test in the tree sets keyloader, so
// nothing here exercised the gate before this test existed. Drives processMbeFrame() directly
// with keyloader armed to close that gap, and folds in the regression coverage for the review's
// "critical 1" finding: a signaled key id above 0xFF (P25's 16-bit KID space; rkey_array is
// sized to 0x1FFFF) must activate from its own full index, not one narrowed to a uint8_t before
// ever reaching the resolver.
static int
test_process_mbe_frame_activation_gate_and_wide_kid(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};

    ambe_fr[0][6] = 1;
    ambe_fr[2][18] = 1;

    // algid == 0: the BP/HBP TG autoload owns the slot, so the gate must stay shut even with
    // keyloader armed and material imported for the signaled id -- R must survive untouched.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.keyloader = 1;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.R = 0x99ULL;
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);
    rc |= expect_eq_int("gate-algid-zero-skips-activation", (int)state.R, 0x99);

    // algid == 0x80: the scrambler path owns the slot -- same non-activation as algid == 0.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.keyloader = 1;
    state.payload_algid = 0x80;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.R = 0x99ULL;
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);
    rc |= expect_eq_int("gate-alg80-skips-activation", (int)state.R, 0x99);

    // algid == 0x21 with keyloader armed: the gate opens and the signaled id's own material
    // activates, overwriting whatever R held before.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.R = 0x99ULL;
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);
    rc |= expect_eq_int("gate-alg21-activates-signaled-key", (int)state.R, (int)0xAAAAAULL);

    // Critical 1 regression: 0x0101 truncates to 0x01 if the signaled id is narrowed to a
    // uint8_t before reaching the resolver. Seed a decoy at the truncated index so a
    // reintroduced truncation is caught by the wrong *value*, not merely a missing key.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x0101;
    state.rkey_array[0x0101] = 0xCCCCCULL;
    state.rkey_array_loaded[0x0101] = 1U;
    state.rkey_array[0x01] = 0xBADULL;
    state.rkey_array_loaded[0x01] = 1U;
    state.R = 0x99ULL;
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);
    rc |= expect_eq_int("gate-wide-kid-activates-full-index", (int)state.R, (int)0xCCCCCULL);

    return rc;
}

// Issue #637: a frame the receive policy has not admitted yet (Checking) opens no call, but the call a protocol path
// already holds still selects its key: a talkgroup-mapped call decrypts with the mapped key, not the signalled one,
// so the vocoder state the admitted frames continue from is the call's.
static int
test_process_mbe_frame_checking_call_keeps_mapped_key(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};

    ambe_fr[0][6] = 1;
    ambe_fr[2][18] = 1;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.receive.filters[DSD_RECEIVE_DCC].enabled = 1; /* No colour code verified yet: Checking. */
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 0;
    state.dmr_color_code = 16U;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    state.dmr_tg_key_map_tg[0] = 123U;
    state.dmr_tg_key_map_kid[0] = 0x7B;
    state.dmr_tg_key_map_count = 1;
    const dsd_call_observation call = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 123U,
        .policy_target_id = 123U,
    };
    rc |= expect_eq_int("checking call opened", dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN), 1);
    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);
    rc |= expect_eq_int("checking frame decrypts with the mapped key", (int)state.R, (int)0xBBBBBULL);
    dsd_call_snapshot snapshot;
    rc |= expect_eq_int("checking frame marks no media",
                        dsd_call_state_get(&state, 0U, &snapshot) > 0 && snapshot.media_active == 0U, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

// A DMR frame the receive policy has not admitted yet (Checking) opens no call, so its slot can still hold an ended
// call or another protocol's, which keep their talkgroups there after they are over. The talkgroup key autoload keys
// such a frame from its own call's talkgroup, the open DMR call a checked LC named, and from nothing before that call
// is known, as an admitted frame of a call no LC has named yet keys from no other call's talkgroup. A key another
// call's talkgroup names would stay loaded into the call's admitted frames: its Basic Privacy would decrypt with that
// key, and a call that has none would be judged decryptable (dsd_dmr_missing_alg_key_can_decrypt()) and play instead
// of being muted. The choice is recorded only on that open DMR call.
static int
test_process_mbe_frame_checking_autoload_keys_only_from_the_open_dmr_call(void) {
    static const struct {
        const char* name;
        int protocol;
        int ended;
        int keyed;
    } cases[] = {
        {"ended dmr call", DSD_SYNC_DMR_BS_VOICE_POS, 1, 0},
        {"ended tetra call", DSD_SYNC_TETRA_NDB_POS, 1, 0},
        {"open nxdn call", DSD_SYNC_NXDN_POS, 0, 0},
        {"open dmr call", DSD_SYNC_DMR_BS_VOICE_POS, 0, 1},
    };

    int rc = 0;
    for (size_t n = 0; n < 2U * (sizeof(cases) / sizeof(cases[0])); n++) {
        const size_t i = n / 2U;
        const uint8_t slot = (uint8_t)(n % 2U);
        static dsd_opts opts;
        static dsd_state state;
        static mbe_parms cur;
        static mbe_parms prev;
        static mbe_parms prev_enhanced;
        static mbe_parms cur2;
        static mbe_parms prev2;
        static mbe_parms prev_enhanced2;
        char imbe_fr[8][23] = {{0}};
        char ambe_fr[4][24] = {{0}};
        char imbe7100_fr[7][24] = {{0}};
        char tag[96];

        ambe_fr[0][6] = 1;
        ambe_fr[2][18] = 1;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        pass_through_voice_chain(&opts);
        opts.floating_point = 1;
        opts.audio_gain = 1.0f;
        opts.audio_gainR = 1.0f;
        opts.receive.filters[DSD_RECEIVE_DCC].enabled = 1; /* No colour code verified yet: Checking. */
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state.currentslot = slot;
        state.dmr_color_code = 16U;
        state.rkey_array[123] = 0x55ULL;
        state.rkey_array_loaded[123] = 1U;
        const dsd_call_observation call = {
            .protocol = cases[i].protocol,
            .slot = slot,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 123U,
            .policy_target_id = 123U,
        };
        (void)dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN);
        if (cases[i].ended) {
            (void)dsd_call_state_end(&state, slot, 0.0);
        }

        processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

        DSD_SNPRINTF(tag, sizeof(tag), "slot %u %s: the talkgroup's key is loaded", (unsigned)slot + 1U, cases[i].name);
        rc |= expect_eq_int(tag, (int)state.K, cases[i].keyed ? 0x55 : 0);
        DSD_SNPRINTF(tag, sizeof(tag), "slot %u %s: a Basic Privacy key is present", (unsigned)slot + 1U,
                     cases[i].name);
        rc |= expect_eq_int(tag, (int)state.basic_key_present, cases[i].keyed);
        DSD_SNPRINTF(tag, sizeof(tag), "slot %u %s: a call with no ALG ID is decryptable", (unsigned)slot + 1U,
                     cases[i].name);
        rc |= expect_eq_int(tag, dsd_dmr_missing_alg_key_can_decrypt(&state, slot), cases[i].keyed);
        dsd_call_snapshot snapshot;
        DSD_MEMSET(&snapshot, 0, sizeof(snapshot));
        (void)dsd_call_state_get(&state, slot, &snapshot);
        DSD_SNPRINTF(tag, sizeof(tag), "slot %u %s: the call record is stamped", (unsigned)slot + 1U, cases[i].name);
        rc |= expect_eq_int(tag, (int)snapshot.key_selection.valid, cases[i].keyed);
        DSD_SNPRINTF(tag, sizeof(tag), "slot %u %s: the call keeps its protocol", (unsigned)slot + 1U, cases[i].name);
        rc |= expect_eq_int(tag, snapshot.protocol, cases[i].protocol);
        if (cases[i].keyed) {
            rc |= expect_eq_int("open dmr call: the stamp names the talkgroup key", snapshot.key_selection.effective_id,
                                123);
        }
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

/* A DMR group voice LC on slot @p slot: FID @p fid, service options @p so, talkgroup @p tg, source @p src. */
static void
run_dmr_voice_lc(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t fid, uint8_t so, uint32_t tg, uint32_t src) {
    uint8_t bits[80];
    DSD_MEMSET(bits, 0, sizeof(bits));
    for (int i = 0; i < 8; i++) {
        bits[8 + i] = (uint8_t)((fid >> (7 - i)) & 1U);
        bits[16 + i] = (uint8_t)((so >> (7 - i)) & 1U);
    }
    for (int i = 0; i < 24; i++) {
        bits[24 + i] = (uint8_t)((tg >> (23 - i)) & 1U);
        bits[48 + i] = (uint8_t)((src >> (23 - i)) & 1U);
    }
    uint32_t irr = 0;
    state->currentslot = slot;
    dmr_flco(opts, state, bits, 1U, &irr, 3U);
}

/* One admitted DMR voice frame on @p slot, through the whole vocoder (the talkgroup key autoload included). */
static void
run_dmr_voice_frame(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    ambe_fr[0][6] = 1;
    ambe_fr[2][18] = 1;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->currentslot = slot;
    processMbeFrame(opts, state, owner_of(state->synctype), imbe_fr, ambe_fr, imbe7100_fr);
}

/* The talkgroup key autoload keys each call from its own talkgroup's key, on both slots and call after call on one
   slot: the working Basic Privacy key is one value both slots share, so a key loaded for one call's talkgroup must
   not stay loaded into a call whose talkgroup has none, where it would decrypt that call's Basic Privacy with the
   wrong key and judge it decryptable. A key set directly (-b) is not the autoload's: a call whose talkgroup has no key
   keys from it again, and with no talkgroup keys every call keys from it. */
static int
test_process_mbe_frame_autoload_keys_each_call_from_its_own_talkgroup(void) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    int rc = 0;

    for (int direct = 0; direct < 2; direct++) {
        char tag[128];
        const char* name = direct ? "with a -b key" : "keys from the talkgroup table only";
        DSD_MEMSET(&opts, 0, sizeof(opts));
        pass_through_voice_chain(&opts);
        opts.floating_point = 1;
        opts.audio_gain = 1.0f;
        opts.audio_gainR = 1.0f;
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        const unsigned long long baseline = direct ? 70ULL : 0ULL;
        if (direct) {
            state.K = 70ULL;
            state.basic_key_present = 1U;
        }
        state.keyloader = 1;
        state.rkey_array[123] = 0x33ULL;
        state.rkey_array_loaded[123] = 1U;
        /* Two Basic Privacy calls at once: slot 1 on talkgroup 123 (keyed), slot 2 on 124 (no key of its own). */
        run_dmr_voice_lc(&opts, &state, 0U, 0x10U, 0x40U, 123U, 1001U);
        run_dmr_voice_lc(&opts, &state, 1U, 0x10U, 0x40U, 124U, 1002U);
        run_dmr_voice_frame(&opts, &state, 0U);
        DSD_SNPRINTF(tag, sizeof(tag), "%s: slot 1 keys from talkgroup 123", name);
        rc |= expect_eq_int(tag, (int)state.K, 0x33);
        run_dmr_voice_frame(&opts, &state, 1U);
        DSD_SNPRINTF(tag, sizeof(tag), "%s: slot 2 takes no key of talkgroup 123", name);
        rc |= expect_eq_int(tag, (int)state.K, (int)baseline);
        DSD_SNPRINTF(tag, sizeof(tag), "%s: slot 2 is decryptable only with the -b key", name);
        rc |= expect_eq_int(tag, dsd_dmr_missing_alg_key_can_decrypt(&state, 1), direct);
        /* Its LC arriving while slot 1 has its key loaded: slot 2's call is not decryptable on that key. */
        run_dmr_voice_frame(&opts, &state, 0U);
        run_dmr_voice_lc(&opts, &state, 1U, 0x10U, 0x40U, 124U, 1002U);
        dsd_call_snapshot call;
        DSD_MEMSET(&call, 0, sizeof(call));
        (void)dsd_call_state_get(&state, 1U, &call);
        DSD_SNPRINTF(tag, sizeof(tag), "%s: slot 2's call is published decryptable", name);
        rc |= expect_eq_int(tag, call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE, direct);
        DSD_SNPRINTF(tag, sizeof(tag), "%s: slot 2's call may play", name);
        rc |= expect_eq_int(tag, call.audio_permitted, direct);
        /* Call after call on slot 1: the next call, on talkgroup 456, has no key either. */
        (void)dsd_call_state_end(&state, 0U, 0.0);
        run_dmr_voice_lc(&opts, &state, 0U, 0x10U, 0x40U, 456U, 1003U);
        run_dmr_voice_frame(&opts, &state, 0U);
        DSD_SNPRINTF(tag, sizeof(tag), "%s: the next call on slot 1 takes no key of talkgroup 123", name);
        rc |= expect_eq_int(tag, (int)state.K, (int)baseline);
        DSD_SNPRINTF(tag, sizeof(tag), "%s: a Basic Privacy key is present for it", name);
        rc |= expect_eq_int(tag, dsd_key_basic_present(&state), direct);
        dsd_state_ext_free_all(&state);
    }

    /* A -b key and no talkgroup keys: every call keys from it, as before. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.K = 70ULL;
    state.basic_key_present = 1U;
    run_dmr_voice_lc(&opts, &state, 0U, 0x10U, 0x40U, 123U, 1001U);
    run_dmr_voice_lc(&opts, &state, 1U, 0x10U, 0x40U, 124U, 1002U);
    run_dmr_voice_frame(&opts, &state, 0U);
    run_dmr_voice_frame(&opts, &state, 1U);
    rc |= expect_eq_int("-b key alone: every call keys from it", (int)state.K, 70);
    rc |= expect_eq_int("-b key alone: slot 2 is decryptable", dsd_dmr_missing_alg_key_can_decrypt(&state, 1), 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Slot @p slot's call reopened with no talkgroup known yet (an identity-less epoch, as the voice opens after a colour
   code change ends the call): the call ends and an admitted voice frame's observation begins the next. */
static void
reopen_identityless(dsd_state* state, uint8_t slot) {
    (void)dsd_call_state_end(state, slot, 0.0);
    const dsd_call_observation voice = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = slot,
        .kind = DSD_CALL_KIND_VOICE,
    };
    (void)dsd_call_state_observe(state, &voice, DSD_CALL_BOUNDARY_BEGIN);
}

/* A frame of a call no LC has named yet keys from the talkgroup its own slot's call last keyed from: slot 1's keyed
   call reopened keeps its key whatever slot 2 did since, and slot 2's call, whose talkgroup has none, takes no other
   slot's key. A terminator on the slot forgets that talkgroup. */
static int
test_process_mbe_frame_identityless_frame_keys_from_its_own_slot(void) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.keyloader = 1;
    state.rkey_array[123] = 0x33ULL;
    state.rkey_array_loaded[123] = 1U;
    run_dmr_voice_lc(&opts, &state, 0U, 0x10U, 0x40U, 123U, 1001U);
    run_dmr_voice_lc(&opts, &state, 1U, 0x10U, 0x40U, 124U, 1002U);
    run_dmr_voice_frame(&opts, &state, 0U);
    run_dmr_voice_frame(&opts, &state, 1U);
    rc |= expect_eq_int("slot 2's talkgroup has no key", (int)state.K, 0);
    reopen_identityless(&state, 0U);
    reopen_identityless(&state, 1U);
    run_dmr_voice_frame(&opts, &state, 0U);
    rc |= expect_eq_int("slot 1 reopened keys from its own talkgroup", (int)state.K, 0x33);
    /* Slot 1's LC names its call again while slot 2's is still unnamed. */
    run_dmr_voice_lc(&opts, &state, 0U, 0x10U, 0x40U, 123U, 1001U);
    run_dmr_voice_frame(&opts, &state, 0U);
    run_dmr_voice_frame(&opts, &state, 1U);
    rc |= expect_eq_int("slot 2 reopened takes no key of slot 1's talkgroup", (int)state.K, 0);
    rc |= expect_eq_int("slot 2 reopened is not decryptable", dsd_dmr_missing_alg_key_can_decrypt(&state, 1), 0);
    run_dmr_voice_frame(&opts, &state, 0U);
    rc |= expect_eq_int("slot 1 again", (int)state.K, 0x33);
    /* Slot 1's terminator: its next call, its talkgroup not known yet, keys from none of the last call's. */
    uint8_t bits[80];
    DSD_MEMSET(bits, 0, sizeof(bits));
    uint32_t irr = 0;
    state.currentslot = 0;
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    reopen_identityless(&state, 0U);
    state.dmr_so = 0x40U;
    state.dmr_fid = 0x10U;
    run_dmr_voice_frame(&opts, &state, 0U);
    rc |= expect_eq_int("after slot 1's terminator its next call takes no key", (int)state.K, 0);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* The LC's printed key, with --show-keys, of a Basic Privacy call on slot @p slot and talkgroup @p tg, into @p out. */
static void
lc_key_line(dsd_opts* opts, dsd_state* state, uint8_t slot, uint32_t tg, char* out, size_t out_size) {
    dsd_test_capture_stderr cap;
    out[0] = '\0';
    fflush(stderr);
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_lc_key") != 0) {
        return;
    }
    run_dmr_voice_lc(opts, state, slot, 0x10U, 0x40U, tg, 1000U + tg);
    fflush(stderr);
    (void)dsd_test_capture_stderr_end(&cap);
    (void)dsd_test_capture_stderr_read(&cap, out, out_size);
}

/* The LC line shows the key the call is decrypted with: its own talkgroup's (or none), never the working key another
   talkgroup's call loaded, even with --show-keys, and a keyed talkgroup's key from its first LC on. */
static int
test_lc_line_shows_the_calls_own_key(void) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    static char text[8192];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.show_keys = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.keyloader = 1;
    state.rkey_array[123] = 51ULL;
    state.rkey_array_loaded[123] = 1U;
    lc_key_line(&opts, &state, 0U, 123U, text, sizeof(text));
    rc |= expect_eq_int("a keyed talkgroup's first LC shows its key", strstr(text, "Key 51") != NULL, 1);
    run_dmr_voice_frame(&opts, &state, 0U);
    rc |= expect_eq_int("slot 1's voice loaded its key", (int)state.K, 51);
    lc_key_line(&opts, &state, 1U, 124U, text, sizeof(text));
    rc |= expect_eq_int("talkgroup 124's LC shows no key", strstr(text, "Key ") != NULL, 0);
    rc |= expect_eq_int("talkgroup 124's LC never shows talkgroup 123's key", strstr(text, "51") != NULL, 0);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_mbe_frame_hard_p25p2_right_stages_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char ambe_d[49] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    ambe_fr[0][11] = 1;
    ambe_fr[2][20] = 1;

    int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("frame-hard-p25p2-r decode", ret >= 0, 1);
    if (ret >= 0) {
        mbe_initMbeParms(&cur2, &prev2, &prev_enhanced2);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, ambe_d, &cur2, &prev2, &prev_enhanced2);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("frame-hard-p25p2-r process", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_mono = 1;
    opts.dmr_stereo = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_P25P2_POS;
    state.currentslot = 1;
    state.p2_wacn = 1;
    state.p2_sysid = 2;
    state.p2_cc = 3;
    state.p25_p2_audio_allowed[1] = 1;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("frame-hard-p25p2-r keeps left errs", state.errs, 0);
    rc |= expect_eq_int("frame-hard-p25p2-r errs", state.errsR, expected_errs);
    rc |= expect_eq_int("frame-hard-p25p2-r errs2", state.errs2R, expected_errs2);
    rc |= expect_eq_int("frame-hard-p25p2-r status", strcmp(state.err_strR, expected_err_str), 0);
    rc |= expect_eq_mem("frame-hard-p25p2-r temp audio", state.audio_out_temp_bufR, expected_audio,
                        sizeof(expected_audio));
    rc |= expect_eq_int("frame-hard-p25p2-r enc flag", state.mbe_slot_muted[1], 0);
    rc |= expect_eq_int("frame-hard-p25p2-r debug errors", (int)state.debug_audio_errorsR, state.errs2R);
    rc |= expect_eq_int("frame-hard-p25p2-r history length", state.p25_p2_voice_err_hist_len, 50);
    rc |= expect_eq_int("frame-hard-p25p2-r history position", state.p25_p2_voice_err_hist_pos[1], 1);
    rc |= expect_eq_int("frame-hard-p25p2-r history sum", (int)state.p25_p2_voice_err_hist_sum[1], state.errs2R & 0xFF);

    return rc;
}

static int
test_process_mbe_frame_provoice_updates_debug_errors_without_p25_history(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe7100_fr[7][24] = {{0}};
    char imbe_d[88] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    int decoded_errs2 = -1;
    mbe_process_result result;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    int ret = mbe_decodeImbe7100x4400Frame((const char (*)[24])imbe7100_fr, imbe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("provoice-baseline fixture decodes", ret >= 0, 1);
    decoded_errs2 = expected_errs2;
    if (ret >= 0) {
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processImbe4400Dataf(expected_audio, &result, imbe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("provoice-baseline fixture processes", ret >= 0, 1);
    }

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_PROVOICE_POS;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, NULL, imbe7100_fr);

    rc |= expect_eq_int("provoice-baseline errs", state.errs, expected_errs);
    rc |= expect_eq_int("provoice-baseline errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("provoice-baseline debug errors", (int)state.debug_audio_errors, decoded_errs2);
    rc |= expect_eq_int("provoice-baseline keeps p25 history length", state.p25_p1_voice_err_hist_len, 0);
    rc |= expect_eq_int("provoice-baseline keeps p25 history sum", (int)state.p25_p1_voice_err_hist_sum, 0);

    return rc;
}

static int
test_process_mbe_frame_hard_provoice_stages_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    char imbe_d[88] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;
    char wav_path[1024];
    SNDFILE* wav_out = create_wav_temp(wav_path, sizeof(wav_path), "provoice_stale_slot_wav");

    imbe7100_fr[0][3] = 1;
    imbe7100_fr[2][11] = 1;
    imbe7100_fr[6][19] = 1;

    int ret = mbe_decodeImbe7100x4400Frame((const char (*)[24])imbe7100_fr, imbe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("hard-provoice fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        ret = mbe_processImbe4400Dataf(expected_audio, &result, imbe_d, &cur, &prev, &prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("hard-provoice fixture processes", ret >= 0, 1);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_mono = 1;
    opts.wav_out_f = wav_out;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_PROVOICE_POS;
    state.currentslot = 1;

    processMbeFrame(&opts, &state, owner_of(state.synctype), imbe_fr, ambe_fr, imbe7100_fr);

    rc |= expect_eq_int("hard-provoice errs", state.errs, expected_errs);
    rc |= expect_eq_int("hard-provoice errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("hard-provoice status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("hard-provoice temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_int("hard-provoice debug errors", (int)state.debug_audio_errors, state.errs2);
    rc |= expect_eq_int("hard-provoice keeps p25 history length", state.p25_p1_voice_err_hist_len, 0);
    rc |= expect_eq_int("hard-provoice stale-slot wav output opened", wav_out != NULL, 1);
    if (wav_out) {
        sf_write_sync(wav_out);
        rc |= expect_eq_int("hard-provoice stale-slot wav frames", (int)sf_seek(wav_out, 0, SEEK_END), 160);
        rc |= expect_eq_int("hard-provoice stale-slot wav close", sf_close(wav_out), 0);
        (void)remove(wav_path);
        opts.wav_out_f = NULL;
    }

    return rc;
}

/*
 * ProVoice soft decoding (issue #588). With C0 (row 0) zero the PN sequence is fixed, and the demodulator is an XOR
 * with it, so applying mbelib's own demodulator to the codewords wanted after demodulation gives the frame to
 * transmit. C1-C3 carry the all-ones Golay(23,12) codeword and C4-C5 zero, so the frame decodes with nothing to
 * correct; row 6 is uncoded and takes a pattern. Together they give the parameters content that synthesizes sound.
 */
static int
build_clean_provoice_frame(char frame[7][24]) {
    DSD_MEMSET(frame, 0, (size_t)7 * 24);
    for (int bit = 1; bit < 24; bit++) {
        frame[1][bit] = 1;
    }
    for (int row = 2; row < 4; row++) {
        for (int bit = 0; bit < 23; bit++) {
            frame[row][bit] = 1;
        }
    }
    if (mbe_demodulateImbe7100x4400Data(frame) < 0) {
        return -1;
    }
    for (int bit = 0; bit < 23; bit++) {
        frame[6][bit] = (char)((bit % 3) == 1);
    }
    return 0;
}

static void
provoice_soft_from_hard(char hard[7][24], dsd_vocoder_soft_bit soft[7][24], uint8_t reliability) {
    for (int row = 0; row < 7; row++) {
        for (int bit = 0; bit < 24; bit++) {
            soft[row][bit].bit = (uint8_t)hard[row][bit];
            soft[row][bit].reliability = reliability;
        }
    }
}

static void
copy_provoice_soft_to_mbelib(const dsd_vocoder_soft_bit src[7][24], mbe_soft_bit dst[7][24]) {
    for (int row = 0; row < 7; row++) {
        for (int bit = 0; bit < 24; bit++) {
            dst[row][bit].bit = src[row][bit].bit;
            dst[row][bit].reliability = src[row][bit].reliability;
        }
    }
}

static uint32_t
provoice_lcg_next(uint32_t* rng) {
    *rng = (*rng * 1664525U) + 1013904223U;
    return *rng;
}

/* Random bits at random confidence: what a noisy channel hands the decoder. */
static void
fill_random_provoice_frame(uint32_t* rng, char hard[7][24], dsd_vocoder_soft_bit soft[7][24]) {
    for (int row = 0; row < 7; row++) {
        for (int bit = 0; bit < 24; bit++) {
            uint32_t r = provoice_lcg_next(rng);
            hard[row][bit] = (char)((r >> 31) & 1U);
            soft[row][bit].bit = (uint8_t)hard[row][bit];
            soft[row][bit].reliability = (uint8_t)(1U + ((r >> 8) % 255U));
        }
    }
}

typedef struct {
    uint8_t params[11];
    float audio[160];
    int errs;
    int errs2;
    unsigned context; /* the second record's context byte (DSD_MBE_IMC_*) */
} provoice_frame_run;

/* Audio that must differ is compared by value: bit-exact equality is what expect_eq_mem() checks, and a difference
 * has to be more than rounding to count. */
static int
provoice_audio_differs(const float* a, const float* b) {
    for (int i = 0; i < 160; i++) {
        if (fabsf(a[i] - b[i]) > 1e-3f) {
            return 1;
        }
    }
    return 0;
}

/* One ProVoice frame through processMbeFrame (hard_fr) or processMbeFrameSoft (soft_fr) from fresh vocoder state.
 * The first frame after a reset synthesizes silence, so the frame is decoded twice and the second is kept. The 88
 * decoded parameter bits come back from the MBE capture, packed as it records them: two 13-byte records, each the
 * error count, the frame's eleven bytes and the byte that says how it was decoded. */
static int
run_provoice_frame(char hard_fr[7][24], dsd_vocoder_soft_bit soft_fr[7][24], provoice_frame_run* run) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    uint8_t record[26] = {0};

    /* Cleared before the early return below, so a caller never compares an unfilled run. */
    DSD_MEMSET(run, 0, sizeof(*run));
    FILE* out = tmpfile();
    if (!out) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.mbe_out_f = out;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_PROVOICE_POS;

    mbe_setThreadRngSeed(588U);
    for (int pass = 0; pass < 2; pass++) {
        if (soft_fr != NULL) {
            processMbeFrameSoft(&opts, &state, owner_of(state.synctype), NULL, NULL, soft_fr);
        } else {
            processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, NULL, hard_fr);
        }
    }

    size_t got = 0U;
    if (fseek(out, 0, SEEK_SET) == 0) {
        got = fread(record, 1U, sizeof(record), out);
    }
    fclose(out);
    opts.mbe_out_f = NULL;
    DSD_MEMCPY(run->params, &record[14], sizeof(run->params));
    run->context = record[25];
    DSD_MEMCPY(run->audio, state.audio_out_temp_buf, sizeof(run->audio));
    run->errs = state.errs;
    run->errs2 = state.errs2;
    dsd_state_ext_free_all(&state);
    return expect_eq_int("provoice capture record", (int)got, (int)sizeof(record));
}

static int
expect_provoice_runs_equal(const char* tag, const provoice_frame_run* got, const provoice_frame_run* want) {
    char label[96];
    int rc = 0;
    DSD_SNPRINTF(label, sizeof(label), "%s params", tag);
    rc |= expect_eq_mem(label, got->params, want->params, sizeof(got->params));
    DSD_SNPRINTF(label, sizeof(label), "%s audio", tag);
    rc |= expect_eq_mem(label, got->audio, want->audio, sizeof(got->audio));
    DSD_SNPRINTF(label, sizeof(label), "%s errs", tag);
    rc |= expect_eq_int(label, got->errs, want->errs);
    DSD_SNPRINTF(label, sizeof(label), "%s errs2", tag);
    rc |= expect_eq_int(label, got->errs2, want->errs2);
    return rc;
}

static int
test_process_mbe_frame_soft_provoice_matches_hard(void) {
    int rc = 0;
    char clean[7][24];
    char arbitrary[7][24];
    dsd_vocoder_soft_bit soft[7][24];
    provoice_frame_run hard_run;
    provoice_frame_run soft_run;
    uint32_t rng = 0x1588U;

    /* Nothing to correct: the soft decode matches the hard one whatever the reliabilities say. */
    rc |= expect_eq_int("soft-provoice clean fixture", build_clean_provoice_frame(clean), 0);
    provoice_soft_from_hard(clean, soft, 0U);
    for (int row = 0; row < 7; row++) {
        for (int bit = 0; bit < 24; bit++) {
            soft[row][bit].reliability = (uint8_t)(1 + (((row * 24) + bit) * 7) % 255);
        }
    }
    rc |= run_provoice_frame(clean, NULL, &hard_run);
    rc |= run_provoice_frame(NULL, soft, &soft_run);
    static const float silence[160] = {0.0f};
    rc |= expect_eq_int("soft-provoice clean frame needs no correction", hard_run.errs2, 0);
    rc |= expect_eq_int("soft-provoice clean frame is not silence", provoice_audio_differs(hard_run.audio, silence), 1);
    rc |= expect_provoice_runs_equal("soft-provoice clean", &soft_run, &hard_run);
    /* Each record says what the frame is and how it was decoded: a ProVoice frame with its C0 and C4 context, from
       hard decisions or from soft ones. */
    rc |= expect_eq_int("soft-provoice clean hard record context", (int)hard_run.context,
                        (int)(DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_PROVOICE));
    rc |= expect_eq_int("soft-provoice clean soft record context", (int)soft_run.context,
                        (int)(DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_PROVOICE | DSD_MBE_IMC_SOFT));

    /* Every bit at full confidence: soft maximum likelihood is minimum distance, which for the perfect Golay and
     * Hamming codes is the hard decode, corrections included. */
    fill_random_provoice_frame(&rng, arbitrary, soft);
    provoice_soft_from_hard(arbitrary, soft, 255U);
    rc |= run_provoice_frame(arbitrary, NULL, &hard_run);
    rc |= run_provoice_frame(NULL, soft, &soft_run);
    rc |= expect_eq_int("soft-provoice arbitrary frame has corrections", hard_run.errs2 > 0, 1);
    rc |= expect_provoice_runs_equal("soft-provoice uniform", &soft_run, &hard_run);

    return rc;
}

/* Four channel errors in one Golay(23,12) word, one past what it corrects: the hard decode lands on the wrong
 * codeword, while marking those four bits unreliable lets the soft decode recover the transmitted parameters. */
static int
test_process_mbe_frame_soft_provoice_erasures_recover_hard_miscorrection(void) {
    static const int flipped[] = {12, 15, 18, 21};
    int rc = 0;
    char clean[7][24];
    char corrupted[7][24];
    dsd_vocoder_soft_bit soft[7][24];
    provoice_frame_run clean_run;
    provoice_frame_run hard_run;
    provoice_frame_run soft_run;
    provoice_frame_run uniform_run;

    rc |= expect_eq_int("erasure-provoice clean fixture", build_clean_provoice_frame(clean), 0);
    rc |= run_provoice_frame(clean, NULL, &clean_run);

    DSD_MEMCPY(corrupted, clean, sizeof(corrupted));
    for (size_t i = 0; i < sizeof(flipped) / sizeof(flipped[0]); i++) {
        corrupted[2][flipped[i]] ^= 1;
    }
    rc |= run_provoice_frame(corrupted, NULL, &hard_run);
    rc |= expect_eq_int("erasure-provoice hard miscorrects",
                        memcmp(hard_run.params, clean_run.params, sizeof(clean_run.params)) != 0, 1);

    provoice_soft_from_hard(corrupted, soft, 200U);
    for (size_t i = 0; i < sizeof(flipped) / sizeof(flipped[0]); i++) {
        soft[2][flipped[i]].reliability = 8U;
    }
    rc |= run_provoice_frame(NULL, soft, &soft_run);
    rc |= expect_eq_mem("erasure-provoice soft recovers params", soft_run.params, clean_run.params,
                        sizeof(clean_run.params));
    rc |= expect_eq_int("erasure-provoice soft counts the four", soft_run.errs2, 4);

    /* The reliabilities are what recover it: the same bits at full confidence decode as the hard path does. */
    provoice_soft_from_hard(corrupted, soft, 255U);
    rc |= run_provoice_frame(NULL, soft, &uniform_run);
    rc |= expect_eq_mem("erasure-provoice uniform follows hard", uniform_run.params, hard_run.params,
                        sizeof(hard_run.params));

    return rc;
}

/* The live path must give exactly what mbelib's own ProVoice frame API gives, frame after frame, through repeats and
 * into muting. Muted frames are where the ProVoice result context shows: they get comfort noise only while the
 * decode's MBE_PROCESS_FLAG_PROVOICE reaches the 4400 data API, so a parallel run with the flag cleared must differ
 * there, or this comparison could not catch the context being dropped.
 *
 * The sequence is a clean frame, random frames at random confidence, then frames carrying as many errors as the
 * codes correct: mbelib repeats a frame with two or more C0 errors and 10 + 40 x error rate in all, and a fourth
 * repeat in a row mutes. */
enum { PROVOICE_PARITY_RANDOM_FRAMES = 6, PROVOICE_PARITY_FRAMES = 20 };

/* Three errors in the data bits of C0 and of each Golay word, one in each Hamming word's: 14 corrections. */
static void
add_correctable_provoice_errors(char frame[7][24]) {
    static const int golay_rows[][4] = {{0, 13, 15, 17}, {1, 13, 17, 21}, {2, 12, 16, 20}, {3, 12, 16, 20}};
    for (size_t i = 0; i < sizeof(golay_rows) / sizeof(golay_rows[0]); i++) {
        for (int k = 1; k < 4; k++) {
            frame[golay_rows[i][0]][golay_rows[i][k]] ^= 1;
        }
    }
    frame[4][8] ^= 1;
    frame[5][8] ^= 1;
}

static int
run_provoice_library_parity(int soft_path) {
    const char* tag = soft_path ? "provoice-parity soft" : "provoice-parity hard";
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    static mbe_parms lib_cur;
    static mbe_parms lib_prev;
    static mbe_parms lib_prev_enhanced;
    static mbe_parms p25_cur;
    static mbe_parms p25_prev;
    static mbe_parms p25_prev_enhanced;
    char label[96];
    uint32_t rng = 0x5880U;
    int muted = 0;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_PROVOICE_POS;
    mbe_initMbeParms(&lib_cur, &lib_prev, &lib_prev_enhanced);
    mbe_initMbeParms(&p25_cur, &p25_prev, &p25_prev_enhanced);

    for (int frame = 0; frame < PROVOICE_PARITY_FRAMES; frame++) {
        char hard[7][24];
        dsd_vocoder_soft_bit soft[7][24];
        mbe_soft_bit lib_soft[7][24];
        char imbe_d[88];
        float lib_audio[160] = {0};
        float p25_audio[160] = {0};
        char expected_err_str[96] = {0};
        int expected_errs = -1;
        int expected_errs2 = -1;
        mbe_process_result lib_result;
        mbe_process_result p25_result;
        const uint32_t seed = 0x5880U + (uint32_t)frame;

        if (frame > 0 && frame <= PROVOICE_PARITY_RANDOM_FRAMES) {
            fill_random_provoice_frame(&rng, hard, soft);
        } else {
            rc |= expect_eq_int("provoice-parity clean fixture", build_clean_provoice_frame(hard), 0);
            if (frame > PROVOICE_PARITY_RANDOM_FRAMES) {
                add_correctable_provoice_errors(hard);
            }
            provoice_soft_from_hard(hard, soft, 200U);
        }
        copy_provoice_soft_to_mbelib((const dsd_vocoder_soft_bit(*)[24])soft, lib_soft);

        mbe_setThreadRngSeed(seed);
        int lib_ret =
            soft_path ? mbe_processImbe7100x4400SoftFramef(lib_audio, &lib_result, (const mbe_soft_bit(*)[24])lib_soft,
                                                           imbe_d, &lib_cur, &lib_prev, &lib_prev_enhanced)
                      : mbe_processImbe7100x4400Framef(lib_audio, &lib_result, (const char (*)[24])hard, imbe_d,
                                                       &lib_cur, &lib_prev, &lib_prev_enhanced);
        store_expected_process_status(lib_ret, lib_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &lib_result);

        mbe_setThreadRngSeed(seed);
        int p25_ret = soft_path
                          ? mbe_decodeImbe7100x4400SoftFrame((const mbe_soft_bit(*)[24])lib_soft, imbe_d, &p25_result)
                          : mbe_decodeImbe7100x4400Frame((const char (*)[24])hard, imbe_d, &p25_result);
        if (p25_ret >= 0) {
            p25_result.flags &= ~MBE_PROCESS_FLAG_PROVOICE;
            p25_ret = mbe_processImbe4400Dataf(p25_audio, &p25_result, imbe_d, &p25_cur, &p25_prev, &p25_prev_enhanced);
        }
        // Compared on the scale of the reference, which the vocoder's int16 scaling applies to.
        if (p25_ret >= 0) {
            dsd_mbe_float_to_pcm16_scale(p25_audio);
        }

        mbe_setThreadRngSeed(seed);
        if (soft_path) {
            processMbeFrameSoft(&opts, &state, owner_of(state.synctype), NULL, NULL, soft);
        } else {
            processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, NULL, hard);
        }

        DSD_SNPRINTF(label, sizeof(label), "%s frame %d library call", tag, frame);
        rc |= expect_eq_int(label, lib_ret >= 0 && p25_ret >= 0, 1);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d audio", tag, frame);
        rc |= expect_eq_mem(label, state.audio_out_temp_buf, lib_audio, sizeof(lib_audio));
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d errs", tag, frame);
        rc |= expect_eq_int(label, state.errs, expected_errs);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d errs2", tag, frame);
        rc |= expect_eq_int(label, state.errs2, expected_errs2);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d status", tag, frame);
        rc |= expect_eq_int(label, strcmp(state.err_str, expected_err_str), 0);
        if (lib_ret >= 0 && p25_ret >= 0 && (lib_result.flags & MBE_PROCESS_FLAG_MUTE) != 0U) {
            muted++;
            DSD_SNPRINTF(label, sizeof(label), "%s frame %d comfort noise differs from P25 noise", tag, frame);
            rc |= expect_eq_int(label, provoice_audio_differs(p25_audio, lib_audio), 1);
        }
    }

    DSD_SNPRINTF(label, sizeof(label), "%s reached a muted frame", tag);
    rc |= expect_eq_int(label, muted > 0, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_mbe_frame_provoice_matches_library_frame_api(void) {
    int rc = 0;
    rc |= run_provoice_library_parity(0);
    rc |= run_provoice_library_parity(1);
    return rc;
}

/*
 * D-STAR soft decoding (issue #599). Frames come from mbelib's own AMBE 3600x2400 encoder (build_dstar_voice_frame()).
 * D-STAR error counts include parity; soft counts weight corrections by reliability. C0's data bits are
 * fr[0][12..23] and C1's fr[1][11..22]. The rest of each Golay word is parity.
 */
static void
dstar_soft_from_hard(char hard[4][24], dsd_vocoder_soft_bit soft[4][24], uint8_t reliability) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            soft[row][bit].bit = (uint8_t)hard[row][bit];
            soft[row][bit].reliability = reliability;
        }
    }
}

static void
copy_dstar_soft_to_mbelib(const dsd_vocoder_soft_bit src[4][24], mbe_soft_bit dst[4][24]) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            dst[row][bit].bit = src[row][bit].bit;
            dst[row][bit].reliability = src[row][bit].reliability;
        }
    }
}

/* Random bits at random confidence: what a noisy channel hands the decoder. */
static void
fill_random_dstar_frame(uint32_t* rng, char hard[4][24], dsd_vocoder_soft_bit soft[4][24]) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            uint32_t r = provoice_lcg_next(rng);
            hard[row][bit] = (char)((r >> 31) & 1U);
            soft[row][bit].bit = (uint8_t)hard[row][bit];
            soft[row][bit].reliability = (uint8_t)(1U + ((r >> 8) % 255U));
        }
    }
}

typedef struct {
    char params[49];
    float audio[160];
    int errs;
    int errs2;
    char err_str[96];
    unsigned tail_marks;
} dstar_frame_run;

/* One D-STAR frame through processMbeFrame (hard_fr) or processMbeFrameSoft (soft_fr) from fresh vocoder state,
 * decoded twice with the second kept, as run_provoice_frame() does. The 49 decoded parameter bits come back from the
 * MBE capture: each 8-byte record is the error count, 48 bits MSB first, then the last bit in the low bit of a byte
 * of its own, under the marks of the frame's decode (DSD_MBE_AMB_TAIL_MARKED), which come back in tail_marks. */
static int
run_dstar_frame(char hard_fr[4][24], dsd_vocoder_soft_bit soft_fr[4][24], dstar_frame_run* run) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    uint8_t record[16] = {0};

    /* Cleared before the early return below, so a caller never compares an unfilled run. */
    DSD_MEMSET(run, 0, sizeof(*run));
    FILE* out = tmpfile();
    if (!out) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.mbe_out_f = out;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DSTAR_VOICE_POS;

    for (int pass = 0; pass < 2; pass++) {
        mbe_setThreadRngSeed(599U + (uint32_t)pass);
        if (soft_fr != NULL) {
            processMbeFrameSoft(&opts, &state, owner_of(state.synctype), NULL, soft_fr, NULL);
        } else {
            processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, hard_fr, NULL);
        }
    }

    size_t got = 0U;
    if (fseek(out, 0, SEEK_SET) == 0) {
        got = fread(record, 1U, sizeof(record), out);
    }
    fclose(out);
    opts.mbe_out_f = NULL;
    for (int k = 0; k < 48; k++) {
        run->params[k] = (char)((record[9 + (k / 8)] >> (7 - (k % 8))) & 1U);
    }
    run->params[48] = (char)(record[15] & DSD_MBE_AMB_TAIL_BIT);
    run->tail_marks = record[15] & (unsigned)~DSD_MBE_AMB_TAIL_BIT;
    DSD_MEMCPY(run->audio, state.audio_out_temp_buf, sizeof(run->audio));
    run->errs = state.errs;
    run->errs2 = state.errs2;
    DSD_SNPRINTF(run->err_str, sizeof(run->err_str), "%s", state.err_str);
    dsd_state_ext_free_all(&state);
    return expect_eq_int("dstar capture record", (int)got, (int)sizeof(record));
}

static int
expect_dstar_runs_equal(const char* tag, const dstar_frame_run* got, const dstar_frame_run* want) {
    char label[96];
    int rc = 0;
    DSD_SNPRINTF(label, sizeof(label), "%s params", tag);
    rc |= expect_eq_mem(label, got->params, want->params, sizeof(got->params));
    DSD_SNPRINTF(label, sizeof(label), "%s audio", tag);
    rc |= expect_eq_mem(label, got->audio, want->audio, sizeof(got->audio));
    DSD_SNPRINTF(label, sizeof(label), "%s errs", tag);
    rc |= expect_eq_int(label, got->errs, want->errs);
    DSD_SNPRINTF(label, sizeof(label), "%s errs2", tag);
    rc |= expect_eq_int(label, got->errs2, want->errs2);
    DSD_SNPRINTF(label, sizeof(label), "%s status", tag);
    rc |= expect_eq_int(label, strcmp(got->err_str, want->err_str), 0);
    return rc;
}

static int
test_process_mbe_frame_soft_dstar_matches_hard(void) {
    int rc = 0;
    char clean[4][24];
    char damaged[4][24];
    dsd_vocoder_soft_bit soft[4][24];
    dstar_frame_run hard_run;
    dstar_frame_run soft_run;

    /* Nothing to correct: the soft decode matches the hard one whatever the reliabilities say. */
    rc |= expect_eq_int("soft-dstar clean fixture", build_dstar_voice_frame(1, clean), 0);
    dstar_soft_from_hard(clean, soft, 0U);
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            soft[row][bit].reliability = (uint8_t)(1 + (((row * 24) + bit) * 7) % 255);
        }
    }
    rc |= run_dstar_frame(clean, NULL, &hard_run);
    rc |= run_dstar_frame(NULL, soft, &soft_run);
    static const float silence[160] = {0.0f};
    rc |= expect_eq_int("soft-dstar clean frame needs no correction", hard_run.errs2, 0);
    rc |= expect_eq_int("soft-dstar clean frame is not silence", audio_frames_differ(hard_run.audio, silence), 1);
    rc |= expect_dstar_runs_equal("soft-dstar clean", &soft_run, &hard_run);
    /* Each record says how its frame was decoded, and that neither decoder rejected it. */
    rc |= expect_eq_int("soft-dstar clean hard record marks", (int)hard_run.tail_marks, (int)DSD_MBE_AMB_TAIL_MARKED);
    rc |= expect_eq_int("soft-dstar clean soft record marks", (int)soft_run.tail_marks,
                        (int)(DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT));

    /* Every bit at full confidence: soft maximum likelihood is minimum distance, which for the Golay code is the hard
     * decode, corrections included. Two errors in each code word: both decoders correct them, count them alike and
     * play the frame. */
    DSD_MEMCPY(damaged, clean, sizeof(damaged));
    damaged[0][7] ^= 1;
    damaged[0][15] ^= 1;
    damaged[1][3] ^= 1;
    damaged[1][17] ^= 1;
    dstar_soft_from_hard(damaged, soft, 255U);
    rc |= run_dstar_frame(damaged, NULL, &hard_run);
    rc |= run_dstar_frame(NULL, soft, &soft_run);
    rc |= expect_eq_int("soft-dstar corrected frame has corrections", hard_run.errs2, 4);
    rc |= expect_eq_int("soft-dstar corrected frame plays", strchr(hard_run.err_str, 'R') == NULL, 1);
    rc |= expect_dstar_runs_equal("soft-dstar uniform", &soft_run, &hard_run);

    /* Three in each, still within what the code corrects: the words decode to the same parameters, but so far from
     * what was received at full confidence that the soft decoder does not trust them (mbelib-neo 2.6.16's verdict,
     * MBE_PROCESS_FLAG_SOFT_REJECTED). The hard decoder has no such verdict and plays the frame; the soft frame plays
     * as a lost one, and its record says so. */
    damaged[0][20] ^= 1;
    damaged[1][9] ^= 1;
    dstar_soft_from_hard(damaged, soft, 255U);
    rc |= run_dstar_frame(damaged, NULL, &hard_run);
    rc |= run_dstar_frame(NULL, soft, &soft_run);
    rc |= expect_eq_mem("soft-dstar rejected frame decodes the same bits", soft_run.params, hard_run.params,
                        sizeof(hard_run.params));
    rc |= expect_eq_int("soft-dstar rejected frame counts the same", soft_run.errs2, hard_run.errs2);
    rc |= expect_eq_int("soft-dstar hard plays six corrections", strchr(hard_run.err_str, 'R') == NULL, 1);
    rc |= expect_eq_int("soft-dstar soft repeats them", strchr(soft_run.err_str, 'R') != NULL, 1);
    rc |=
        expect_eq_int("soft-dstar hard record is not rejected", (int)hard_run.tail_marks, (int)DSD_MBE_AMB_TAIL_MARKED);
    rc |= expect_eq_int("soft-dstar soft record is rejected", (int)soft_run.tail_marks,
                        (int)(DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT | DSD_MBE_AMB_TAIL_REJECTED));

    return rc;
}

/* Four channel errors in C1, one past what Golay(23,12) corrects: the hard decode lands on the wrong codeword, and
 * marking the four bits unreliable lets the soft decode recover the transmitted parameters. */
static int
test_process_mbe_frame_soft_dstar_erasures_recover_hard_miscorrection(void) {
    int rc = 0;
    char clean[4][24];
    char corrupted[4][24];
    dsd_vocoder_soft_bit soft[4][24];
    dstar_frame_run clean_run;
    dstar_frame_run hard_run;
    dstar_frame_run soft_run;
    dstar_frame_run uniform_run;

    rc |= expect_eq_int("erasure-dstar clean fixture", build_dstar_voice_frame(1, clean), 0);
    rc |= run_dstar_frame(clean, NULL, &clean_run);

    /* Four data bits. Soft recovers the parameters; their low reliability rounds the correction cost to zero.
     * C1 corrections do not make the frame unplayable: it must sound like the clean frame. */
    static const int data_flips[] = {12, 15, 18, 21};
    DSD_MEMCPY(corrupted, clean, sizeof(corrupted));
    for (size_t i = 0; i < sizeof(data_flips) / sizeof(data_flips[0]); i++) {
        corrupted[1][data_flips[i]] ^= 1;
    }
    rc |= run_dstar_frame(corrupted, NULL, &hard_run);
    rc |= expect_eq_int("erasure-dstar hard miscorrects",
                        memcmp(hard_run.params, clean_run.params, sizeof(clean_run.params)) != 0, 1);

    dstar_soft_from_hard(corrupted, soft, 200U);
    for (size_t i = 0; i < sizeof(data_flips) / sizeof(data_flips[0]); i++) {
        soft[1][data_flips[i]].reliability = 8U;
    }
    rc |= run_dstar_frame(NULL, soft, &soft_run);
    rc |= expect_eq_mem("erasure-dstar soft recovers params", soft_run.params, clean_run.params,
                        sizeof(clean_run.params));
    rc |= expect_eq_int("erasure-dstar soft weights the four corrections", soft_run.errs2, 0);
    rc |= expect_eq_int("erasure-dstar soft plays the frame", strchr(soft_run.err_str, 'R') == NULL, 1);
    rc |= expect_eq_mem("erasure-dstar soft sounds clean", soft_run.audio, clean_run.audio, sizeof(clean_run.audio));

    /* The reliabilities are what recover it: the same bits at full confidence decode as the hard path does. */
    dstar_soft_from_hard(corrupted, soft, 255U);
    rc |= run_dstar_frame(NULL, soft, &uniform_run);
    rc |= expect_eq_mem("erasure-dstar uniform follows hard", uniform_run.params, hard_run.params,
                        sizeof(hard_run.params));

    /* Two data bits and two parity bits. Soft weights all four corrections and plays the recovered frame, which
     * sounds as the clean frame does; the hard decode plays its miscorrection. */
    static const int mixed_flips[] = {2, 7, 13, 19};
    DSD_MEMCPY(corrupted, clean, sizeof(corrupted));
    for (size_t i = 0; i < sizeof(mixed_flips) / sizeof(mixed_flips[0]); i++) {
        corrupted[1][mixed_flips[i]] ^= 1;
    }
    rc |= run_dstar_frame(corrupted, NULL, &hard_run);
    rc |= expect_eq_int("erasure-dstar mixed hard miscorrects",
                        memcmp(hard_run.params, clean_run.params, sizeof(clean_run.params)) != 0, 1);
    dstar_soft_from_hard(corrupted, soft, 200U);
    for (size_t i = 0; i < sizeof(mixed_flips) / sizeof(mixed_flips[0]); i++) {
        soft[1][mixed_flips[i]].reliability = 8U;
    }
    rc |= run_dstar_frame(NULL, soft, &soft_run);
    rc |= expect_eq_mem("erasure-dstar mixed soft recovers params", soft_run.params, clean_run.params,
                        sizeof(clean_run.params));
    rc |= expect_eq_int("erasure-dstar mixed soft weights all corrections", soft_run.errs2, 0);
    rc |= expect_eq_int("erasure-dstar mixed soft plays the frame", strchr(soft_run.err_str, 'R') == NULL, 1);
    rc |= expect_eq_mem("erasure-dstar mixed soft sounds clean", soft_run.audio, clean_run.audio,
                        sizeof(clean_run.audio));
    rc |=
        expect_eq_int("erasure-dstar mixed hard sounds wrong", audio_frames_differ(hard_run.audio, clean_run.audio), 1);

    return rc;
}

/* The live path must give exactly what mbelib's own D-STAR frame API gives, frame after frame: through frames the
 * frame decoder does not trust, which play as lost ones, into the mute their run ends in, and out of it on the good
 * frames that follow. The decoder's verdict travels in the result's context flags, apart from its error counts
 * (MBE_PROCESS_FLAG_C0_UNCORRECTABLE of the hard decoder, four errors in C0; MBE_PROCESS_FLAG_SOFT_REJECTED of the
 * soft one, on what the soft cells say). A parallel reference with those flags cleared plays such a frame as decoded
 * and must differ there, or this comparison could not catch the verdict being dropped on the way to synthesis.
 *
 * The sequence: a clean frame; random frames at random confidence; a tone frame with four C0 errors in weak cells; six
 * frames with C0 cells 0, 2, 4 and 5 wrong; two clean frames; one with C0 cells 0 to 3 wrong; clean frames.
 * - The tone frame: the hard decoder calls its C0 word uncorrectable and the tone plays as lost. The soft decoder
 *   recovers it at no counted cost and trusts it: the tone plays.
 * - Cells 0, 2, 4 and 5 are four of the eight in which a C0 word differs from the word whose data differ in the top
 *   bit alone: at one confidence in every cell the received word is as near the one as the other, and C1 cannot choose
 *   between them. Both decoders reject the frame; four in a row reach the mute.
 * - Cells 0 to 3 hold two of those eight: uncorrectable for the hard decoder, recovered and trusted by the soft one,
 *   which counts the four corrections. */
enum {
    DSTAR_PARITY_RANDOM_FRAMES = 6,
    DSTAR_PARITY_TONE_FRAME = DSTAR_PARITY_RANDOM_FRAMES + 1,
    DSTAR_PARITY_REJECTED_FIRST = DSTAR_PARITY_TONE_FRAME + 1,
    DSTAR_PARITY_REJECTED_FRAMES = 6,
    DSTAR_PARITY_RECOVERED_FRAME = DSTAR_PARITY_REJECTED_FIRST + DSTAR_PARITY_REJECTED_FRAMES,
    DSTAR_PARITY_ACCEPTED_FRAME = DSTAR_PARITY_RECOVERED_FRAME + 2,
    DSTAR_PARITY_FRAMES = DSTAR_PARITY_ACCEPTED_FRAME + 3,
};

/* A tone frame: b0 is the tone pattern (ambe_d[0..5] set), and ambe_d[6..11], [42] and [43] give tone index 18. */
static int
build_dstar_tone_frame(char frame[4][24]) {
    char ambe_d[49] = {0};
    for (int i = 0; i < 6; i++) {
        ambe_d[i] = 1;
    }
    ambe_d[8] = 1;
    ambe_d[9] = 1;
    ambe_d[10] = 1;
    for (int i = 12; i < 16; i++) {
        ambe_d[i] = 1;
    }
    return mbe_encodeAmbe3600x2400Frame(ambe_d, frame);
}

/* Three errors in the Golay(23,12) parity and one in the extended parity bit: the data still decodes correctly,
 * but the received Golay(24,12) word is at distance four and must be reported as uncorrectable. */
static void
add_uncorrectable_dstar_c0_errors(char frame[4][24]) {
    for (int bit = 0; bit < 4; bit++) {
        frame[0][bit] ^= 1;
    }
}

/* Four of the eight cells in which a C0 word differs from its neighbour through the top data bit (cells 0, 2, 4, 5,
 * 6, 10, 11 and 23, in either AMBE codec): at distance four from both, so the hard D-STAR decoder calls the word
 * uncorrectable, and with one confidence in every cell the soft decoders, which cannot tell the two words apart,
 * reject the frame whatever that confidence is. */
static void
add_tied_ambe_c0_errors(char frame[4][24]) {
    static const int cells[4] = {0, 2, 4, 5};
    for (int i = 0; i < 4; i++) {
        frame[0][cells[i]] ^= 1;
    }
}

/* What the voice chain was handed for the last frame, before it changed anything: the samples the vocoder made and
 * what it said they are. The chain's own stages (its limit at the top of the scale among them) come after. */
typedef struct {
    int frames;
    float samples[160];
    int media;
} vocoder_tap;

static void
vocoder_tap_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    vocoder_tap* tap = (vocoder_tap*)ctx;
    (void)slot;
    tap->frames++;
    DSD_MEMCPY(tap->samples, frame, sizeof(tap->samples));
    tap->media = info != NULL ? (int)info->media : -1;
}

/* The five flags a synthesis reports of what it did with a frame. */
#define MBE_SYNTHESIS_STATUS_FLAGS                                                                                     \
    (MBE_PROCESS_FLAG_TONE | MBE_PROCESS_FLAG_ERASURE | MBE_PROCESS_FLAG_REPEAT | MBE_PROCESS_FLAG_MUTE                \
     | MBE_PROCESS_FLAG_SILENCE)

static int
run_dstar_library_parity(int soft_path, int synctype) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    static mbe_parms lib_cur;
    static mbe_parms lib_prev;
    static mbe_parms lib_prev_enhanced;
    static mbe_parms bare_cur;
    static mbe_parms bare_prev;
    static mbe_parms bare_prev_enhanced;
    static vocoder_tap tap;
    char tag[64];
    char label[128];
    uint32_t rng = 0x5990U;
    int muted = 0;
    int rc = 0;
    const unsigned verdict = soft_path ? MBE_PROCESS_FLAG_SOFT_REJECTED : MBE_PROCESS_FLAG_C0_UNCORRECTABLE;

    DSD_SNPRINTF(tag, sizeof(tag), "dstar-parity %s synctype %d", soft_path ? "soft" : "hard", synctype);
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    mbe_initMbeParms(&lib_cur, &lib_prev, &lib_prev_enhanced);
    mbe_initMbeParms(&bare_cur, &bare_prev, &bare_prev_enhanced);
    DSD_MEMSET(&tap, 0, sizeof(tap));
    dsd_voice_chain_set_observer_for_test(vocoder_tap_observe, &tap);

    for (int frame = 0; frame < DSTAR_PARITY_FRAMES; frame++) {
        char hard[4][24];
        dsd_vocoder_soft_bit soft[4][24];
        mbe_soft_bit lib_soft[4][24];
        char ambe_d[49];
        float lib_audio[160] = {0};
        float bare_audio[160] = {0};
        char expected_err_str[96] = {0};
        int expected_errs = -1;
        int expected_errs2 = -1;
        mbe_process_result lib_result;
        mbe_process_result bare_result;
        const uint32_t seed = 0x5990U + (uint32_t)frame;
        const int rejected_frame =
            frame >= DSTAR_PARITY_REJECTED_FIRST && frame < DSTAR_PARITY_REJECTED_FIRST + DSTAR_PARITY_REJECTED_FRAMES;

        if (frame > 0 && frame <= DSTAR_PARITY_RANDOM_FRAMES) {
            fill_random_dstar_frame(&rng, hard, soft);
        } else if (frame == DSTAR_PARITY_TONE_FRAME) {
            rc |= expect_eq_int("dstar-parity tone fixture", build_dstar_tone_frame(hard), 0);
            add_uncorrectable_dstar_c0_errors(hard);
            dstar_soft_from_hard(hard, soft, 200U);
            for (int bit = 0; bit < 4; bit++) {
                soft[0][bit].reliability = 8U;
            }
        } else {
            rc |= expect_eq_int("dstar-parity clean fixture", build_dstar_voice_frame(frame, hard), 0);
            if (rejected_frame) {
                add_tied_ambe_c0_errors(hard);
            } else if (frame == DSTAR_PARITY_ACCEPTED_FRAME) {
                add_uncorrectable_dstar_c0_errors(hard);
            }
            dstar_soft_from_hard(hard, soft, 200U);
        }
        copy_dstar_soft_to_mbelib((const dsd_vocoder_soft_bit(*)[24])soft, lib_soft);

        mbe_setThreadRngSeed(seed);
        int lib_ret =
            soft_path ? mbe_processAmbe3600x2400SoftFramef(lib_audio, &lib_result, (const mbe_soft_bit(*)[24])lib_soft,
                                                           ambe_d, &lib_cur, &lib_prev, &lib_prev_enhanced)
                      : mbe_processAmbe3600x2400Framef(lib_audio, &lib_result, (const char (*)[24])hard, ambe_d,
                                                       &lib_cur, &lib_prev, &lib_prev_enhanced);
        store_expected_process_status(lib_ret, lib_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &lib_result);

        mbe_setThreadRngSeed(seed);
        int bare_ret = soft_path
                           ? mbe_decodeAmbe3600x2400SoftFrame((const mbe_soft_bit(*)[24])lib_soft, ambe_d, &bare_result)
                           : mbe_decodeAmbe3600x2400Frame((const char (*)[24])hard, ambe_d, &bare_result);
        if (bare_ret >= 0) {
            bare_result.flags &= MBE_PROCESS_FLAG_SOFT_INPUT;
            bare_ret =
                mbe_processAmbe2400Dataf(bare_audio, &bare_result, ambe_d, &bare_cur, &bare_prev, &bare_prev_enhanced);
        }
        // Compared on the scale of the reference, which the vocoder's int16 scaling applies to.
        if (bare_ret >= 0) {
            dsd_mbe_float_to_pcm16_scale(bare_audio);
        }

        mbe_setThreadRngSeed(seed);
        state.synctype = synctype;
        tap.frames = 0;
        if (soft_path) {
            processMbeFrameSoft(&opts, &state, owner_of(state.synctype), NULL, soft, NULL);
        } else {
            processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, hard, NULL);
        }

        DSD_SNPRINTF(label, sizeof(label), "%s frame %d library call", tag, frame);
        rc |= expect_eq_int(label, lib_ret >= 0 && bare_ret >= 0, 1);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d reached the voice chain", tag, frame);
        rc |= expect_eq_int(label, tap.frames, 1);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d audio", tag, frame);
        rc |= expect_eq_mem(label, tap.samples, lib_audio, sizeof(lib_audio));
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d media", tag, frame);
        rc |= expect_eq_int(label, tap.media, (int)dsd_voice_media_of_mbe(lib_ret, lib_result.flags));
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d errs", tag, frame);
        rc |= expect_eq_int(label, state.errs, expected_errs);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d errs2", tag, frame);
        rc |= expect_eq_int(label, state.errs2, expected_errs2);
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d status", tag, frame);
        rc |= expect_eq_int(label, strcmp(state.err_str, expected_err_str), 0);
        if (frame == DSTAR_PARITY_TONE_FRAME) {
            DSD_SNPRINTF(label, sizeof(label), "%s tone frame C0 correction cost", tag);
            rc |= expect_eq_int(label, state.errs, soft_path ? 0 : 4);
            DSD_SNPRINTF(label, sizeof(label), "%s tone frame verdict", tag);
            rc |= expect_flag(label, lib_result.flags, verdict, soft_path ? 0 : 1);
            DSD_SNPRINTF(label, sizeof(label), "%s tone frame is a tone", tag);
            rc |= expect_flag(label, lib_result.flags, MBE_PROCESS_FLAG_TONE, 1);
            DSD_SNPRINTF(label, sizeof(label), "%s tone frame repeats only when rejected", tag);
            rc |= expect_flag(label, lib_result.flags, MBE_PROCESS_FLAG_REPEAT, soft_path ? 0 : 1);
        }
        if (rejected_frame) {
            DSD_SNPRINTF(label, sizeof(label), "%s frame %d is rejected", tag, frame);
            rc |= expect_flag(label, lib_result.flags, verdict, 1);
            DSD_SNPRINTF(label, sizeof(label), "%s frame %d plays as lost", tag, frame);
            rc |= expect_flag(label, lib_result.flags, MBE_PROCESS_FLAG_REPEAT, 1);
            DSD_SNPRINTF(label, sizeof(label), "%s frame %d is concealed", tag, frame);
            rc |= expect_eq_int(label, tap.media, (int)DSD_VOICE_MEDIA_CONCEALED);
        }
        if (frame == DSTAR_PARITY_REJECTED_FIRST) {
            DSD_SNPRINTF(label, sizeof(label), "%s first rejected frame plays without the verdict", tag);
            rc |= expect_flag(label, bare_result.flags, MBE_PROCESS_FLAG_REPEAT, 0);
            DSD_SNPRINTF(label, sizeof(label), "%s first rejected frame differs without the verdict", tag);
            rc |= expect_eq_int(label, audio_frames_differ(bare_audio, lib_audio), 1);
        }
        if (frame == DSTAR_PARITY_RECOVERED_FRAME) {
            DSD_SNPRINTF(label, sizeof(label), "%s the run of rejected frames reached the mute", tag);
            rc |= expect_eq_int(label, muted > 0, 1);
            DSD_SNPRINTF(label, sizeof(label), "%s the good frame after the mute plays", tag);
            rc |= expect_eq_int(label, (int)(lib_result.flags & MBE_SYNTHESIS_STATUS_FLAGS), 0);
            DSD_SNPRINTF(label, sizeof(label), "%s the good frame after the mute is speech", tag);
            rc |= expect_eq_int(label, tap.media, (int)DSD_VOICE_MEDIA_SPEECH);
        }
        if (frame == DSTAR_PARITY_ACCEPTED_FRAME) {
            DSD_SNPRINTF(label, sizeof(label), "%s four C0 errors outside the tie: verdict", tag);
            rc |= expect_flag(label, lib_result.flags, verdict, soft_path ? 0 : 1);
            DSD_SNPRINTF(label, sizeof(label), "%s four C0 errors outside the tie: repeat", tag);
            rc |= expect_flag(label, lib_result.flags, MBE_PROCESS_FLAG_REPEAT, soft_path ? 0 : 1);
        }
        if (lib_ret >= 0 && (lib_result.flags & MBE_PROCESS_FLAG_MUTE) != 0U) {
            muted++;
        }
    }

    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_mbe_frame_dstar_matches_library_frame_api(void) {
    int rc = 0;
    rc |= run_dstar_library_parity(0, DSD_SYNC_DSTAR_VOICE_POS);
    rc |= run_dstar_library_parity(1, DSD_SYNC_DSTAR_VOICE_POS);
    rc |= run_dstar_library_parity(0, DSD_SYNC_DSTAR_HD_POS);
    rc |= run_dstar_library_parity(1, DSD_SYNC_DSTAR_HD_NEG);
    return rc;
}

static int
test_process_mbe_frame_ambe2_routes_slot2_error_state(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char ambe_fr[4][24] = {{0}};
    char ambe_d[49] = {0};
    float expected_audio[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("ambe2-slot2 fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        mbe_initMbeParms(&cur2, &prev2, &prev_enhanced2);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, ambe_d, &cur2, &prev2, &prev_enhanced2);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("ambe2-slot2 fixture processes", ret >= 0, 1);
    }

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.currentslot = 1;
    state.errs = 101;
    state.errs2 = 102;
    state.errsR = 201;
    state.errs2R = 202;

    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);

    rc |= expect_eq_int("ambe2-slot2 keeps slot1 errs", state.errs, 101);
    rc |= expect_eq_int("ambe2-slot2 keeps slot1 errs2", state.errs2, 102);
    rc |= expect_eq_int("ambe2-slot2 errs", state.errsR, expected_errs);
    rc |= expect_eq_int("ambe2-slot2 errs2", state.errs2R, expected_errs2);

    return rc;
}

/* The superframe behind a D-STAR header reaches the vocoder with the header's synctype, so both kinds of synctype must
 * ignore the slot a TDMA decode left current. */
static int
run_dstar_stale_stereo_slot_case(int synctype) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    mbe_parms expected_cur;
    mbe_parms expected_prev;
    mbe_parms expected_prev_enhanced;
    char ambe_fr[4][24] = {{0}};
    char expected_ambe_d[49] = {0};
    float expected_audio[160] = {0};
    short expected_right_stage[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;
    char wav_path[1024];
    SNDFILE* wav_out = create_wav_temp(wav_path, sizeof(wav_path), "dstar_frame_wav");

    ambe_fr[0][0] = 1;
    ambe_fr[3][12] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.wav_out_f = wav_out;
    opts.dmr_stereo_wav = 1;
    mbe_initMbeParms(&expected_cur, &expected_prev, &expected_prev_enhanced);
    int ret = mbe_processAmbe3600x2400Framef(expected_audio, &result, (const char (*)[24])ambe_fr, expected_ambe_d,
                                             &expected_cur, &expected_prev, &expected_prev_enhanced);
    store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                  sizeof(expected_err_str), &result);
    rc |= expect_eq_int("dstar-second fixture processes", ret >= 0, 1);

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = synctype;
    state.currentslot = 1;
    state.audio_out_temp_bufR[0] = -4321.0F;
    state.s_r[0] = 1234;
    expected_right_stage[0] = state.s_r[0];

    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);

    dsd_call_snapshot call;
    rc |= expect_eq_int("dstar-second canonical slot0", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq_int("dstar-second canonical slot0 active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_eq_int("dstar-second canonical slot0 media", call.media_active, 1);
    rc |= expect_eq_int("dstar-second no phantom slot1", dsd_call_state_get(&state, 1U, &call), 0);
    rc |= expect_eq_int("dstar-second errs", state.errs, expected_errs);
    rc |= expect_eq_int("dstar-second errs2", state.errs2, expected_errs2);
    rc |= expect_eq_int("dstar-second status", strcmp(state.err_str, expected_err_str), 0);
    rc |= expect_eq_mem("dstar-second temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_mem("dstar-second leaves stale right unstaged", state.s_r, expected_right_stage,
                        sizeof(expected_right_stage));
    rc |= expect_eq_int("dstar-second keeps right errs", state.errsR, 0);
    rc |= expect_eq_int("dstar-second wav output opened", wav_out != NULL, 1);
    if (wav_out) {
        sf_write_sync(wav_out);
        rc |= expect_eq_int("dstar-second wav frames", (int)sf_seek(wav_out, 0, SEEK_END), 160);
        rc |= expect_eq_int("dstar-second wav close", sf_close(wav_out), 0);
        (void)remove(wav_path);
        opts.wav_out_f = NULL;
    }

    dsd_state_ext_free_all(&state);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "dstar-second failed for synctype %d\n", synctype);
    }
    return rc;
}

static int
test_process_mbe_frame_dstar_ignores_stale_stereo_slot_state(void) {
    int rc = 0;
    rc |= run_dstar_stale_stereo_slot_case(DSD_SYNC_DSTAR_VOICE_POS);
    rc |= run_dstar_stale_stereo_slot_case(DSD_SYNC_DSTAR_HD_POS);
    return rc;
}

static int
test_process_mbe_frame_media_protocol_lifecycle(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    dsd_call_snapshot call;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;

    static const int dstar_header_synctypes[] = {DSD_SYNC_DSTAR_HD_POS, DSD_SYNC_DSTAR_HD_NEG};
    for (size_t i = 0U; i < sizeof(dstar_header_synctypes) / sizeof(dstar_header_synctypes[0]); i++) {
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        state.synctype = dstar_header_synctypes[i];
        processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
        rc |= expect_eq_int("dstar-header canonical call", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_eq_int("dstar-header protocol", call.protocol, dstar_header_synctypes[i]);
        rc |= expect_eq_int("dstar-header media", call.media_active, 1);
    }

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    dsd_call_observation dstar_data = {
        .protocol = DSD_SYNC_DSTAR_HD_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_DATA,
    };
    DSD_SNPRINTF(dstar_data.source_text, sizeof(dstar_data.source_text), "%s", "N0CALL /TST");
    DSD_SNPRINTF(dstar_data.target_text, sizeof(dstar_data.target_text), "%s", "CQCQCQ");
    (void)dsd_call_state_observe(&state, &dstar_data, DSD_CALL_BOUNDARY_BEGIN);
    rc |= expect_eq_int("dstar-data initial call", dsd_call_state_get(&state, 0U, &call), 1);
    const uint64_t dstar_data_epoch = call.epoch;
    state.synctype = DSD_SYNC_DSTAR_HD_POS;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("dstar-data retained call", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq_int("dstar-data retained epoch", call.epoch == dstar_data_epoch, 1);
    rc |= expect_eq_int("dstar-data retained kind", call.kind, DSD_CALL_KIND_DATA);
    rc |= expect_eq_int("dstar-data retained source", strcmp(call.source_text, "N0CALL /TST"), 0);
    rc |= expect_eq_int("dstar-data retained target", strcmp(call.target_text, "CQCQCQ"), 0);

    static const int clear_dpmr_synctypes[] = {DSD_SYNC_DPMR_FS1_POS, DSD_SYNC_DPMR_FS4_NEG};
    for (size_t i = 0U; i < sizeof(clear_dpmr_synctypes) / sizeof(clear_dpmr_synctypes[0]); i++) {
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        const dsd_call_observation observation = {
            .protocol = clear_dpmr_synctypes[i],
            .slot = 0U,
            .kind = DSD_CALL_KIND_VOICE,
        };
        (void)dsd_call_state_observe(&state, &observation, DSD_CALL_BOUNDARY_BEGIN);
        rc |= expect_eq_int("clear-dpmr initial call", dsd_call_state_get(&state, 0U, &call), 1);
        const uint64_t epoch = call.epoch;
        state.synctype = clear_dpmr_synctypes[i];
        processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
        rc |= expect_eq_int("clear-dpmr retained call", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_eq_int("clear-dpmr retained epoch", call.epoch == epoch, 1);
        rc |= expect_eq_int("clear-dpmr retained protocol", call.protocol, clear_dpmr_synctypes[i]);
        rc |= expect_eq_int("clear-dpmr media", call.media_active, 1);
    }

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    const dsd_call_observation stale_dmr = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1234U,
    };
    (void)dsd_call_state_observe(&state, &stale_dmr, DSD_CALL_BOUNDARY_BEGIN);
    rc |= expect_eq_int("cross-protocol stale call", dsd_call_state_get(&state, 0U, &call), 1);
    const uint64_t stale_epoch = call.epoch;
    state.synctype = DSD_SYNC_DSTAR_VOICE_POS;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("cross-protocol replacement", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq_int("cross-protocol replacement epoch", call.epoch != stale_epoch, 1);
    rc |= expect_eq_int("cross-protocol replacement protocol", call.protocol, DSD_SYNC_DSTAR_VOICE_POS);
    rc |= expect_eq_int("cross-protocol replacement target", (int)call.ota_target_id, 0);
    rc |= expect_eq_int("cross-protocol replacement media", call.media_active, 1);

    static const struct {
        int call_protocol;
        int decoder_protocol;
    } decoder_overrides[] = {
        {DSD_SYNC_YSF_POS, DSD_SYNC_NXDN_POS},
        {DSD_SYNC_YSF_NEG, DSD_SYNC_P25P1_POS},
        {DSD_SYNC_DPMR_FS2_POS, DSD_SYNC_NXDN_POS},
    };

    for (size_t i = 0U; i < sizeof(decoder_overrides) / sizeof(decoder_overrides[0]); i++) {
        init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
        const dsd_call_observation observation = {
            .protocol = decoder_overrides[i].call_protocol,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 4321U,
        };
        (void)dsd_call_state_observe(&state, &observation, DSD_CALL_BOUNDARY_BEGIN);
        rc |= expect_eq_int("decoder-override initial call", dsd_call_state_get(&state, 0U, &call), 1);
        const uint64_t epoch = call.epoch;
        state.synctype = decoder_overrides[i].decoder_protocol;
        // The borrowed decoder's frame stays the borrower's.
        const dsd_voice_protocol owner = owner_of(decoder_overrides[i].call_protocol);
        if (DSD_SYNC_IS_P25P1(state.synctype)) {
            processMbeFrame(&opts, &state, owner, imbe_fr, NULL, NULL);
        } else {
            processMbeFrame(&opts, &state, owner, NULL, ambe_fr, NULL);
        }
        rc |= expect_eq_int("decoder-override retained call", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_eq_int("decoder-override retained epoch", call.epoch == epoch, 1);
        rc |= expect_eq_int("decoder-override retained protocol", call.protocol, decoder_overrides[i].call_protocol);
        rc |= expect_eq_int("decoder-override retained target", (int)call.ota_target_id, 4321);
        rc |= expect_eq_int("decoder-override media", call.media_active, 1);
    }

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_mbe_frame_x2_slot2_uses_right_error_state_and_stages_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    mbe_parms expected_cur;
    mbe_parms expected_prev;
    mbe_parms expected_prev_enhanced;
    char ambe_fr[4][24] = {{0}};
    char ambe_d[49] = {0};
    float expected_audio[160] = {0};
    short expected_right_stage[160] = {0};
    char expected_err_str[96] = {0};
    int expected_errs = -1;
    int expected_errs2 = -1;
    mbe_process_result result;
    FILE* mbe_out = tmpfile();
    char wav_path[1024];
    SNDFILE* wav_out = create_wav_temp(wav_path, sizeof(wav_path), "x2_frame_wav");

    ambe_fr[1][3] = 1;
    ambe_fr[2][17] = 1;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_stereo = 1;
    opts.mbe_out_f = mbe_out;
    opts.wav_out_f = wav_out;
    opts.static_wav_file = 1;
    int ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, &result);
    store_expected_decode_status(ret, &expected_errs, &expected_errs2, &result);
    rc |= expect_eq_int("x2-slot2 fixture decodes", ret >= 0, 1);
    if (ret >= 0) {
        mbe_initMbeParms(&expected_cur, &expected_prev, &expected_prev_enhanced);
        ret = mbe_processAmbe2450Dataf(expected_audio, &result, ambe_d, &expected_cur, &expected_prev,
                                       &expected_prev_enhanced);
        store_expected_process_status(ret, expected_audio, &expected_errs, &expected_errs2, expected_err_str,
                                      sizeof(expected_err_str), &result);
        rc |= expect_eq_int("x2-slot2 fixture processes", ret >= 0, 1);
    }

    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    state.currentslot = 1;
    state.errs = 101;
    state.errs2 = 102;
    state.errsR = 201;
    state.errs2R = 202;
    state.payload_algidR = 0x21;
    state.RR = 0x0102030405ULL;
    state.dropR = 5;
    state.audio_out_temp_bufR[0] = -4321.0F;
    state.s_r[0] = 1234;
    expected_right_stage[0] = state.s_r[0];

    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);

    rc |= expect_eq_int("x2-slot2 keeps slot1 errs", state.errs, 101);
    rc |= expect_eq_int("x2-slot2 keeps slot1 errs2", state.errs2, 102);
    rc |= expect_eq_int("x2-slot2 errs", state.errsR, expected_errs);
    rc |= expect_eq_int("x2-slot2 errs2", state.errs2R, expected_errs2);
    rc |= expect_eq_int("x2-slot2 ignores dmr crypto state", state.dropR, 5);
    rc |= expect_eq_int("x2-slot2 status", strcmp(state.err_strR, expected_err_str), 0);
    rc |= expect_eq_mem("x2-slot2 temp audio", state.audio_out_temp_buf, expected_audio, sizeof(expected_audio));
    rc |= expect_eq_mem("x2-slot2 leaves stale right unstaged", state.s_r, expected_right_stage,
                        sizeof(expected_right_stage));
    rc |= expect_eq_int("x2-slot2 mbe output opened", mbe_out != NULL, 1);
    if (mbe_out) {
        rc |= expect_eq_int("x2-slot2 mbe flush", fflush(mbe_out), 0);
        if (fseek(mbe_out, 0, SEEK_SET) != 0) {
            rc = 1;
        }
        clearerr(mbe_out);
        int first = fgetc(mbe_out);
        if (first == EOF && ferror(mbe_out)) {
            rc = 1;
        }
        rc |= expect_eq_int("x2-slot2 saved err byte", first, 0x80 | (expected_errs << 4) | expected_errs2);
        int bytes = 0;
        while (fgetc(mbe_out) != EOF) {
            bytes++;
        }
        if (ferror(mbe_out)) {
            rc = 1;
        }
        rc |= expect_eq_int("x2-slot2 saved ambe payload bytes", bytes, 7);
        fclose(mbe_out);
        opts.mbe_out_f = NULL;
    }
    rc |= expect_eq_int("x2-slot2 wav output opened", wav_out != NULL, 1);
    if (wav_out) {
        sf_write_sync(wav_out);
        // The static WAV (-w) is the mixer's, in its stereo format: the vocoder writes no mono block there (issue #654).
        rc |=
            expect_eq_int("x2-slot2 vocoder leaves the static wav to the mixer", (int)sf_seek(wav_out, 0, SEEK_END), 0);
        rc |= expect_eq_int("x2-slot2 wav close", sf_close(wav_out), 0);
        (void)remove(wav_path);
        opts.wav_out_f = NULL;
    }

    return rc;
}

/* Issue #661: MBE capture saves a frame by that frame's own verdict, classified before the save, not by the verdict
   the previous frame on the slot left (or the 0 a carrier reset leaves). Each case runs frames through the real
   vocoder into an attached capture and checks how many records each frame added. */
typedef struct {
    const char* tag;
    int synctype;
    int slot;
    int stereo;
    int reverse_mute;
    int so_first;  /* service options of the first frame (0x40: encrypted) */
    int so_second; /* and of the second */
    long want_after_first;
    long want_after_second;
} capture_verdict_case;

static long
capture_records(FILE* out, long record) {
    (void)fflush(out);
    (void)fseek(out, 0, SEEK_END);
    return ftell(out) / record;
}

static int
run_capture_verdict_case(const capture_verdict_case* c) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char ambe_fr[4][24] = {{0}};
    ambe_fr[0][0] = 1;
    ambe_fr[2][9] = 1;

    FILE* out = tmpfile();
    if (!out) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.slot1_on = 1;
    opts.slot2_on = 1;
    opts.dmr_stereo = c->stereo;
    opts.reverse_mute = c->reverse_mute;
    /* The defaults: encrypted audio muted on both slots. */
    opts.dmr_mute_encL = 1;
    opts.dmr_mute_encR = 1;
    if (c->slot == 1) {
        opts.mbe_out_fR = out;
    } else {
        opts.mbe_out_f = out;
    }
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = c->synctype;
    state.lastsynctype = c->synctype;
    state.currentslot = c->slot;
    state.dmr_stereo = c->stereo;
    /* A carrier reset left the slot verdicts clear. */
    state.mbe_slot_muted[0] = 0;
    state.mbe_slot_muted[1] = 0;
    /* P25 Phase 2: a clear call its decode gate admits, on a system whose identity is known. */
    state.p25_crypto_state[c->slot] = DSD_P25_CRYPTO_CLEAR;
    state.p25_p2_audio_allowed[c->slot] = 1;
    state.p2_wacn = 0xBEE00;
    state.p2_sysid = 0x123;
    state.p2_cc = 0x456;

    int rc = 0;
    if (c->slot == 1) {
        state.dmr_soR = c->so_first;
    } else {
        state.dmr_so = c->so_first;
    }
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    const long after_first = capture_records(out, 8);
    if (c->slot == 1) {
        state.dmr_soR = c->so_second;
    } else {
        state.dmr_so = c->so_second;
    }
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    const long after_second = capture_records(out, 8);
    if (after_first != c->want_after_first || after_second != c->want_after_second) {
        DSD_FPRINTF(stderr, "capture verdict %s: records %ld then %ld (want %ld then %ld)\n", c->tag, after_first,
                    after_second, c->want_after_first, c->want_after_second);
        rc = 1;
    }
    fclose(out);
    opts.mbe_out_f = NULL;
    opts.mbe_out_fR = NULL;
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_mbe_frame_capture_follows_each_frames_verdict(void) {
    static const capture_verdict_case cases[] = {
        /* -q mutes a clear call: none of its frames, the first included, is captured. */
        {"dmr slot 1 clear under -q", DSD_SYNC_DMR_BS_VOICE_POS, 0, 1, 1, 0x00, 0x00, 0, 0},
        {"dmr slot 2 clear under -q", DSD_SYNC_DMR_BS_VOICE_POS, 1, 1, 1, 0x00, 0x00, 0, 0},
        /* An encrypted call without a key, starting after a carrier reset. */
        {"dmr slot 1 encrypted after reset", DSD_SYNC_DMR_BS_VOICE_POS, 0, 1, 0, 0x40, 0x40, 0, 0},
        {"dmr slot 2 encrypted after reset", DSD_SYNC_DMR_BS_VOICE_POS, 1, 1, 0, 0x40, 0x40, 0, 0},
        /* A clear call after an encrypted one on the slot keeps its first frame. */
        {"dmr slot 1 clear after encrypted", DSD_SYNC_DMR_BS_VOICE_POS, 0, 1, 0, 0x40, 0x00, 0, 1},
        {"dmr slot 2 clear after encrypted", DSD_SYNC_DMR_BS_VOICE_POS, 1, 1, 0, 0x40, 0x00, 0, 1},
        /* P25 Phase 2 records by its own rule in every preset: -q keeps a clear call out, stereo or not. */
        {"p25p2 slot 1 clear under -q, stereo off", DSD_SYNC_P25P2_POS, 0, 0, 1, 0x00, 0x00, 0, 0},
        {"p25p2 slot 2 clear under -q, stereo off", DSD_SYNC_P25P2_POS, 1, 0, 1, 0x00, 0x00, 0, 0},
        {"p25p2 slot 1 clear under -q, stereo on", DSD_SYNC_P25P2_POS, 0, 1, 1, 0x00, 0x00, 0, 0},
        {"p25p2 slot 2 clear, stereo off", DSD_SYNC_P25P2_POS, 1, 0, 0, 0x00, 0x00, 1, 2},
        {"p25p2 slot 1 clear, stereo on", DSD_SYNC_P25P2_POS, 0, 1, 0, 0x00, 0x00, 1, 2},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc |= run_capture_verdict_case(&cases[i]);
    }
    return rc;
}

/* Issue #655: one verdict per frame, judged by the protocol that owns the call, decides short staging and MBE capture
   (and the per-call WAV and the mixers, which read the same dsd_state::mbe_slot_muted). The DMR service options and
   ALG ID decide DMR alone; P25 is judged by its own classification; YSF and scrambled dPMR keep their own rules while
   they decode through a borrowed NXDN or P25 Phase 1 decoder; -q classifies the transmission, so a call a key decrypts
   stays audible; and the user's encrypted-audio mute is honored by every output alike. Each case runs one frame in
   short output through the real vocoder, with an attached capture. */
enum { OWNER_DMR = 0, OWNER_NXDN, OWNER_DPMR, OWNER_P25P1, OWNER_YSF, OWNER_PROVOICE };

typedef struct {
    const char* tag;
    int owner;
    int synctype; /* the decoder the frame runs through */
    int stereo;   /* opts->dmr_stereo: no -f, -fa, -fs (1) or a mono preset such as -fn, -fm, -fy (0) */
    int reverse_mute;
    int unmute_encrypted; /* the user's toggle: dmr_mute_encL/R 0 */
    int so;
    int algid;
    int nxdn_cipher;
    unsigned long long scalar_key;
    int basic_key;
    int forced_privacy; /* -4 */
    int p25_crypto;
    int want_muted;
} owner_verdict_case;

static int
owner_verdict_dispatch_synctype(int owner) {
    switch (owner) {
        case OWNER_NXDN: return DSD_SYNC_NXDN_POS;
        case OWNER_DPMR: return DSD_SYNC_DPMR_FS2_POS;
        case OWNER_P25P1: return DSD_SYNC_P25P1_POS;
        case OWNER_YSF: return DSD_SYNC_YSF_POS;
        case OWNER_PROVOICE: return DSD_SYNC_PROVOICE_POS;
        case OWNER_DMR:
        default: return DSD_SYNC_DMR_BS_VOICE_POS;
    }
}

static int
run_owner_verdict_case(const owner_verdict_case* c, int floating, int dispatched) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    static short out_s[2][2048];
    static float out_f[2][2048];
    char imbe_fr[8][23] = {{0}};
    char ambe_fr[4][24] = {{0}};
    char imbe7100_fr[7][24] = {{0}};
    load_imbe7200_rows(k_p25p1_corrected_speech_rows, imbe_fr);
    ambe_fr[0][11] = 1;
    ambe_fr[2][20] = 1;
    imbe7100_fr[0][3] = 1;
    imbe7100_fr[4][9] = 1;

    FILE* out = tmpfile();
    if (!out) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_out = 1;
    opts.slot1_on = 1;
    opts.slot2_on = 1;
    opts.dmr_stereo = c->stereo;
    opts.reverse_mute = (uint8_t)c->reverse_mute;
    opts.dmr_mute_encL = c->unmute_encrypted ? 0 : 1;
    opts.dmr_mute_encR = c->unmute_encrypted ? 0 : 1;
    opts.trunk_tune_enc_calls = 1;
    opts.mbe_out_f = out;
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.audio_out_buf = out_s[0];
    state.audio_out_bufR = out_s[1];
    state.audio_out_buf_p = out_s[0] + 100;
    state.audio_out_buf_pR = out_s[1] + 100;
    state.audio_out_float_buf = out_f[0];
    state.audio_out_float_bufR = out_f[1];
    state.audio_out_float_buf_p = out_f[0] + 100;
    state.audio_out_float_buf_pR = out_f[1] + 100;
    state.frame_dispatch_active = 1;
    state.frame_dispatch_synctype = owner_verdict_dispatch_synctype(c->owner);
    state.frame_dispatch_active = dispatched;
    opts.floating_point = floating;
    state.synctype = c->synctype;
    state.lastsynctype = c->synctype;
    state.currentslot = 0;
    state.ysf_fich_confirmed = 1;
    state.dmr_so = c->so;
    state.payload_algid = c->algid;
    state.dmr_fid = 0x10;
    state.nxdn_cipher_type = c->nxdn_cipher;
    state.R = c->scalar_key;
    state.K = (unsigned long long)c->basic_key;
    state.M = c->forced_privacy;
    state.p25_crypto_state[0] = (dsd_p25_crypto_state)c->p25_crypto;
    state.mbe_short_silenced[0] = 0U;

    processMbeFrame(&opts, &state, owner_of(owner_verdict_dispatch_synctype(c->owner)), imbe_fr, ambe_fr, imbe7100_fr);

    int rc = 0;
    char tag[192];
    DSD_SNPRINTF(tag, sizeof tag, "owner verdict %s: verdict", c->tag);
    rc |= expect_eq_int(tag, state.mbe_slot_muted[0], c->want_muted);
    DSD_SNPRINTF(tag, sizeof tag, "owner verdict %s: short staging", c->tag);
    rc |= expect_eq_int(tag, state.mbe_short_silenced[0], c->want_muted);
    (void)fflush(out);
    (void)fseek(out, 0, SEEK_END);
    DSD_SNPRINTF(tag, sizeof tag, "owner verdict %s: captured", c->tag);
    rc |= expect_eq_int(tag, ftell(out) > 0, !c->want_muted);
    DSD_SNPRINTF(tag, sizeof tag, "owner verdict %s: options untouched", c->tag);
    rc |= expect_eq_int(
        tag, opts.dmr_mute_encL == (c->unmute_encrypted ? 0 : 1) && opts.dmr_mute_encR == (c->unmute_encrypted ? 0 : 1),
        1);
    fclose(out);
    opts.mbe_out_f = NULL;
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_mbe_frame_verdict_by_owning_protocol(void) {
    enum { CLR = DSD_P25_CRYPTO_CLEAR, BLK = DSD_P25_CRYPTO_BLOCKED, UNK = DSD_P25_CRYPTO_UNKNOWN };

    static const owner_verdict_case cases[] = {
        /* NXDN in AUTO: its cipher decides, not DMR service options NXDN never sets (item 1). */
        {"auto nxdn cipher 1 no key", OWNER_NXDN, DSD_SYNC_NXDN_POS, 1, 0, 0, 0, 0, 1, 0, 0, 0, UNK, 1},
        {"auto nxdn cipher 1 keyed", OWNER_NXDN, DSD_SYNC_NXDN_POS, 1, 0, 0, 0, 0, 1, 1234, 0, 0, UNK, 0},
        {"auto nxdn cipher 3 no key", OWNER_NXDN, DSD_SYNC_NXDN_POS, 1, 0, 0, 0, 0, 3, 0, 0, 0, UNK, 1},
        {"auto nxdn clear with stale dmr so", OWNER_NXDN, DSD_SYNC_NXDN_POS, 1, 0, 0, 0x40, 0x21, 0, 0, 0, 0, UNK, 0},
        {"auto nxdn encrypted unmuted by user", OWNER_NXDN, DSD_SYNC_NXDN_POS, 1, 0, 1, 0, 0, 1, 0, 0, 0, UNK, 0},
        {"-fn nxdn cipher 1 no key", OWNER_NXDN, DSD_SYNC_NXDN_POS, 0, 0, 0, 0, 0, 1, 0, 0, 0, UNK, 1},
        {"-fn nxdn clear under -q", OWNER_NXDN, DSD_SYNC_NXDN_POS, 0, 1, 0, 0, 0, 0, 0, 0, 0, UNK, 1},
        {"-fn nxdn keyed under -q", OWNER_NXDN, DSD_SYNC_NXDN_POS, 0, 1, 0, 0, 0, 1, 1234, 0, 0, UNK, 0},
        /* dPMR: a scrambled half decodes through the NXDN decoder and is judged as scrambled dPMR (items 1, 7). */
        {"auto scrambled dpmr no key", OWNER_DPMR, DSD_SYNC_NXDN_POS, 1, 0, 0, 0, 0, 1, 0, 0, 0, UNK, 1},
        {"auto scrambled dpmr keyed", OWNER_DPMR, DSD_SYNC_NXDN_POS, 1, 0, 0, 0, 0, 1, 1234, 0, 0, UNK, 0},
        {"-fm clear dpmr half", OWNER_DPMR, DSD_SYNC_DPMR_FS2_POS, 0, 0, 0, 0, 0, 0, 0, 0, 0, UNK, 0},
        {"auto clear dpmr half", OWNER_DPMR, DSD_SYNC_DPMR_FS2_POS, 1, 0, 0, 0, 0, 0, 0, 0, 0, UNK, 0},
        /* P25 Phase 1: SO 0x40 with ALGID 0x80 is clear by P25's classification (item 2). */
        {"p25p1 so 0x40 algid 0x80 clear, stereo", OWNER_P25P1, DSD_SYNC_P25P1_POS, 1, 0, 0, 0x40, 0x80, 0, 0, 0, 0,
         CLR, 0},
        {"p25p1 so 0x40 algid 0x80 clear, mono", OWNER_P25P1, DSD_SYNC_P25P1_POS, 0, 0, 0, 0x40, 0x80, 0, 0, 0, 0, CLR,
         0},
        {"p25p1 locked out, stereo", OWNER_P25P1, DSD_SYNC_P25P1_POS, 1, 0, 0, 0x40, 0x84, 0, 0, 0, 0, BLK, 1},
        {"p25p1 clear under -q", OWNER_P25P1, DSD_SYNC_P25P1_POS, 1, 1, 0, 0, 0x80, 0, 0, 0, 0, CLR, 1},
        /* YSF full rate and V/D1 borrow a decoder; YSF classifies no encryption, so they play (item 3). */
        {"-fy ysf full rate", OWNER_YSF, DSD_SYNC_P25P1_POS, 0, 0, 0, 0, 0, 0, 0, 0, 0, UNK, 0},
        {"-fy ysf full rate under -q", OWNER_YSF, DSD_SYNC_P25P1_POS, 0, 1, 0, 0, 0, 0, 0, 0, 0, UNK, 0},
        {"auto ysf full rate with stale dmr so", OWNER_YSF, DSD_SYNC_P25P1_POS, 1, 0, 0, 0x40, 0x21, 0, 0, 0, 0, UNK,
         0},
        {"auto ysf v/d1 with stale nxdn cipher", OWNER_YSF, DSD_SYNC_NXDN_POS, 1, 0, 0, 0, 0, 1, 0, 0, 0, UNK, 0},
        /* DMR: -q classifies the transmission (item 5), the user's unmute plays an undecryptable call (item 4). */
        {"dmr keyed rc4 under -q", OWNER_DMR, DSD_SYNC_DMR_BS_VOICE_POS, 1, 1, 0, 0x40, 0x21, 0, 0x1234567890ULL, 0, 0,
         UNK, 0},
        {"dmr keyed rc4", OWNER_DMR, DSD_SYNC_DMR_BS_VOICE_POS, 1, 0, 0, 0x40, 0x21, 0, 0x1234567890ULL, 0, 0, UNK, 0},
        {"dmr clear under -q", OWNER_DMR, DSD_SYNC_DMR_BS_VOICE_POS, 1, 1, 0, 0, 0, 0, 0, 0, 0, UNK, 1},
        {"dmr undecryptable under -q", OWNER_DMR, DSD_SYNC_DMR_BS_VOICE_POS, 1, 1, 0, 0x40, 0x24, 0, 0, 0, 0, UNK, 0},
        {"dmr undecryptable", OWNER_DMR, DSD_SYNC_DMR_BS_VOICE_POS, 1, 0, 0, 0x40, 0x24, 0, 0, 0, 0, UNK, 1},
        {"dmr undecryptable unmuted by user", OWNER_DMR, DSD_SYNC_DMR_BS_VOICE_POS, 1, 0, 1, 0x40, 0x24, 0, 0, 0, 0,
         UNK, 0},
        /* Forced Basic Privacy (-4 -b) over a signalled ALG ID its key cannot match still plays what it decoded. */
        {"dmr forced bp over alg 0x21", OWNER_DMR, DSD_SYNC_DMR_BS_VOICE_POS, 1, 0, 0, 0x40, 0x21, 0, 0, 5, 1, UNK, 0},
        /* ProVoice classifies no encryption: -q never mutes it, in AUTO either. */
        {"auto provoice under -q", OWNER_PROVOICE, DSD_SYNC_PROVOICE_POS, 1, 1, 0, 0x40, 0x21, 0, 0, 0, 0, UNK, 0},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int floating = 0; floating <= 1; floating++) {
            for (int dispatched = 0; dispatched <= 1; dispatched++) {
                rc |= run_owner_verdict_case(&cases[i], floating, dispatched);
            }
        }
    }
    return rc;
}

typedef struct {
    int count;
    int with_suffix;
    const char* suffix;
} capture_dir_ctx;

static int
count_capture_dir_entry(const char* name, void* user) {
    capture_dir_ctx* ctx = (capture_dir_ctx*)user;
    ctx->count++;
    const size_t n = strlen(name);
    const size_t k = strlen(ctx->suffix);
    if (n >= k && strcmp(name + n - k, ctx->suffix) == 0) {
        ctx->with_suffix++;
    }
    return 0;
}

static int
remove_capture_dir_entry(const char* name, void* user) {
    char path[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(path, sizeof path, "%s%c%s", (const char*)user, dsd_test_path_sep(), name);
    (void)remove(path);
    return 0;
}

static void
remove_capture_dir(const char* dir) {
    (void)dsd_dir_list(dir, remove_capture_dir_entry, (void*)dir);
    (void)dsd_test_rmdir(dir);
}

/* Issue #661: the writer creates the capture with the vocoder's first frame. A frame YSF decoded through the borrowed
   NXDN decoder belongs to YSF's capture, a real NXDN frame to its own; X2 records both slots in one file; DMR mono
   writes only the slot it plays, into that slot's file. */
static int
test_process_mbe_frame_capture_files_follow_the_frame(void) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur;
    static mbe_parms prev;
    static mbe_parms prev_enhanced;
    static mbe_parms cur2;
    static mbe_parms prev2;
    static mbe_parms prev_enhanced2;
    char ambe_fr[4][24] = {{0}};
    ambe_fr[0][0] = 1;
    ambe_fr[2][9] = 1;
    int rc = 0;

    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_capture_owner")) {
        return 1;
    }

    /* YSF V/D1 (NXDN decoder borrowed), then real NXDN. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s", dir);
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.ysf_fich_confirmed = 1;
    state.frame_dispatch_active = 1;
    state.frame_dispatch_synctype = DSD_SYNC_YSF_POS;
    state.synctype = DSD_SYNC_NXDN_POS;
    processMbeFrame(&opts, &state, DSD_VOICE_PROTOCOL_YSF, NULL, ambe_fr, NULL);
    rc |= expect_eq_int("borrowed frame captured by ysf", opts.mbe_out_owner, dsd_mbe_out_owner_of(DSD_SYNC_YSF_NEG));
    state.frame_dispatch_synctype = DSD_SYNC_NXDN_POS;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |=
        expect_eq_int("real nxdn frame captured by nxdn", opts.mbe_out_owner, dsd_mbe_out_owner_of(DSD_SYNC_NXDN_NEG));
    closeMbeOutFile(&opts, &state);
    capture_dir_ctx ctx = {0, 0, ".amb"};
    (void)dsd_dir_list(dir, count_capture_dir_entry, &ctx);
    rc |= expect_eq_int("ysf and nxdn captures apart", ctx.with_suffix, 2);
    dsd_state_ext_free_all(&state);
    remove_capture_dir(dir);
    (void)dsd_mkdir(dir, 0700);

    /* X2: slot 1 and slot 2 frames, one file. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s", dir);
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    state.currentslot = 0;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    state.currentslot = 1;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("x2 writes no slot 2 file", opts.mbe_out_fR == NULL ? 1 : 0, 1);
    closeMbeOutFile(&opts, &state);
    capture_dir_ctx x2_ctx = {0, 0, "_S1.amb"};
    (void)dsd_dir_list(dir, count_capture_dir_entry, &x2_ctx);
    rc |= expect_eq_int("x2 one file for both slots", x2_ctx.count, 1);
    rc |= expect_eq_int("x2 file is slot 1's", x2_ctx.with_suffix, 1);
    dsd_state_ext_free_all(&state);
    remove_capture_dir(dir);
    (void)dsd_mkdir(dir, 0700);

    /* DMR mono playing slot 2: a slot 1 frame writes nothing, a slot 2 frame creates the slot 2 file. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    pass_through_voice_chain(&opts);
    opts.floating_point = 1;
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    opts.dmr_mono = 1;
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s", dir);
    init_mbe_state(&state, &cur, &prev, &prev_enhanced, &cur2, &prev2, &prev_enhanced2);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.dmr_mono_slot = 1;
    state.currentslot = 0;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("dmr mono: slot not played creates nothing", opts.mbe_out_f == NULL ? 1 : 0, 1);
    state.currentslot = 1;
    processMbeFrame(&opts, &state, owner_of(state.synctype), NULL, ambe_fr, NULL);
    rc |= expect_eq_int("dmr mono: played slot creates its file", opts.mbe_out_fR != NULL ? 1 : 0, 1);
    closeMbeOutFileR(&opts, &state);
    capture_dir_ctx mono_ctx = {0, 0, "_S2.amb"};
    (void)dsd_dir_list(dir, count_capture_dir_entry, &mono_ctx);
    rc |= expect_eq_int("dmr mono: one file", mono_ctx.count, 1);
    rc |= expect_eq_int("dmr mono: slot 2's", mono_ctx.with_suffix, 1);
    dsd_state_ext_free_all(&state);
    remove_capture_dir(dir);
    return rc;
}

/* Issue #654: the mono mixer blocks one run played, counted through the UDP blast hook. */
static int g_mono_mix_blocks = 0;
static size_t g_mono_mix_bytes = 0;

static void
mono_mix_count_blast(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    (void)data;
    g_mono_mix_blocks++;
    g_mono_mix_bytes += nsam;
}

static SNDFILE*
create_wav_temp_channels(char* path, size_t path_size, const char* prefix, int channels) {
    int fd = create_playback_temp(path, path_size, prefix);
    if (fd < 0) {
        return NULL;
    }
    dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = 8000;
    info.channels = channels;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* wav = sf_open(path, SFM_WRITE, &info);
    if (wav == NULL) {
        (void)remove(path);
    }
    return wav;
}

/* Reads up to @p cap samples of a closed WAV; returns its frame count (-1 when unreadable) and its channels. */
static long
read_wav_back(const char* path, short* samples, size_t cap, int* channels) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* wav = sf_open(path, SFM_READ, &info);
    if (wav == NULL) {
        return -1;
    }
    const size_t want = (size_t)info.frames * (size_t)info.channels;
    (void)sf_read_short(wav, samples, (sf_count_t)(want < cap ? want : cap));
    sf_close(wav);
    *channels = info.channels;
    return (long)info.frames;
}

enum { X2_SEQ_FRAMES = 5 };

/* One X2-TDMA scenario: a frame sequence over both timeslots, each through the vocoder and then the mono mixer the
 * output format dispatches to, as x2tdma_process_voice_frame() runs them. */
static int
x2_sequence_check(int floating_point, int channels, int per_call, int slot1_on, int slot2_on) {
    static const int slots[X2_SEQ_FRAMES] = {0, 1, 0, 1, 0};
    static short expected[X2_SEQ_FRAMES][160];
    static short got[X2_SEQ_FRAMES * 320];
    char tag[192];
    char label[256];
    DSD_SNPRINTF(tag, sizeof(tag), "x2 sequence %s %dch %s V%d%d", floating_point ? "float" : "short", channels,
                 per_call ? "-P" : "-w", slot1_on, slot2_on);

    dsd_opts* opts = dmr_mix_new_opts(floating_point, 0);
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initState(state);
    opts->pulse_digi_out_channels = channels;
    opts->pulse_digi_rate_out = 8000;
    opts->slot1_on = slot1_on;
    opts->slot2_on = slot2_on;

    char path[2][1024];
    SNDFILE* wav[2] = {NULL, NULL};
    if (per_call) {
        wav[0] = create_wav_temp_channels(path[0], sizeof(path[0]), "x2_seq_s1", 1);
        wav[1] = create_wav_temp_channels(path[1], sizeof(path[1]), "x2_seq_s2", 1);
        opts->wav_out_f = wav[0];
        opts->wav_out_fR = wav[1];
        opts->dmr_stereo_wav = 1;
        opts->static_wav_file = 0;
    } else {
        wav[0] = create_wav_temp_channels(path[0], sizeof(path[0]), "x2_seq_static", 2);
        opts->wav_out_f = wav[0];
        opts->dmr_stereo_wav = 0;
        opts->static_wav_file = 1;
    }
    if (wav[0] == NULL || (per_call && wav[1] == NULL)) {
        for (int w = 0; w < 2; w++) {
            if (wav[w] != NULL) {
                sf_close(wav[w]);
                (void)remove(path[w]);
            }
        }
        freeState(state);
        free(state);
        free(opts);
        return 1;
    }

    state->synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    state->lastsynctype = DSD_SYNC_X2TDMA_VOICE_POS;
    x2_slots_judged_clear(state);
    dsd_udp_audio_hooks hooks = {0};
    hooks.blast = mono_mix_count_blast;
    dsd_udp_audio_hooks_set(hooks);

    int rc = 0;
    int played[X2_SEQ_FRAMES] = {0};
    int nonzero = 0;
    for (int f = 0; f < X2_SEQ_FRAMES; f++) {
        char ambe_fr[4][24] = {{0}};
        // Each timeslot carries its own voice, decoded through its own history.
        if (slots[f] == 0) {
            ambe_fr[0][2] = 1;
            ambe_fr[2][15] = 1;
        } else {
            ambe_fr[1][3] = 1;
            ambe_fr[2][17] = 1;
            ambe_fr[0][5] = 1;
        }
        state->currentslot = slots[f];
        processMbeFrame(opts, state, owner_of(state->synctype), NULL, ambe_fr, NULL);
        // What this frame's recordings must hold: the 16-bit mono frame the vocoder staged (after the short gain).
        for (int i = 0; i < 160; i++) {
            float v = state->audio_out_temp_buf[i];
            v = v > 32767.0f ? 32767.0f : (v < -32768.0f ? -32768.0f : v);
            expected[f][i] = voice_pcm16(v);
            nonzero |= expected[f][i] != 0;
        }
        g_mono_mix_blocks = 0;
        g_mono_mix_bytes = 0;
        dsd_play_synthesized_voice(opts, state);
        played[f] = g_mono_mix_blocks;
        const int want = slots[f] == 1 ? slot2_on : slot1_on;
        DSD_SNPRINTF(label, sizeof(label), "%s frame %d (slot %d) playback", tag, f, slots[f] + 1);
        rc |= expect_eq_int(label, played[f], want);
        if (want) {
            const size_t width = floating_point ? sizeof(float) : sizeof(short);
            DSD_SNPRINTF(label, sizeof(label), "%s frame %d plays one 20 ms frame", tag, f);
            rc |= expect_eq_int(label, (int)g_mono_mix_bytes, (int)(160U * (size_t)channels * width));
        }
    }
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    rc |= expect_eq_int("x2 sequence fixture decodes audible voice", nonzero, 1);

    sf_close(wav[0]);
    opts->wav_out_f = NULL;
    if (wav[1] != NULL) {
        sf_close(wav[1]);
        opts->wav_out_fR = NULL;
    }

    if (per_call) {
        // Each timeslot's frames, and only those, in its own per-call file, in order.
        for (int slot = 0; slot < 2; slot++) {
            int ch = 0;
            const long frames = read_wav_back(path[slot], got, sizeof(got) / sizeof(got[0]), &ch);
            int want_frames = 0;
            int same = 1;
            for (int f = 0; f < X2_SEQ_FRAMES; f++) {
                if (slots[f] != slot) {
                    continue;
                }
                for (int i = 0; i < 160 && frames >= (long)(want_frames + 1) * 160; i++) {
                    same &= got[(want_frames * 160) + i] == expected[f][i];
                }
                want_frames++;
            }
            DSD_SNPRINTF(label, sizeof(label), "%s slot %d per-call frames", tag, slot + 1);
            rc |= expect_eq_int(label, (int)frames, want_frames * 160);
            DSD_SNPRINTF(label, sizeof(label), "%s slot %d per-call holds its own voice", tag, slot + 1);
            rc |= expect_eq_int(label, same, 1);
            (void)remove(path[slot]);
        }
    } else {
        int ch = 0;
        const long frames = read_wav_back(path[0], got, sizeof(got) / sizeof(got[0]), &ch);
        DSD_SNPRINTF(label, sizeof(label), "%s static wav stays stereo", tag);
        rc |= expect_eq_int(label, ch, 2);
        int want_frames = 0;
        int same = 1;
        {
            // Every played frame once in either sink format: no mono block, no switched-off slot.
            for (int f = 0; f < X2_SEQ_FRAMES; f++) {
                if (!played[f]) {
                    continue;
                }
                for (int i = 0; i < 160 && frames >= (long)(want_frames + 1) * 160; i++) {
                    same &= got[(want_frames * 320) + (i * 2)] == expected[f][i];
                    same &= got[(want_frames * 320) + (i * 2) + 1] == expected[f][i];
                }
                want_frames++;
            }
        }
        DSD_SNPRINTF(label, sizeof(label), "%s static wav frames", tag);
        rc |= expect_eq_int(label, (int)frames, want_frames * 160);
        DSD_SNPRINTF(label, sizeof(label), "%s static wav holds the played frames", tag);
        rc |= expect_eq_int(label, same, 1);
        (void)remove(path[0]);
    }
    freeState(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #654: X2-TDMA plays both timeslots through the mono mixers. Under -w the static WAV holds only the stereo
 * blocks the mixer played, one per decoded frame; under -P each timeslot's frames go to that timeslot's per-call file;
 * and -V switches each timeslot by its own switch, in playback and the static WAV alike. */
static int
test_x2_sequence_records_and_switches_each_timeslot(void) {
    int rc = 0;
    for (int floating_point = 0; floating_point <= 1; floating_point++) {
        for (int channels = 1; channels <= 2; channels++) {
            rc |= x2_sequence_check(floating_point, channels, 1, 1, 1);
            rc |= x2_sequence_check(floating_point, channels, 0, 1, 1);
            rc |= x2_sequence_check(floating_point, channels, 0, 1, 0);
            rc |= x2_sequence_check(floating_point, channels, 0, 0, 1);
        }
    }
    return rc;
}

/* Issue #654: the short mono mixer (-fn, -fi, -fm, dPMR, ProVoice) plays exactly the frame the vocoder staged. An
 * encrypted NXDN frame without its key stages no short samples, so it neither plays nor grows the static WAV, even
 * when an earlier frame (a DMR burst whose pair never reached its mixer) left samples counted; a clear frame then
 * plays and records exactly 20 ms. */
static int
check_mono_mixer_plays_only_the_frame_the_vocoder_staged(int floating) {
    dsd_opts* opts = dmr_mix_new_opts(floating, 0);
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initState(state);
    opts->pulse_digi_out_channels = 1;
    opts->pulse_digi_rate_out = 8000;
    opts->dmr_stereo = 0;
    opts->dmr_mute_encL = 1;
    char path[1024];
    SNDFILE* wav = create_wav_temp_channels(path, sizeof(path), "mono_staged_static", 2);
    if (wav == NULL) {
        freeState(state);
        free(state);
        free(opts);
        return 1;
    }
    opts->wav_out_f = wav;
    opts->static_wav_file = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    dsd_udp_audio_hooks hooks = {0};
    hooks.blast = mono_mix_count_blast;
    dsd_udp_audio_hooks_set(hooks);

    char ambe_fr[4][24] = {{0}};
    ambe_fr[0][2] = 1;
    ambe_fr[2][15] = 1;
    int rc = 0;
    g_mono_mix_blocks = 0;
    for (int f = 0; f < 3; f++) {
        // Stale short samples and a stale count, as an unmixed DMR pair leaves them.
        for (int i = 0; i < 160; i++) {
            state->s_l[i] = 1234;
        }
        state->audio_out_idx = 160 * (f + 1);
        state->nxdn_cipher_type = 1; // encrypted, no key
        processMbeFrame(opts, state, owner_of(state->synctype), NULL, ambe_fr, NULL);
        playSynthesizedVoiceMS(opts, state);
    }
    rc |= expect_eq_int("encrypted nxdn without key plays nothing", g_mono_mix_blocks, 0);

    state->nxdn_cipher_type = 0;
    state->audio_out_idx = 480;
    g_mono_mix_bytes = 0;
    processMbeFrame(opts, state, owner_of(state->synctype), NULL, ambe_fr, NULL);
    playSynthesizedVoiceMS(opts, state);
    rc |= expect_eq_int("clear nxdn plays one frame", g_mono_mix_blocks, 1);
    const size_t width = floating ? sizeof(float) : sizeof(short);
    rc |= expect_eq_int("clear nxdn plays 20 ms", (int)g_mono_mix_bytes, (int)(160U * width));
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});

    sf_close(wav);
    opts->wav_out_f = NULL;
    static short got[4 * 320];
    int ch = 0;
    const long frames = read_wav_back(path, got, sizeof(got) / sizeof(got[0]), &ch);
    rc |= expect_eq_int("static wav grows only by the clear frame", (int)frames, 160);
    (void)remove(path);
    freeState(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_mono_mixer_plays_only_the_frame_the_vocoder_staged(void) {
    return check_mono_mixer_plays_only_the_frame_the_vocoder_staged(0)
           | check_mono_mixer_plays_only_the_frame_the_vocoder_staged(1);
}

/* The voice chain on the vocoder's paths (issue #653). Each case decodes the same frames under one output setting and
   returns the per-call WAV and the chained frames. */
enum { CHAIN_FRAMES = 8 };

typedef struct {
    const char* tag;
    int floating;   /* -y */
    int audio_out;  /* 0: -o null, or muted from the start */
    int mute_after; /* muted from this frame on (0: never) */
    int stereo;     /* a stereo-active preset (-fa / -fs) */
    int hpf;        /* -v 0x8 */
} chain_output_case;

typedef struct {
    int protocol;
    int slot;
    const char* tag;
} chain_protocol_case;

static void
chain_case_frame(int protocol, int frame, char imbe_fr[8][23], char ambe_fr[4][24]) {
    DSD_MEMSET(imbe_fr, 0, 8 * 23);
    DSD_MEMSET(ambe_fr, 0, 4 * 24);
    if (DSD_SYNC_IS_P25P1(protocol)) {
        load_imbe7200_rows((frame % 3 == 1) ? k_p25p1_clean_silence_rows : k_p25p1_corrected_speech_rows, imbe_fr);
        return;
    }
    if (DSD_SYNC_IS_DSTAR(protocol)) {
        (void)build_dstar_voice_frame(frame, ambe_fr);
        return;
    }
    char ambe_d[49];
    int errs = 0;
    int errs2 = 0;
    mbe_process_result result;
    (void)prepare_active_ambe2450_fixture(ambe_fr, ambe_d, &errs, &errs2, &result);
}

/* What the mono mixer of a chain case emitted to UDP, as int16-scale samples whichever the format. */
static float g_chain_emitted[CHAIN_FRAMES * 160];
static int g_chain_emitted_count;
static int g_chain_emitted_float;

static void
chain_capture_emitted(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    const size_t width = g_chain_emitted_float ? sizeof(float) : sizeof(short);
    for (size_t i = 0; i < nsam / width && g_chain_emitted_count < CHAIN_FRAMES * 160; i++) {
        if (g_chain_emitted_float) {
            float v = 0.0f;
            DSD_MEMCPY(&v, (const uint8_t*)data + (i * width), sizeof(v));
            g_chain_emitted[g_chain_emitted_count++] = v * 32768.0f;
        } else {
            short v = 0;
            DSD_MEMCPY(&v, (const uint8_t*)data + (i * width), sizeof(v));
            g_chain_emitted[g_chain_emitted_count++] = (float)v;
        }
    }
}

/* Decodes CHAIN_FRAMES frames of @p p under @p c. @p wav gets the slot's per-call WAV samples (@p wav_count of them),
   @p chained each frame's chain output and @p staged the shared short staging. Single-slot protocols then play each
   frame through the mono mixer into g_chain_emitted in the selected sink format. */
static int
run_chain_case(const chain_protocol_case* p, const chain_output_case* c, short* wav, int* wav_count,
               float chained[CHAIN_FRAMES][160], short staged[CHAIN_FRAMES][160], float* gain_out) {
    char wav_path[1024];
    SNDFILE* file = create_wav_temp(wav_path, sizeof(wav_path), "voice_chain_wav");
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!file || !opts || !state) {
        if (file) {
            sf_close(file);
            (void)remove(wav_path);
        }
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    opts->audio_out_type = 8;
    opts->audio_out = c->audio_out;
    opts->floating_point = c->floating;
    opts->use_hpf_d = c->hpf;
    opts->dmr_stereo = (c->stereo || DSD_SYNC_IS_DMR(p->protocol)) ? 1 : 0;
    opts->dmr_stereo_wav = 1;
    opts->static_wav_file = 0;
    opts->slot1_on = 1;
    opts->slot2_on = 1;
    opts->audio_gain = 0.0f;
    opts->audio_gainR = 0.0f;
    if (p->slot == 1) {
        opts->wav_out_fR = file;
    } else {
        opts->wav_out_f = file;
    }
    state->synctype = p->protocol;
    state->lastsynctype = p->protocol;
    state->currentslot = p->slot;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    x2_slots_judged_clear(state);
    opts->pulse_digi_out_channels = 1;
    g_chain_emitted_count = 0;
    g_chain_emitted_float = c->floating;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast = chain_capture_emitted});

    char imbe_fr[8][23];
    char ambe_fr[4][24];
    for (int f = 0; f < CHAIN_FRAMES; f++) {
        if (c->mute_after > 0 && f >= c->mute_after) {
            opts->audio_out = 0;
        }
        chain_case_frame(p->protocol, f, imbe_fr, ambe_fr);
        mbe_setThreadRngSeed(4100U + (uint32_t)f);
        processMbeFrame(opts, state, owner_of(state->synctype), imbe_fr, ambe_fr, NULL);
        const int right = p->slot == 1 && !DSD_SYNC_IS_X2TDMA(p->protocol);
        DSD_MEMCPY(chained[f], right ? state->audio_out_temp_bufR : state->audio_out_temp_buf, sizeof(chained[f]));
        DSD_MEMCPY(staged[f], right ? state->s_r : state->s_l, sizeof(staged[f]));
        if (!DSD_SYNC_IS_DMR(p->protocol)) {
            playSynthesizedVoiceMS(opts, state);
        }
        // Keep the output ring inside its allocation, as the mixers do after each pass.
        state->audio_out_buf_p = state->audio_out_buf + 100;
        state->audio_out_float_buf_p = state->audio_out_float_buf + 100;
        state->audio_out_buf_pR = state->audio_out_bufR + 100;
        state->audio_out_float_buf_pR = state->audio_out_float_bufR + 100;
        state->audio_out_idx = state->audio_out_idx2 = state->audio_out_idxR = state->audio_out_idx2R = 0;
    }
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    *gain_out = p->slot == 1 ? state->aout_gainR : state->aout_gain;
    const int chain_slot = p->slot == 1 ? 1 : 0;
    const dsd_speech_agc* agc = dsd_voice_level_agc(state, chain_slot);
    const dsd_speech_agc* other = dsd_voice_level_agc(state, 1 - chain_slot);
    sf_close(file);
    opts->wav_out_f = NULL;
    opts->wav_out_fR = NULL;

    // The call's slot ran its speech AGC on every frame, and its readout is that AGC's gain; the other slot's ran none.
    int rc = expect_eq_int("voice chain: the slot's speech AGC ran on every frame",
                           agc != NULL && agc->frames == (uint64_t)CHAIN_FRAMES, 1);
    rc |= expect_eq_int("voice chain: the readout is the AGC's gain",
                        agc != NULL && fabsf(*gain_out - dsd_speech_agc_gain_db(agc)) < 1e-6f, 1);
    rc |= expect_eq_int("voice chain: the other slot's speech AGC untouched", other != NULL && other->frames == 0U, 1);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
    *wav_count = 0;
    if (written) {
        *wav_count = (int)sf_read_short(written, wav, CHAIN_FRAMES * 160);
        sf_close(written);
    }
    (void)remove(wav_path);
    freeState(state);
    free(state);
    free(opts);
    return rc;
}

/* One decoded call gives one per-call WAV whatever the output format, the output type, a mute partway through or the
   preset, and it holds the filtered, gained samples that play: the float output's frame is exactly the short output's after sink conversion (issue #653). */
static int
test_voice_chain_per_call_wav_is_format_independent(void) {
    static const chain_protocol_case protocols[] = {
        {DSD_SYNC_P25P1_POS, 0, "p25p1"},
        {DSD_SYNC_NXDN_POS, 0, "nxdn"},
        {DSD_SYNC_DMR_BS_VOICE_POS, 1, "dmr slot 2"},
        {DSD_SYNC_DSTAR_VOICE_POS, 0, "dstar"},
        {DSD_SYNC_X2TDMA_VOICE_POS, 1, "x2 slot 2"},
    };
    static const chain_output_case outputs[] = {
        {"short", 0, 1, 0, 0, 1},
        {"float", 1, 1, 0, 0, 1},
        {"short -o null", 0, 0, 0, 0, 1},
        {"float -o null", 1, 0, 0, 0, 1},
        {"short muted partway", 0, 1, 3, 0, 1},
        {"short stereo preset", 0, 1, 0, 1, 1},
        {"float stereo preset", 1, 1, 0, 1, 1},
    };
    static const chain_output_case unfiltered = {"short high-pass off", 0, 1, 0, 0, 0};
    static short ref_wav[CHAIN_FRAMES * 160];
    static short wav[CHAIN_FRAMES * 160];
    static float ref_chained[CHAIN_FRAMES][160];
    static float chained[CHAIN_FRAMES][160];
    static short ref_staged[CHAIN_FRAMES][160];
    static short staged[CHAIN_FRAMES][160];
    static float ref_emitted[CHAIN_FRAMES * 160];
    char label[160];
    int rc = 0;
    for (size_t p = 0; p < sizeof(protocols) / sizeof(protocols[0]); p++) {
        int ref_count = 0;
        float ref_gain = 0.0f;
        rc |= run_chain_case(&protocols[p], &outputs[0], ref_wav, &ref_count, ref_chained, ref_staged, &ref_gain);
        const int ref_emitted_count = g_chain_emitted_count;
        DSD_MEMCPY(ref_emitted, g_chain_emitted, sizeof(ref_emitted));
        if (!DSD_SYNC_IS_DMR(protocols[p].protocol)) {
            // The short mono mixer played the per-call WAV's samples.
            DSD_SNPRINTF(label, sizeof(label), "voice chain %s: short playback is the per-call WAV", protocols[p].tag);
            int same = ref_emitted_count == ref_count;
            for (int i = 0; same && i < ref_count; i++) {
                same = fabsf(ref_emitted[i] - (float)ref_wav[i]) < 0.5f;
            }
            rc |= expect_eq_int(label, same, 1);
        }
        DSD_SNPRINTF(label, sizeof(label), "voice chain %s: per-call WAV holds every frame", protocols[p].tag);
        rc |= expect_eq_int(label, ref_count, CHAIN_FRAMES * 160);
        int peak = 0;
        for (int i = 0; i < ref_count; i++) {
            const int a = ref_wav[i] < 0 ? -ref_wav[i] : ref_wav[i];
            peak = a > peak ? a : peak;
        }
        // The recording is not silent (run_chain_case checked the speech AGC ran on every frame).
        DSD_SNPRINTF(label, sizeof(label), "voice chain %s: the recording carries the call", protocols[p].tag);
        rc |= expect_eq_int(label, peak > 0, 1);
        // What the short output staged is the chain output it wrote to the WAV.
        DSD_SNPRINTF(label, sizeof(label), "voice chain %s: short staging is the per-call WAV", protocols[p].tag);
        rc |= expect_eq_mem(label, ref_staged, ref_wav, sizeof(ref_staged));

        for (size_t o = 1; o < sizeof(outputs) / sizeof(outputs[0]); o++) {
            int count = 0;
            float gain = 0.0f;
            rc |= run_chain_case(&protocols[p], &outputs[o], wav, &count, chained, staged, &gain);
            DSD_SNPRINTF(label, sizeof(label), "voice chain %s %s: per-call WAV length", protocols[p].tag,
                         outputs[o].tag);
            rc |= expect_eq_int(label, count, ref_count);
            DSD_SNPRINTF(label, sizeof(label), "voice chain %s %s: per-call WAV samples", protocols[p].tag,
                         outputs[o].tag);
            rc |= expect_eq_mem(label, wav, ref_wav, sizeof(short) * (size_t)ref_count);
            DSD_SNPRINTF(label, sizeof(label), "voice chain %s %s: chained frames", protocols[p].tag, outputs[o].tag);
            rc |= expect_eq_mem(label, chained, ref_chained, sizeof(chained));
            DSD_SNPRINTF(label, sizeof(label), "voice chain %s %s: gain level", protocols[p].tag, outputs[o].tag);
            rc |= expect_eq_int(label, fabsf(gain - ref_gain) < 1e-6f, 1);
            if (!outputs[o].floating) {
                continue;
            }
            // Both output formats stage the same quantized samples whenever this output path stages a frame.
            if (outputs[o].audio_out || outputs[o].stereo || DSD_SYNC_IS_DMR(protocols[p].protocol)) {
                DSD_SNPRINTF(label, sizeof(label), "voice chain %s %s: float staging is the short staging",
                             protocols[p].tag, outputs[o].tag);
                rc |= expect_eq_mem(label, staged, ref_staged, sizeof(staged));
            }
            if (outputs[o].audio_out && outputs[o].mute_after == 0 && !outputs[o].stereo
                && !DSD_SYNC_IS_DMR(protocols[p].protocol)) {
                int same = g_chain_emitted_count == ref_emitted_count;
                for (int i = 0; same && i < ref_emitted_count; i++) {
                    same = fabsf(g_chain_emitted[i] - ref_emitted[i]) <= 1.0f;
                }
                DSD_SNPRINTF(label, sizeof(label), "voice chain %s %s: float playback is the short playback",
                             protocols[p].tag, outputs[o].tag);
                rc |= expect_eq_int(label, same, 1);
            }
        }
        int count = 0;
        float gain = 0.0f;
        rc |= run_chain_case(&protocols[p], &unfiltered, wav, &count, chained, staged, &gain);
        DSD_SNPRINTF(label, sizeof(label), "voice chain %s: the high-pass shapes the recording", protocols[p].tag);
        rc |= expect_eq_int(label, count == ref_count && memcmp(wav, ref_wav, sizeof(short) * (size_t)count) != 0, 1);
    }
    return rc;
}

/* ---------------------------------------------------------------------------------------------------------------
 * What the vocoder tells the voice chain about each frame (dsd_voice_frame_info): the media its real decode made,
 * whether the frame's encryption class lets it be heard as speech (never a user mute rule), and receive admission.
 * ------------------------------------------------------------------------------------------------------------- */

#define FRAME_INFO_SEEN_MAX 4

typedef struct {
    int slot;
    int has_info;
    dsd_voice_frame_info info;
} frame_info_seen;

static frame_info_seen g_frame_info_seen[FRAME_INFO_SEEN_MAX];
static int g_frame_info_count;

static void
frame_info_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    (void)ctx;
    (void)frame;
    if (g_frame_info_count < FRAME_INFO_SEEN_MAX) {
        frame_info_seen* seen = &g_frame_info_seen[g_frame_info_count];
        seen->slot = slot;
        seen->has_info = info != NULL;
        if (info) {
            seen->info = *info;
        }
    }
    g_frame_info_count++;
}

/* The one chain run of the last frame was on @p slot and told exactly this. */
static int
expect_frame_info(const char* tag, int slot, int media, int decodable, int admitted) {
    const frame_info_seen* seen = &g_frame_info_seen[0];
    if (g_frame_info_count != 1 || !seen->has_info || seen->slot != slot || seen->info.media != media
        || seen->info.decodable != decodable || seen->info.admitted != admitted || seen->info.talkspurt != 0U) {
        DSD_FPRINTF(stderr,
                    "%s: %d chain runs, slot %d info %d media %u decodable %u admitted %u talkspurt %u; want slot %d "
                    "media %d decodable %d admitted %d\n",
                    tag, g_frame_info_count, seen->slot, seen->has_info, (unsigned)seen->info.media,
                    (unsigned)seen->info.decodable, (unsigned)seen->info.admitted, (unsigned)seen->info.talkspurt, slot,
                    media, decodable, admitted);
        return 1;
    }
    return 0;
}

static dsd_opts g_fi_opts;
static dsd_state g_fi_state;
static mbe_parms g_fi_cur, g_fi_prev, g_fi_prev_enhanced, g_fi_cur2, g_fi_prev2, g_fi_prev_enhanced2;

/* A fresh session decoding @p synctype voice on @p slot, its frames played through a unity chain. */
static void
frame_info_session(int synctype, int slot) {
    dsd_state_ext_free_all(&g_fi_state);
    DSD_MEMSET(&g_fi_opts, 0, sizeof(g_fi_opts));
    pass_through_voice_chain(&g_fi_opts);
    g_fi_opts.dmr_stereo = 1;
    g_fi_opts.slot1_on = 1;
    g_fi_opts.slot2_on = 1;
    init_mbe_state(&g_fi_state, &g_fi_cur, &g_fi_prev, &g_fi_prev_enhanced, &g_fi_cur2, &g_fi_prev2,
                   &g_fi_prev_enhanced2);
    g_fi_state.synctype = synctype;
    g_fi_state.lastsynctype = synctype;
    g_fi_state.currentslot = slot;
}

static void
frame_info_ambe(dsd_voice_protocol protocol, char ambe_fr[4][24]) {
    g_frame_info_count = 0;
    processMbeFrame(&g_fi_opts, &g_fi_state, protocol, NULL, ambe_fr, NULL);
}

static void
frame_info_imbe(dsd_voice_protocol protocol, char imbe_fr[8][23]) {
    g_frame_info_count = 0;
    processMbeFrame(&g_fi_opts, &g_fi_state, protocol, imbe_fr, NULL, NULL);
}

/* AMBE 3600x2450 parameters: a voiced frame of pitch index @p b0 (0..119), AMBE silence (124), an erasure (120), and
   a tone frame (tone ID 18), each sent with no bit errors. */
static void
ambe2450_frame_with_b0(int b0, char ambe_fr[4][24]) {
    char ambe_d[49] = {0};
    set_ambe2450_b0(ambe_d, b0);
    ambe_d[8] = 1; /* some gain, so the voiced frame is not the quietest one */
    ambe_d[10] = 1;
    DSD_MEMSET(ambe_fr, 0, 4 * 24 * sizeof(char));
    (void)mbe_encodeAmbe3600x2450Frame(ambe_d, ambe_fr);
}

static void
ambe2450_tone_frame(char ambe_fr[4][24]) {
    char ambe_d[49] = {0};
    for (int i = 0; i < 6; i++) {
        ambe_d[i] = 1; /* the tone identifier (TIA-102.BABA-1 7) */
    }
    for (int i = 0; i < 8; i++) {
        ambe_d[12 + i] = (char)((18 >> (7 - i)) & 1); /* tone ID 18 in U1[0..7] */
    }
    DSD_MEMSET(ambe_fr, 0, 4 * 24 * sizeof(char));
    (void)mbe_encodeAmbe3600x2450Frame(ambe_d, ambe_fr);
}

/* @p marker is in the vocoder's own record of the frame's synthesis (mbe_formatProcessResult()). */
static int
expect_err_str_marker(const char* tag, const char* err_str, char marker, int want) {
    return expect_eq_int(tag, strchr(err_str, marker) != NULL, want);
}

/* DMR, both slots: each media class from a real decode, the slot that ran the chain, and a frame that fails to decode
   (an input bit that is neither 0 nor 1) tells NONE. */
static int
test_frame_info_dmr_media_from_the_decode(void) {
    int rc = 0;
    char ambe_fr[4][24];
    dsd_voice_chain_set_observer_for_test(frame_info_observe, NULL);
    for (int slot = 0; slot <= 1; slot++) {
        const char* err_str = slot ? g_fi_state.err_strR : g_fi_state.err_str;
        char tag[96];
        frame_info_session(DSD_SYNC_DMR_BS_VOICE_POS, slot);
        ambe2450_frame_with_b0(40, ambe_fr);
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        DSD_SNPRINTF(tag, sizeof tag, "frame info dmr slot %d speech", slot);
        rc |= expect_frame_info(tag, slot, DSD_VOICE_MEDIA_SPEECH, 1, 1);

        ambe2450_tone_frame(ambe_fr);
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        DSD_SNPRINTF(tag, sizeof tag, "frame info dmr slot %d tone", slot);
        rc |= expect_err_str_marker(tag, err_str, 'T', 1);
        rc |= expect_frame_info(tag, slot, DSD_VOICE_MEDIA_TONE, 1, 1);

        ambe2450_frame_with_b0(124, ambe_fr);
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        DSD_SNPRINTF(tag, sizeof tag, "frame info dmr slot %d silence", slot);
        rc |= expect_frame_info(tag, slot, DSD_VOICE_MEDIA_CONCEALED, 1, 1);

        ambe2450_frame_with_b0(120, ambe_fr);
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        DSD_SNPRINTF(tag, sizeof tag, "frame info dmr slot %d erasure", slot);
        rc |= expect_err_str_marker(tag, err_str, 'E', 1);
        rc |= expect_frame_info(tag, slot, DSD_VOICE_MEDIA_CONCEALED, 1, 1);

        /* Four errors in C0 are past its Golay code: the frame repeats the last one, and a run of them mutes. */
        frame_info_session(DSD_SYNC_DMR_BS_VOICE_POS, slot);
        ambe2450_frame_with_b0(40, ambe_fr);
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        for (size_t bit = 0; bit < 4U; bit++) {
            ambe_fr[0][bit * 5U] ^= 1;
        }
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        DSD_SNPRINTF(tag, sizeof tag, "frame info dmr slot %d repeat", slot);
        rc |= expect_err_str_marker(tag, err_str, 'R', 1);
        rc |= expect_frame_info(tag, slot, DSD_VOICE_MEDIA_CONCEALED, 1, 1);
        int muted = 0;
        for (int frame = 0; frame < 8 && !muted; frame++) {
            frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
            muted = strchr(err_str, 'M') != NULL;
        }
        DSD_SNPRINTF(tag, sizeof tag, "frame info dmr slot %d mute", slot);
        rc |= expect_eq_int(tag, muted, 1);
        rc |= expect_frame_info(tag, slot, DSD_VOICE_MEDIA_CONCEALED, 1, 1);

        ambe2450_frame_with_b0(40, ambe_fr);
        ambe_fr[0][0] = 2;
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        DSD_SNPRINTF(tag, sizeof tag, "frame info dmr slot %d decode failure", slot);
        rc |= expect_frame_info(tag, slot, DSD_VOICE_MEDIA_NONE, 1, 1);
    }
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&g_fi_state);
    return rc;
}

/* DMR decodability is the frame's encryption class: an RC4 frame with no key is not decodable whether or not the user
   unmutes encrypted audio, and a clear one is, whether or not reverse mute (-q) silences it. Receive admission is the
   receive policy's, per slot. */
static int
test_frame_info_dmr_decodable_and_admitted(void) {
    int rc = 0;
    char ambe_fr[4][24];
    dsd_voice_chain_set_observer_for_test(frame_info_observe, NULL);
    ambe2450_frame_with_b0(40, ambe_fr);
    for (int mute_enc = 0; mute_enc <= 1; mute_enc++) {
        frame_info_session(DSD_SYNC_DMR_BS_VOICE_POS, 0);
        g_fi_opts.dmr_mute_encL = mute_enc;
        g_fi_state.dmr_so = 0x40;
        g_fi_state.payload_algid = 0x21;
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        rc |= expect_frame_info(mute_enc ? "frame info dmr undecryptable, muted"
                                         : "frame info dmr undecryptable, unmuted",
                                0, DSD_VOICE_MEDIA_SPEECH, 0, 1);
        /* The verdict took the same class: muted only by the user's encrypted-audio mute. */
        rc |= expect_eq_int("frame info dmr undecryptable verdict", g_fi_state.mbe_slot_muted[0], mute_enc);
    }
    frame_info_session(DSD_SYNC_DMR_BS_VOICE_POS, 0);
    g_fi_opts.reverse_mute = 1;
    frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
    rc |= expect_frame_info("frame info dmr clear under reverse mute", 0, DSD_VOICE_MEDIA_SPEECH, 1, 1);
    rc |= expect_eq_int("frame info dmr clear under reverse mute is muted", g_fi_state.mbe_slot_muted[0], 1);

    /* The receive policy refuses over-the-air slot 1: lane 0's frames are not admitted, lane 1's are. */
    for (int slot = 0; slot <= 1; slot++) {
        frame_info_session(DSD_SYNC_DMR_BS_VOICE_POS, slot);
        g_fi_opts.receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
        g_fi_opts.receive.filters[DSD_RECEIVE_SLOT].block.bits[0] = UINT64_C(1) << 1;
        frame_info_ambe(DSD_VOICE_PROTOCOL_DMR, ambe_fr);
        rc |= expect_frame_info(slot ? "frame info dmr slot 2 admitted" : "frame info dmr slot 1 refused", slot,
                                DSD_VOICE_MEDIA_SPEECH, 1, slot);
        /* The verdict took the same admission. */
        rc |= expect_eq_int(slot ? "frame info dmr slot 2 admitted verdict" : "frame info dmr slot 1 refused verdict",
                            g_fi_state.mbe_slot_muted[slot], !slot);
    }
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&g_fi_state);
    return rc;
}

/* P25 Phase 1: a decoded frame is speech, a teardown tail erasure and a frame that fails to decode are no media.
   Decodability is the crypto-only rule: an encrypted call with no key is not decodable even where the user's override
   lets it play, and YSF full rate borrowing the decoder is never judged by P25's crypto state. */
static int
test_frame_info_p25p1(void) {
    int rc = 0;
    char imbe_fr[8][23];
    dsd_voice_chain_set_observer_for_test(frame_info_observe, NULL);

    frame_info_session(DSD_SYNC_P25P1_POS, 0);
    g_fi_state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    load_imbe7200_rows(k_p25p1_corrected_speech_rows, imbe_fr);
    frame_info_imbe(DSD_VOICE_PROTOCOL_P25P1, imbe_fr);
    rc |= expect_frame_info("frame info p25p1 speech", 0, DSD_VOICE_MEDIA_SPEECH, 1, 1);

    load_imbe7200_rows(k_p25p1_tail_erasure_rows, imbe_fr);
    frame_info_imbe(DSD_VOICE_PROTOCOL_P25P1, imbe_fr);
    rc |= expect_eq_int("frame info p25p1 tail erasure suppressed", (int)g_fi_state.p25_p1_suppressed_tail_frames, 1);
    rc |= expect_frame_info("frame info p25p1 tail erasure", 0, DSD_VOICE_MEDIA_NONE, 1, 1);

    load_imbe7200_rows(k_p25p1_corrected_speech_rows, imbe_fr);
    imbe_fr[0][0] = 2;
    frame_info_imbe(DSD_VOICE_PROTOCOL_P25P1, imbe_fr);
    rc |= expect_frame_info("frame info p25p1 decode failure", 0, DSD_VOICE_MEDIA_NONE, 1, 1);

    load_imbe7200_rows(k_p25p1_corrected_speech_rows, imbe_fr);
    frame_info_session(DSD_SYNC_P25P1_POS, 0);
    g_fi_state.p25_crypto_state[0] = DSD_P25_CRYPTO_ENCRYPTED_PENDING;
    g_fi_opts.trunk_tune_enc_calls = 1;
    g_fi_opts.unmute_encrypted_p25 = 1;
    frame_info_imbe(DSD_VOICE_PROTOCOL_P25P1, imbe_fr);
    rc |= expect_frame_info("frame info p25p1 encrypted, unmuted", 0, DSD_VOICE_MEDIA_SPEECH, 0, 1);
    rc |= expect_eq_int("frame info p25p1 encrypted, unmuted, plays", g_fi_state.mbe_slot_muted[0], 0);

    frame_info_imbe(DSD_VOICE_PROTOCOL_YSF, imbe_fr);
    rc |= expect_frame_info("frame info ysf full rate on the p25 decoder", 0, DSD_VOICE_MEDIA_SPEECH, 1, 1);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&g_fi_state);
    return rc;
}

/* P25 Phase 2 decodability is the slot's crypto rule alone: a talkgroup verdict that mutes the slot
   (p25_p2_audio_allowed) leaves a clear frame decodable, an encrypted one with no key is not. */
static int
test_frame_info_p25p2_is_crypto_only(void) {
    int rc = 0;
    char ambe_fr[4][24];
    dsd_voice_chain_set_observer_for_test(frame_info_observe, NULL);
    ambe2450_frame_with_b0(40, ambe_fr);
    for (int encrypted = 0; encrypted <= 1; encrypted++) {
        frame_info_session(DSD_SYNC_P25P2_POS, 1);
        g_fi_state.p25_crypto_state[1] = encrypted ? DSD_P25_CRYPTO_ENCRYPTED_PENDING : DSD_P25_CRYPTO_CLEAR;
        g_fi_state.p25_p2_audio_allowed[1] = 0;
        frame_info_ambe(DSD_VOICE_PROTOCOL_P25P2, ambe_fr);
        rc |= expect_frame_info(encrypted ? "frame info p25p2 encrypted" : "frame info p25p2 clear, talkgroup muted", 1,
                                DSD_VOICE_MEDIA_SPEECH, !encrypted, 1);
        rc |= expect_eq_int("frame info p25p2 slot muted", g_fi_state.mbe_slot_muted[1], 1);
    }
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&g_fi_state);
    return rc;
}

/* NXDN by its cipher class; X2-TDMA frames are decodable and run the chain of the timeslot they were received on;
   D-STAR's and ProVoice's frames are decodable. */
static int
test_frame_info_fdma_owners(void) {
    int rc = 0;
    char ambe_fr[4][24];
    dsd_voice_chain_set_observer_for_test(frame_info_observe, NULL);
    ambe2450_frame_with_b0(40, ambe_fr);
    for (int cipher = 0; cipher <= 1; cipher++) {
        frame_info_session(DSD_SYNC_NXDN_POS, 0);
        g_fi_state.nxdn_cipher_type = cipher;
        frame_info_ambe(DSD_VOICE_PROTOCOL_NXDN, ambe_fr);
        rc |= expect_frame_info(cipher ? "frame info nxdn scrambled, no key" : "frame info nxdn clear", 0,
                                DSD_VOICE_MEDIA_SPEECH, !cipher, 1);
    }
    /* A RAN filter that blocks every RAN refuses the traffic: the frame is not admitted, and the verdict, which takes
       the same admission, mutes it. */
    frame_info_session(DSD_SYNC_NXDN_POS, 0);
    g_fi_opts.receive.filters[DSD_RECEIVE_RAN].enabled = 1;
    DSD_MEMSET(&g_fi_opts.receive.filters[DSD_RECEIVE_RAN].block, 0xFF,
               sizeof(g_fi_opts.receive.filters[DSD_RECEIVE_RAN].block));
    frame_info_ambe(DSD_VOICE_PROTOCOL_NXDN, ambe_fr);
    rc |= expect_frame_info("frame info nxdn refused", 0, DSD_VOICE_MEDIA_SPEECH, 1, 0);
    rc |= expect_eq_int("frame info nxdn refused verdict", g_fi_state.mbe_slot_muted[0], 1);

    /* dPMR shares NXDN's cipher class: a scrambled half on NXDN's decoder is not decodable with no key (it plays with
       the encrypted-audio mute off) and is with one; a clear half on the slot path is decodable. Descrambling the clear
       test frame makes whatever it makes: its media is what the vocoder's own status says. */
    for (int keyed = 0; keyed <= 1; keyed++) {
        frame_info_session(DSD_SYNC_NXDN_POS, 0);
        g_fi_state.nxdn_cipher_type = 0x01;
        g_fi_state.R = keyed ? 0x12345ULL : 0ULL;
        frame_info_ambe(DSD_VOICE_PROTOCOL_DPMR, ambe_fr);
        const char* status = g_fi_state.err_str;
        const int concealed = strchr(status, 'E') || strchr(status, 'R') || strchr(status, 'M');
        rc |= expect_frame_info(keyed ? "frame info dpmr scrambled, keyed" : "frame info dpmr scrambled, no key", 0,
                                concealed ? DSD_VOICE_MEDIA_CONCEALED : DSD_VOICE_MEDIA_SPEECH, keyed, 1);
        rc |= expect_eq_int("frame info dpmr scrambled verdict", g_fi_state.mbe_slot_muted[0], 0);
    }
    frame_info_session(DSD_SYNC_DPMR_FS2_POS, 0);
    frame_info_ambe(DSD_VOICE_PROTOCOL_DPMR, ambe_fr);
    rc |= expect_frame_info("frame info dpmr clear", 0, DSD_VOICE_MEDIA_SPEECH, 1, 1);
    for (int slot = 0; slot <= 1; slot++) {
        frame_info_session(DSD_SYNC_X2TDMA_VOICE_POS, slot);
        frame_info_ambe(DSD_VOICE_PROTOCOL_X2TDMA, ambe_fr);
        rc |= expect_frame_info(slot ? "frame info x2 timeslot 2" : "frame info x2 timeslot 1", slot,
                                DSD_VOICE_MEDIA_SPEECH, 1, 1);
        rc |= expect_eq_int("frame info x2 clear verdict", g_fi_state.mbe_slot_muted[slot], 0);
        /* The timeslot's own encryption, as processX2TDMAvoice() set it: encrypted is undecryptable whatever the
           encrypted-audio mute; unknown (a transmission's opening frames) is never decodable and is heard only with
           that mute off. The other timeslot's value is not read. */
        for (int mute_enc = 0; mute_enc <= 1; mute_enc++) {
            static const uint8_t kinds[2] = {DSD_X2TDMA_CRYPTO_ENCRYPTED, DSD_X2TDMA_CRYPTO_UNKNOWN};
            for (int k = 0; k < 2; k++) {
                frame_info_session(DSD_SYNC_X2TDMA_VOICE_POS, slot);
                g_fi_opts.dmr_mute_encL = mute_enc;
                g_fi_opts.dmr_mute_encR = mute_enc;
                g_fi_state.x2tdma_slot_crypto[slot] = kinds[k];
                /* A previous frame's samples, which a muted frame must not leave for the mixers. */
                for (size_t i = 0; i < sizeof(g_fi_state.s_l) / sizeof(g_fi_state.s_l[0]); i++) {
                    g_fi_state.s_l[i] = 1234;
                }
                frame_info_ambe(DSD_VOICE_PROTOCOL_X2TDMA, ambe_fr);
                rc |= expect_frame_info(k ? "frame info x2 unknown" : "frame info x2 encrypted", slot,
                                        DSD_VOICE_MEDIA_SPEECH, 0, 1);
                /* Reverse mute is off: an unknown frame plays where encrypted audio would. */
                const int muted = mute_enc;
                rc |= expect_eq_int(k ? "frame info x2 unknown verdict" : "frame info x2 encrypted verdict",
                                    g_fi_state.mbe_slot_muted[slot], muted);
                int staged_nonzero = 0;
                for (size_t i = 0; i < sizeof(g_fi_state.s_l) / sizeof(g_fi_state.s_l[0]); i++) {
                    staged_nonzero |= g_fi_state.s_l[i] != 0;
                }
                rc |= expect_eq_int("frame info x2 staged for the mono mixer", g_fi_state.audio_out_idx != 0, !muted);
                rc |= expect_eq_int("frame info x2 staged samples", staged_nonzero, !muted);
            }
        }
    }

    char dstar_d[49] = {0};
    char dstar_fr[4][24] = {{0}};
    dstar_d[2] = 1; /* a voiced pitch */
    dstar_d[9] = 1;
    (void)mbe_encodeAmbe3600x2400Frame(dstar_d, dstar_fr);
    frame_info_session(DSD_SYNC_DSTAR_VOICE_POS, 0);
    frame_info_ambe(DSD_VOICE_PROTOCOL_DSTAR, dstar_fr);
    rc |= expect_frame_info("frame info dstar speech", 0, DSD_VOICE_MEDIA_SPEECH, 1, 1);

    char imbe7100_fr[7][24] = {{0}};
    imbe7100_fr[0][3] = 1;
    imbe7100_fr[2][11] = 1;
    imbe7100_fr[6][19] = 1;
    frame_info_session(DSD_SYNC_PROVOICE_POS, 0);
    g_frame_info_count = 0;
    processMbeFrame(&g_fi_opts, &g_fi_state, DSD_VOICE_PROTOCOL_PROVOICE, NULL, NULL, imbe7100_fr);
    rc |= expect_frame_info("frame info provoice speech", 0, DSD_VOICE_MEDIA_SPEECH, 1, 1);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&g_fi_state);
    return rc;
}

int
main(void) {
    int rc = 0;

    rc |= test_null_result_is_safe();
    rc |= test_imbe_unchanged_preserves_c0_c4_context();
    rc |= test_imbe_changed_strips_c0_c4_context();
    rc |= test_transformed_frame_keeps_c0_repeat_rule();
    rc |= test_play_amb_record_repeats_as_live();
    rc |= test_play_dmb_records_as_soft_input();
    rc |= test_keyring_tracks_aes_segment_metadata();
    rc |= test_process_mbe_frame_p25p1_suppresses_tail_erasure_hard();
    rc |= test_process_mbe_frame_p25p1_suppresses_tail_erasure_soft();
    rc |= test_process_mbe_frame_p25p1_tail_erasure_requires_exact_clear_state();
    rc |= test_process_mbe_frame_ysf_full_rate_is_no_p25_tail();
    rc |= test_process_mbe_frame_p25p1_normalized_metrics_and_nonmatches();
    rc |= test_process_mbe_frame_soft_p25p1_copies_soft_imbe_audio();
    rc |= test_process_mbe_frame_soft_nxdn_copies_soft_ambe_audio();
    rc |= test_process_mbe_frame_p25p1_rc4_transforms_imbe_payload();
    rc |= test_process_mbe_frame_p25p1_multicrypt_transforms_imbe_payload();
    rc |= test_process_mbe_frame_nxdn_cipher1_transforms_ambe_payload();
    rc |= test_process_mbe_frame_nxdn_cipher2_initializes_and_advances_keystream();
    rc |= test_process_mbe_frame_nxdn_cipher2_mutes_stale_bit_counter();
    rc |= test_process_mbe_frame_nxdn_cipher3_uses_aes_voice_offset();
    rc |= test_process_mbe_frame_hard_dstar_stages_audio();
    rc |= test_process_mbe_frame_dstar_header_voice_decodes_as_ambe2400();
    rc |= test_process_mbe_frame_dstar_checked_media_follows_the_decode();
    rc |= test_process_mbe_frame_p25_undecryptable_speech_earns_no_checked_media();
    rc |= test_process_mbe_frame_dmr_undecryptable_speech_earns_no_checked_media();
    rc |= test_process_mbe_frame_x2_dstar_wav_honors_talkgroup_policy();
    rc |= test_process_mbe_frame_mbe_capture_honors_record_policy();
    rc |= test_process_mbe_frame_p25p1_capture_honors_reverse_mute();
    rc |= test_process_mbe_frame_capture_follows_each_frames_verdict();
    rc |= test_process_mbe_frame_verdict_by_owning_protocol();
    rc |= test_process_mbe_frame_capture_files_follow_the_frame();
    rc |= test_process_mbe_frame_hard_dmr_left_stages_audio();
    rc |= test_process_mbe_frame_dmr_anonymous_voice_is_fresh();
    rc |= test_process_mbe_frame_trunked_mono_bs_fallback_gates_to_granted_slot();
    rc |= test_process_mbe_frame_p25p2_mono_path_records_slot2_wav();
    rc |= test_process_mbe_frame_p25p2_short_staging_provenance();
    rc |= test_process_mbe_frame_dmr_rc4_transforms_left_and_right_slots();
    rc |= test_process_mbe_frame_dmr_rc4_gate_follows_the_frames_verdict();
    rc |= test_process_mbe_frame_mixed_clear_and_bp();
    rc |= test_process_mbe_frame_dmr_reverse_mute_preserves_p25_override();
    rc |= test_process_mbe_frame_dmr_missing_alg_key_unmutes_slots();
    rc |= test_process_mbe_frame_dmr_post_decode_gates_override_enc_flags();
    dsd_audio_activity_arm();
    rc |= test_dmr_stereo_mixes_follow_vocoder_slot_verdict();
    rc |= test_dmr_decrypted_call_leaves_mute_options();
    rc |= test_dmr_bp_autoload_imported_zero_key();
    rc |= test_dmr_reverse_mute_with_mute_option_off();
    rc |= test_dmr_mixes_keep_slot_switches_and_preference();
    rc |= test_dmr_mixes_stamp_vocoder_media();
    rc |= test_dmr_muted_slot_stages_silence_not_its_last_frame();
    rc |= test_dmr_ss3_stamps_the_slot_each_channel_carries();
    rc |= test_dmr_ss3_mono_plays_the_vocoder_level();
    rc |= test_dmr_stereo_mixes_play_a_vertex_keystream_call();
    rc |= test_dmr_mono_disabled_slot_stages_silence();
    rc |= test_dmr_straight_keystream_burst_stays_audible_under_reverse_mute();
    rc |= test_process_mbe_frame_dmr_aes_stream_advances_slot_state();
    rc |= test_process_mbe_frame_activation_gate_and_wide_kid();
    rc |= test_process_mbe_frame_checking_call_keeps_mapped_key();
    rc |= test_process_mbe_frame_checking_autoload_keys_only_from_the_open_dmr_call();
    rc |= test_process_mbe_frame_autoload_keys_each_call_from_its_own_talkgroup();
    rc |= test_process_mbe_frame_identityless_frame_keys_from_its_own_slot();
    rc |= test_lc_line_shows_the_calls_own_key();
    rc |= test_process_mbe_frame_hard_p25p2_right_stages_audio();
    rc |= test_play_mbe_files_processes_imbe_ambe_and_dstar_records();
    rc |= test_play_mbe_files_does_not_carry_call_identity_across_files();
    rc |= test_play_mbe_files_records_the_static_wav_in_either_format();
    rc |= test_process_mbe_frame_float_output_runs_the_gain_stage();
    rc |= test_process_mbe_frame_p25p1_updates_error_history();
    rc |= test_process_mbe_frame_provoice_updates_debug_errors_without_p25_history();
    rc |= test_process_mbe_frame_hard_provoice_stages_audio();
    rc |= test_process_mbe_frame_soft_provoice_matches_hard();
    rc |= test_process_mbe_frame_soft_provoice_erasures_recover_hard_miscorrection();
    rc |= test_process_mbe_frame_provoice_matches_library_frame_api();
    rc |= test_process_mbe_frame_soft_dstar_matches_hard();
    rc |= test_process_mbe_frame_soft_dstar_erasures_recover_hard_miscorrection();
    rc |= test_process_mbe_frame_dstar_matches_library_frame_api();
    rc |= test_process_mbe_frame_ambe2_routes_slot2_error_state();
    rc |= test_process_mbe_frame_dstar_ignores_stale_stereo_slot_state();
    rc |= test_process_mbe_frame_media_protocol_lifecycle();
    rc |= test_process_mbe_frame_x2_slot2_uses_right_error_state_and_stages_audio();
    rc |= test_x2_sequence_records_and_switches_each_timeslot();
    rc |= test_mono_mixer_plays_only_the_frame_the_vocoder_staged();
    rc |= test_voice_chain_per_call_wav_is_format_independent();
    rc |= test_frame_info_dmr_media_from_the_decode();
    rc |= test_frame_info_dmr_decodable_and_admitted();
    rc |= test_frame_info_p25p1();
    rc |= test_frame_info_p25p2_is_crypto_only();
    rc |= test_frame_info_fdma_owners();

    if (rc == 0) {
        printf("CORE_MBE_TRANSFORM_CONTEXT: OK\n");
    }
    return rc;
}

// NOLINTEND(bugprone-implicit-widening-of-multiplication-result,bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-core.CallAndMessage,clang-analyzer-core.uninitialized.Assign)
