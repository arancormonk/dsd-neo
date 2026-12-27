// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-implicit-widening-of-multiplication-result)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/protocol/dmr/dmr_utils_api.h>

#include <assert.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/call_channel.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/fec/bptc.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/edacs/edacs_afs.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dmr_vcrypt.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

int
getAfsStringFromBits(int a_bits, int f_bits, int s_bits, char* buffer, int a, int f, int s) {
    (void)a_bits;
    (void)f_bits;
    (void)s_bits;
    return DSD_SNPRINTF(buffer, 16, "%02d-%03d", a, (f * 8) + s);
}

void
LFSRN(const char* BufferIn, char* BufferOut, dsd_state* state) {
    (void)state;
    if (BufferIn != NULL && BufferOut != NULL) {
        DSD_MEMCPY(BufferOut, BufferIn, 49);
    }
}

static void
write_bits_u64(uint8_t* bits, size_t start, uint64_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        const size_t shift = (nbits - 1U) - i;
        bits[start + i] = (uint8_t)((value >> shift) & 1U);
    }
}

static void
seed_voice_call(dsd_state* state, uint8_t slot, dsd_call_kind kind, uint64_t target, uint64_t source) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = slot,
        .kind = kind,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
    };
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
}

static void
assert_call(const dsd_state* state, uint8_t slot, dsd_call_phase phase, dsd_call_kind kind, uint64_t target,
            uint64_t source) {
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, slot, &call) > 0);
    assert(call.phase == phase);
    assert(call.kind == kind);
    assert(call.ota_target_id == target);
    assert(call.policy_target_id == target);
    assert(call.ota_source_id == source);
}

static void
assert_no_active_call(const dsd_state* state, uint8_t slot) {
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);
}

static void
bytes_to_bits(uint8_t* bits, const uint8_t* bytes, size_t nbytes) {
    for (size_t i = 0; i < nbytes; i++) {
        write_bits_u64(bits, i * 8U, bytes[i], 8U);
    }
}

static void
build_tact(uint8_t out[7], uint8_t lcss) {
    static const uint8_t codewords[4][7] = {
        {0, 0, 0, 0, 0, 0, 0},
        {0, 0, 0, 1, 0, 1, 1},
        {0, 0, 1, 0, 1, 1, 0},
        {0, 0, 1, 1, 1, 0, 1},
    };
    assert(lcss < 4U);
    DSD_MEMCPY(out, codewords[lcss], 7U);
}

static void
build_cach_fragment(uint8_t cach_bits[25], uint8_t lcss, const uint8_t slc[17]) {
    DSD_MEMSET(cach_bits, 0, 25U);
    build_tact(cach_bits, lcss);
    for (int i = 0; i < 17; i++) {
        cach_bits[i + 7] = slc[i] & 1U;
    }
}

static void
build_slc17(uint8_t slc[17], uint8_t slco, uint8_t ts1_act, uint8_t ts2_act) {
    DSD_MEMSET(slc, 0, 17U);
    write_bits_u64(slc, 0U, slco, 4U);
    write_bits_u64(slc, 4U, ts1_act, 4U);
    write_bits_u64(slc, 8U, ts2_act, 4U);
    slc[12] = slc[0] ^ slc[1] ^ slc[2] ^ slc[3] ^ slc[6] ^ slc[7] ^ slc[9];
    slc[13] = slc[0] ^ slc[1] ^ slc[2] ^ slc[3] ^ slc[4] ^ slc[7] ^ slc[8] ^ slc[10];
    slc[14] = slc[1] ^ slc[2] ^ slc[3] ^ slc[4] ^ slc[5] ^ slc[8] ^ slc[9] ^ slc[11];
    slc[15] = slc[0] ^ slc[1] ^ slc[4] ^ slc[5] ^ slc[7] ^ slc[10];
    slc[16] = slc[0] ^ slc[1] ^ slc[2] ^ slc[5] ^ slc[6] ^ slc[8] ^ slc[11];
}

static void
build_hamming17123_payload(uint8_t out[17], const uint8_t payload[12]) {
    DSD_MEMSET(out, 0, 17U);
    for (int i = 0; i < 12; i++) {
        out[i] = payload[i] & 1U;
    }
    out[12] = out[0] ^ out[1] ^ out[2] ^ out[3] ^ out[6] ^ out[7] ^ out[9];
    out[13] = out[0] ^ out[1] ^ out[2] ^ out[3] ^ out[4] ^ out[7] ^ out[8] ^ out[10];
    out[14] = out[1] ^ out[2] ^ out[3] ^ out[4] ^ out[5] ^ out[8] ^ out[9] ^ out[11];
    out[15] = out[0] ^ out[1] ^ out[4] ^ out[5] ^ out[7] ^ out[10];
    out[16] = out[0] ^ out[1] ^ out[2] ^ out[5] ^ out[6] ^ out[8] ^ out[11];
}

static void
make_slco_crc_residue_zero(uint8_t slco_bits[36]) {
    for (uint32_t nonce = 0; nonce <= 0xFFU; nonce++) {
        write_bits_u64(slco_bits, 28U, nonce, 8U);
        if (crc8(slco_bits, 36U) == 0U) {
            return;
        }
    }
    assert(!"unable to derive zero-residue SLC payload");
}

static void
build_completed_slco_cach(uint8_t cach[4][25], uint8_t slco_bits[36]) {
    uint8_t expanded[68];
    uint8_t raw[68];

    make_slco_crc_residue_zero(slco_bits);
    DSD_MEMSET(expanded, 0, sizeof(expanded));
    DSD_MEMSET(raw, 0, sizeof(raw));
    for (int word = 0; word < 3; word++) {
        build_hamming17123_payload(&expanded[word * 17], &slco_bits[word * 12]);
    }

    for (int i = 0; i < 67; i++) {
        raw[(i * 4) % 67] = expanded[i];
    }
    raw[67] = expanded[67];

    build_cach_fragment(cach[0], 1U, &raw[0]);
    build_cach_fragment(cach[1], 3U, &raw[17]);
    build_cach_fragment(cach[2], 3U, &raw[34]);
    build_cach_fragment(cach[3], 2U, &raw[51]);
}

static void
build_completed_slco_cach_without_crc_fixup(uint8_t cach[4][25], const uint8_t slco_bits[36]) {
    uint8_t expanded[68];
    uint8_t raw[68];

    DSD_MEMSET(expanded, 0, sizeof(expanded));
    DSD_MEMSET(raw, 0, sizeof(raw));
    for (int word = 0; word < 3; word++) {
        build_hamming17123_payload(&expanded[word * 17], &slco_bits[word * 12]);
    }

    for (int i = 0; i < 67; i++) {
        raw[(i * 4) % 67] = expanded[i];
    }
    raw[67] = expanded[67];

    build_cach_fragment(cach[0], 1U, &raw[0]);
    build_cach_fragment(cach[1], 3U, &raw[17]);
    build_cach_fragment(cach[2], 3U, &raw[34]);
    build_cach_fragment(cach[3], 2U, &raw[51]);
}

/* One burst's CACH, a burst (144 symbols) after the last one's, as the burst readers hand it to dmr_cach(). */
static uint8_t
cach_burst(dsd_opts* opts, dsd_state* state, uint8_t cach[25]) {
    state->symbol_clock += 144U;
    return dmr_cach(opts, state, cach);
}

/* The same for a voice burst's CACH (dmr_cach_voice()), whose short LC follows the burst's -Z frame lines. */
static uint8_t
cach_voice_burst(dsd_opts* opts, dsd_state* state, uint8_t cach[25]) {
    state->symbol_clock += 144U;
    return dmr_cach_voice(opts, state, cach);
}

static void
run_completed_slco(dsd_opts* opts, dsd_state* state, uint8_t slco_bits[36]) {
    uint8_t cach[4][25];

    build_completed_slco_cach(cach, slco_bits);
    assert(cach_burst(opts, state, cach[0]) == 0U);
    assert(cach_burst(opts, state, cach[1]) == 0U);
    assert(cach_burst(opts, state, cach[2]) == 0U);
    assert(cach_burst(opts, state, cach[3]) == 0U);
}

static int s_scan_activity_calls = 0;
static uint32_t s_scan_activity_target = 0;
static uint32_t s_scan_activity_source = 0;
static int s_scan_activity_is_private = 0;
static int s_scan_activity_encrypted = 0;
static int s_scan_activity_data_call = 0;
static int s_tune_to_cc_calls = 0;
static long int s_tune_to_cc_freq = 0;
static int s_return_to_cc_calls = 0;

static void
capture_scan_dmr_conventional_activity(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source,
                                       int is_private, int encrypted, int data_call) {
    (void)opts;
    (void)state;
    s_scan_activity_calls++;
    s_scan_activity_target = target;
    s_scan_activity_source = source;
    s_scan_activity_is_private = is_private;
    s_scan_activity_encrypted = encrypted;
    s_scan_activity_data_call = data_call;
}

static void
clear_scan_hooks(void) {
    dsd_trunk_scan_hooks_set(NULL);
}

static dsd_trunk_tune_result
capture_tune_to_cc(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)request_id;
    (void)opts;
    (void)state;
    (void)ted_sps;
    s_tune_to_cc_calls++;
    s_tune_to_cc_freq = freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static dsd_trunk_tune_result
capture_return_to_cc_ending_calls(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)request_id;
    s_return_to_cc_calls++;
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        (void)dsd_call_state_end(state, (uint8_t)slot, 0.0);
    }
    opts->trunk_is_tuned = 0;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static void
build_regular_flco(uint8_t* bits, uint8_t flco, uint8_t fid, uint8_t so, uint32_t target, uint32_t source) {
    DSD_MEMSET(bits, 0, 80);
    write_bits_u64(bits, 2U, flco, 6U);
    write_bits_u64(bits, 8U, fid, 8U);
    write_bits_u64(bits, 16U, so, 8U);
    write_bits_u64(bits, 24U, target & 0x00FFFFFFU, 24U);
    write_bits_u64(bits, 48U, source & 0x00FFFFFFU, 24U);
}

static int
read_file_to_buffer(const char* path, char* out, size_t out_size) {
    if (path == NULL || out == NULL || out_size == 0U) {
        return -1;
    }
    out[0] = '\0';

    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    size_t nread = fread(out, 1, out_size - 1U, fp);
    if (ferror(fp)) {
        fclose(fp);
        return -1;
    }
    out[nread] = '\0';
    fclose(fp);
    return 0;
}

static int
capture_regular_flco(uint8_t type, char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return -1;
    }
    out[0] = '\0';

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dmr_flco_output") != 0) {
        return -1;
    }

    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, type);

    int rc = dsd_test_capture_stderr_end(&cap);
    if (rc != 0) {
        (void)remove(cap.path);
        dsd_state_ext_free_all(&state);
        return -1;
    }

    rc = read_file_to_buffer(cap.path, out, out_size);
    (void)remove(cap.path);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
capture_ms_direct_flco(char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return -1;
    }
    out[0] = '\0';

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.dmr_ms_mode = 1;

    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dmr_ms_direct_flco") != 0) {
        return -1;
    }

    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    int rc = dsd_test_capture_stderr_end(&cap);
    if (rc != 0) {
        (void)remove(cap.path);
        dsd_state_ext_free_all(&state);
        return -1;
    }

    rc = read_file_to_buffer(cap.path, out, out_size);
    (void)remove(cap.path);
    if (irr != 0U) {
        dsd_state_ext_free_all(&state);
        return -1;
    }
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
capture_hytera_key_output(unsigned int slot, uint8_t segment_count, int keyid, int forced, char* out, size_t out_size) {
    if (out == NULL || out_size == 0U || slot > 1U) {
        return -1;
    }
    out[0] = '\0';

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.show_keys = 1U;
    state.currentslot = slot;
    state.K1 = 0x0123456789ULL;
    state.K2 = 0xABCDEF0123456789ULL;
    state.K3 = 0x1111111111111111ULL;
    state.K4 = 0x2222222222222222ULL;
    state.hytera_key_segments = segment_count;
    state.payload_algid = 0U;
    state.payload_algidR = 0U;
    state.payload_keyid = slot == 0U ? keyid : 0;
    state.payload_keyidR = slot == 1U ? keyid : 0;
    state.M = forced;

    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dmr_hytera_key_output") != 0) {
        return -1;
    }

    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x68U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    int rc = dsd_test_capture_stderr_end(&cap);
    if (rc != 0) {
        (void)remove(cap.path);
        dsd_state_ext_free_all(&state);
        return -1;
    }

    rc = read_file_to_buffer(cap.path, out, out_size);
    (void)remove(cap.path);
    if (irr != 0U) {
        dsd_state_ext_free_all(&state);
        return -1;
    }
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
capture_hytera_basic_key_output(unsigned int slot, uint8_t segment_count, char* out, size_t out_size) {
    return capture_hytera_key_output(slot, segment_count, 0, 0, out, out_size);
}

static void
test_flco_output_uses_real_newlines(void) {
    char out[2048];
    assert(capture_regular_flco(1U, out, sizeof(out)) == 0);
    assert(strchr(out, '\n') != NULL);
    assert(strstr(out, "\\n") == NULL);
}

static void
test_ms_direct_flco_reports_internal_slot_one(void) {
    char out[2048];
    assert(capture_ms_direct_flco(out, sizeof(out)) == 0);
    assert(strstr(out, " SLOT 1 ") != NULL);
    assert(strstr(out, " SLOT ?") == NULL);
}

static void
test_single_slot_flco_forces_slot_one_context(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.dmr_mono = 1;
    state.dmr_stereo = 0;
    state.currentslot = 1;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);

    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    assert(irr == 0U);
    assert(state.currentslot == 0);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1001U, 2002U);
    assert_no_active_call(&state, 1U);
    dsd_state_ext_free_all(&state);
}

static void
test_trunked_mono_bs_fallback_preserves_slot_context(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.dmr_mono = 1;
    state.dmr_stereo = 1;
    state.currentslot = 1;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);

    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    assert(irr == 0U);
    assert(state.currentslot == 1);
    assert_no_active_call(&state, 0U);
    assert_call(&state, 1U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1001U, 2002U);
    dsd_state_ext_free_all(&state);
}

static void
test_hytera_basic_key_output_uses_segment_count(void) {
    char out[2048];

    assert(capture_hytera_basic_key_output(0U, 1U, out, sizeof(out)) == 0);
    assert(strstr(out, "0123456789") != NULL);
    assert(strstr(out, "0000000123456789") == NULL);
    assert(strstr(out, "ABCDEF0123456789") == NULL);

    assert(capture_hytera_basic_key_output(1U, 1U, out, sizeof(out)) == 0);
    assert(strstr(out, "0123456789") != NULL);
    assert(strstr(out, "0000000123456789") == NULL);
    assert(strstr(out, "ABCDEF0123456789") == NULL);

    assert(capture_hytera_basic_key_output(0U, 2U, out, sizeof(out)) == 0);
    assert(strstr(out, "0000000123456789 ABCDEF0123456789") != NULL);
    assert(strstr(out, "1111111111111111") == NULL);

    assert(capture_hytera_basic_key_output(1U, 2U, out, sizeof(out)) == 0);
    assert(strstr(out, "0000000123456789 ABCDEF0123456789") != NULL);
    assert(strstr(out, "1111111111111111") == NULL);

    assert(capture_hytera_basic_key_output(0U, 4U, out, sizeof(out)) == 0);
    assert(strstr(out, "0000000123456789 ABCDEF0123456789 1111111111111111 2222222222222222") != NULL);

    assert(capture_hytera_basic_key_output(1U, 4U, out, sizeof(out)) == 0);
    assert(strstr(out, "0000000123456789 ABCDEF0123456789 1111111111111111 2222222222222222") != NULL);

    // Three segments are another protocol's 192-bit key in the same words: the voice is not keyed with it, and no key
    // is printed for the call.
    for (unsigned int slot = 0U; slot < 2U; slot++) {
        assert(capture_hytera_basic_key_output(slot, 3U, out, sizeof(out)) == 0);
        assert(strstr(out, "Key ") == NULL && strstr(out, "0123456789") == NULL);

        // Nor for a call that signals a key ID, which the voice path keys with no such key unless it is forced.
        assert(capture_hytera_key_output(slot, 1U, 5, 0, out, sizeof(out)) == 0);
        assert(strstr(out, "Key ") == NULL && strstr(out, "0123456789") == NULL);
        assert(capture_hytera_key_output(slot, 1U, 5, 1, out, sizeof(out)) == 0);
        assert(strstr(out, "0123456789") != NULL);
    }
}

// An encrypted Hytera call with no ALG ID, on a talkgroup no key is mapped to, is decryptable with a Hytera key loaded
// and not with another protocol's 192-bit key, whose three segments fill the same words.
static void
test_hytera_call_is_not_decryptable_with_a_192_bit_key(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    for (uint8_t slot = 0; slot < 2; slot++) {
        for (uint8_t segments = 2U; segments <= 3U; segments++) {
            DSD_MEMSET(state, 0, sizeof(*state));
            state->currentslot = slot;
            state->K1 = state->H = 0x0123456789ABCDEFULL;
            state->K2 = 0x1122334455667788ULL;
            state->K3 = segments == 3U ? 0x99AABBCCDDEEFF00ULL : 0ULL;
            state->hytera_key_segments = segments;
            uint8_t bits[80];
            uint32_t irr = 0;
            build_regular_flco(bits, 0x00U, 0x68U, 0x40U, 1001U, 2002U);
            dmr_flco(opts, state, bits, 1U, &irr, 1U);
            assert(irr == 0U);
            dsd_call_snapshot call;
            assert(dsd_call_state_get(state, slot, &call) > 0);
            assert(call.crypto == (segments == 3U ? DSD_CALL_CRYPTO_ENCRYPTED_PENDING : DSD_CALL_CRYPTO_DECRYPTABLE));
            assert(call.audio_permitted == (segments == 3U ? 0U : 1U));
            dsd_state_ext_free_all(state);
        }
    }
    free(state);
    free(opts);
}

// Issue #657: a verified Kirisun LC sets its slot's late-entry mode for the call and leaves the user's setting (it
// used to write opts->dmr_le, 3 or 0, for the rest of the session).
static void
test_kirisun_flco_sets_late_entry_mode(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.dmr_le = 1;
    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x0AU, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_KIRISUN_ENC);
    assert(state.dmr_le_vendor[1] == DMR_LE_VENDOR_NONE);
    assert(opts.dmr_le == 1);
    assert(irr == 0);

    irr = 0;
    build_regular_flco(bits, 0x00U, 0x0AU, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_KIRISUN_CLEAR);
    assert(opts.dmr_le == 1);
    assert(irr == 0);

    // An LC that failed its CRC is no evidence.
    DSD_MEMSET(&state, 0, sizeof(state));
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x0AU, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 1U);
    assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_NONE);
    dsd_state_ext_free_all(&state);
}

// A Tier III talkgroup voice channel grant (CSBK opcode 49) naming logical channel `lpcn`.
static void
build_group_voice_grant_csbk(uint8_t bits[256], uint8_t bytes[48], uint16_t lpcn, uint32_t target, uint32_t source) {
    DSD_MEMSET(bits, 0, 256);
    DSD_MEMSET(bytes, 0, 48);
    bytes[0] = 49U;
    write_bits_u64(bits, 16U, lpcn & 0x0FFFU, 12U);
    write_bits_u64(bits, 32U, target & 0x00FFFFFFU, 24U);
    write_bits_u64(bits, 56U, source & 0x00FFFFFFU, 24U);
}

// Issue #575: with trunking off every decoded grant writes the global trunk_vc_freq for display while the receiver
// stays where it is. The voice LC carries no frequency, so the call it opens must not take the grant's: the history
// row would record another channel's frequency for this call.
static void
test_unfollowed_grant_frequency_stays_off_the_voice_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t cs_bits[256];
    uint8_t cs_bytes[48];
    uint8_t lc_bits[80];
    uint32_t irr = 0U;
    dsd_call_snapshot call;
    const uint16_t lpcn = 0x0010U;
    const long int grant_freq = 852012500L;

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 0;
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 1;
    state.trunk_chan_map[lpcn] = grant_freq;

    build_group_voice_grant_csbk(cs_bits, cs_bytes, lpcn, 3100U, 4100U);
    dmr_cspdu(&opts, &state, cs_bits, cs_bytes, 1U, 0U);
    // The display write stays: the terminal and the call view still show the grant.
    assert(state.trunk_vc_freq[0] == grant_freq);
    assert(state.trunk_vc_freq[1] == grant_freq);
    assert(opts.trunk_is_tuned == 0);

    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    build_regular_flco(lc_bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
    assert(irr == 0U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.ota_target_id == 1001U);
    assert(call.frequency_hz == 0);

    // The same holds on the other slot.
    state.currentslot = 1;
    irr = 0U;
    build_regular_flco(lc_bits, 0x00U, 0x00U, 0x00U, 1003U, 2004U);
    dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 1U, &call) > 0);
    assert(call.ota_target_id == 1003U);
    assert(call.frequency_hz == 0);
    dsd_state_ext_free_all(&state);
}

// The voice channel a trunking receiver followed is this carrier, so a voice LC heard there stamps it. The engine sets
// trunk_vc_freq[] and trunk_is_tuned together when it tunes a grant (dsd_engine_update_vc_tune_state()).
/* A voice LC that passed its check names the slot's call for the DMR trunk state machine (the identity a preemption
   candidate is compared with), with LC provenance; an LC that failed its check names nothing. */
static void
test_checked_voice_lc_names_the_trunk_slot(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lc_bits[80];
    uint32_t irr = 0U;

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;
    state.trunk_cc_freq = 851012500L;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_sm_init(&opts, &state);
    dmr_sm_ctx_t* sm = dmr_sm_get_ctx();

    state.currentslot = 1;
    build_regular_flco(lc_bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
    assert(sm->slots[1].target == 1001U && sm->slots[1].source == 2002U);
    assert(sm->slots[1].prov == (uint8_t)DMR_SM_ID_LC && sm->slots[1].judged_group == 1U);
    assert(sm->slots[1].carrier_hz == 851012500L);

    state.currentslot = 0;
    irr = 0U;
    build_regular_flco(lc_bits, 0x00U, 0x00U, 0x00U, 3003U, 4004U);
    dmr_flco(&opts, &state, lc_bits, 0U, &irr, 1U);
    assert(sm->slots[0].target == 0U && sm->slots[0].prov == (uint8_t)DMR_SM_ID_NONE);

    dmr_sm_init(NULL, NULL);
    dsd_state_ext_free_all(&state);
}

static void
test_followed_voice_channel_frequency_reaches_the_voice_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lc_bits[80];
    uint32_t irr = 0U;
    dsd_call_snapshot call;
    const long int vc_freq = 852012500L;

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    state.trunk_cc_freq = 851012500L;
    state.trunk_vc_freq[0] = vc_freq;
    state.trunk_vc_freq[1] = vc_freq;
    state.currentslot = 1;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;

    build_regular_flco(lc_bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
    assert(irr == 0U);
    assert(dsd_call_state_get(&state, 1U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.frequency_hz == vc_freq);

    // Back on the control channel the engine has cleared trunk_is_tuned; a stale trunk_vc_freq left behind
    // (a hop that has not cleared it yet) is not this carrier either.
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_is_tuned = 0;
    state.trunk_vc_freq[0] = vc_freq;
    state.trunk_vc_freq[1] = vc_freq;
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    irr = 0U;
    dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.frequency_hz == 0);

    // A tuned flag left with trunking off follows nothing: a grant frequency in trunk_vc_freq is still not this carrier.
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 0;
    opts.trunk_is_tuned = 1;
    state.trunk_vc_freq[0] = vc_freq;
    state.trunk_vc_freq[1] = vc_freq;
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    irr = 0U;
    dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.frequency_hz == 0);
    dsd_state_ext_free_all(&state);
}

/* Issue #637: a voice LC holds the followed voice channel only for a slot the receive policy admits; the carrier's
   control-channel stamp is kept either way. */
static void
test_voice_lc_holds_the_channel_only_when_admitted(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t lc_bits[80];
    uint32_t irr = 0U;

    for (int slot = 1; slot >= 0; slot--) {
        dsd_state_ext_free_all(&state);
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.trunk_enable = 1;
        opts.trunk_is_tuned = 1;
        opts.receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
        opts.receive.filters[DSD_RECEIVE_SLOT].allow.bits[0] = UINT64_C(1) << 1; /* --slot-allow 1 */
        state.trunk_cc_freq = 851012500L;
        state.currentslot = slot;
        state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        build_regular_flco(lc_bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
        irr = 0U;
        dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
        assert(state.last_cc_sync_time != 0);
        assert(slot == 1 ? state.last_vc_sync_time == 0 : state.last_vc_sync_time != 0);
    }
    /* The single-slot output (-nm) under trunking runs a BS carrier's bursts on both slots, so a standalone TS2 LC
       stays on slot 2, as on the dual-slot decoder; the burst's own CACH slot, which dmr_data_sync() hands it as the
       lane's receive slot, judges it. Without trunking the single-slot decoder folds it onto lane 0, where its voice
       is decoded. */
    for (int trunked = 1; trunked >= 0; trunked--) {
        dsd_state_ext_free_all(&state);
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.trunk_enable = trunked;
        opts.trunk_is_tuned = 1;
        opts.dmr_mono = 1;
        opts.receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
        opts.receive.filters[DSD_RECEIVE_SLOT].allow.bits[0] = UINT64_C(1) << 1; /* --slot-allow 1 */
        state.trunk_cc_freq = 851012500L;
        state.currentslot = 1;
        state.dmr_stereo = 0;
        state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS2;
        state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        build_regular_flco(lc_bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
        irr = 0U;
        dmr_flco(&opts, &state, lc_bits, 1U, &irr, 1U);
        assert(state.currentslot == (trunked ? 1 : 0) && state.last_vc_sync_time == 0);
    }
    dsd_state_ext_free_all(&state);
}

static void
test_flco_canonical_crypto_uses_algorithm_aware_keys(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0U;
    dsd_call_snapshot call;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.payload_algid = 0x24;
    state.payload_keyid = 0x12;
    state.aes_key_loaded[0] = 1;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
    assert(call.audio_permitted == 1U);

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.payload_algid = 0x24;
    state.payload_keyid = 0x13;
    state.R = 0x123456789AULL;
    irr = 0U;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.crypto == DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    assert(call.audio_permitted == 0U);

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.K = 42U;
    irr = 0U;
    build_regular_flco(bits, 0x00U, 0x10U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
    assert(call.audio_permitted == 1U);

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.K1 = 0x12345U;
    irr = 0U;
    build_regular_flco(bits, 0x00U, 0x68U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
    assert(call.audio_permitted == 1U);
    dsd_state_ext_free_all(&state);
}

static void
test_hytera_enhanced_flco_uses_secondary_checksum(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    uint8_t bytes[9] = {0x02U, 0x68U, 0x34U, 0x01U, 0x23U, 0x45U, 0x67U, 0x89U, 0x00U};
    bytes[8] = 0x09U;

    uint8_t bits[80];
    DSD_MEMSET(bits, 0, sizeof(bits));
    bytes_to_bits(bits, bytes, sizeof(bytes));

    state.currentslot = 0;
    uint32_t irr = 0;
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    assert(irr == 0);
    // Issue #657: DMRA late entry off for this slot's call, never in the user's setting.
    assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_HYTERA_ENH);
    assert(opts.dmr_le == 0);
    assert((state.dmr_so & 0x40U) != 0U);
    assert(state.payload_algid == 0x02);
    assert(state.payload_keyid == 0x34);
    assert(state.payload_mi == 0x0123456789ULL);
}

/* The same Hytera Enhanced LC as a voice header, its checksum intact, handed in with the FEC verdict failed (an off-code
   BPTC's best effort): the checksum passing by chance does not rekey the slot. The embedded form, which always reads as
   an FEC failure, still rekeys on its checksum. */
static void
test_hytera_enhanced_flco_fec_failed_does_not_rekey(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);

    uint8_t bytes[9] = {0x02U, 0x68U, 0x34U, 0x01U, 0x23U, 0x45U, 0x67U, 0x89U, 0x09U};
    uint8_t bits[80];
    DSD_MEMSET(bits, 0, sizeof(bits));
    bytes_to_bits(bits, bytes, sizeof(bytes));

    state->currentslot = 0;
    uint32_t irr = 1;
    dmr_flco(opts, state, bits, 0U, &irr, 1U);

    assert(irr != 0);
    assert(state->dmr_le_vendor[0] != DMR_LE_VENDOR_HYTERA_ENH);
    assert((state->dmr_so & 0x40U) == 0U);
    assert(state->payload_algid == 0);
    assert(state->payload_keyid == 0);
    assert(state->payload_mi == 0ULL);
    assert(state->dmr_crypto_pi_verified[0] == 0U);
    dsd_state_ext_free_all(state);

    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    state->currentslot = 0;
    irr = 1;
    dmr_flco(opts, state, bits, 0U, &irr, 3U);
    assert(irr == 0);
    assert(state->payload_algid == 0x02);
    assert(state->payload_keyid == 0x34);
    assert(state->dmr_le_vendor[0] == DMR_LE_VENDOR_HYTERA_ENH);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void
test_flco_scan_hook_reports_encrypted_service_option(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;

    s_scan_activity_calls = 0;
    s_scan_activity_target = 0;
    s_scan_activity_source = 0;
    s_scan_activity_is_private = 0;
    s_scan_activity_encrypted = 0;
    s_scan_activity_data_call = 0;

    dsd_trunk_scan_hooks hooks = {0};
    hooks.dmr_conventional_activity = capture_scan_dmr_conventional_activity;
    dsd_trunk_scan_hooks_set(&hooks);

    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    clear_scan_hooks();

    assert(irr == 0);
    assert(s_scan_activity_calls == 1);
    assert(s_scan_activity_target == 1001U);
    assert(s_scan_activity_source == 2002U);
    assert(s_scan_activity_is_private == 0);
    assert(s_scan_activity_encrypted == 1);
    assert(s_scan_activity_data_call == 0);
}

static void
test_hytera_flco_scan_hook_uses_final_call_type(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;

    s_scan_activity_calls = 0;
    s_scan_activity_is_private = 0;

    dsd_trunk_scan_hooks hooks = {0};
    hooks.dmr_conventional_activity = capture_scan_dmr_conventional_activity;
    dsd_trunk_scan_hooks_set(&hooks);

    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x03U, 0x68U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    clear_scan_hooks();

    assert(irr == 0);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_PRIVATE_VOICE, 1001U, 2002U);
    assert(s_scan_activity_calls == 1);
    assert(s_scan_activity_is_private == 1);
    dsd_state_ext_free_all(&state);
}

static void
seed_td_lc_slot(dsd_opts* opts, dsd_state* state, unsigned int slot) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));

    opts->floating_point = 1;
    opts->audio_gain = 6.25f;
    state->currentslot = slot;
    if (slot == 0U) {
        state->dmr_fid = 0x68;
        state->dmr_so = 0x40;
        state->payload_algid = 0x22;
        state->payload_keyid = 0x33;
        state->payload_mi = 0x123456789AULL;
        state->aout_gain = 1.0f;
    } else {
        state->dmr_fidR = 0x68;
        state->dmr_soR = 0x40;
        state->payload_algidR = 0x44;
        state->payload_keyidR = 0x55;
        state->payload_miR = 0xABCDEF0123ULL;
        state->aout_gainR = 2.0f;
    }
    seed_voice_call(state, (uint8_t)slot, DSD_CALL_KIND_GROUP_VOICE, slot == 0U ? 1001U : 3003U,
                    slot == 0U ? 2002U : 4004U);

    state->dmr_alias_block_len[slot] = 7;
    state->dmr_alias_char_size[slot] = 1;
    state->dmr_alias_format[slot] = 2;
    DSD_SNPRINTF(state->generic_talker_alias[slot], sizeof(state->generic_talker_alias[slot]), "alias");
    DSD_MEMSET(state->dmr_pdu_sf[slot], 0x5A, sizeof(state->dmr_pdu_sf[slot]));
    DSD_SNPRINTF(state->dmr_embedded_gps[slot], sizeof(state->dmr_embedded_gps[slot]), "gps");
    DSD_SNPRINTF(state->dmr_lrrp_gps[slot], sizeof(state->dmr_lrrp_gps[slot]), "lrrp");
}

static void
assert_td_lc_slot_reset(const dsd_state* state, unsigned int slot) {
    if (slot == 0U) {
        assert(state->dmr_fid == 0);
        assert(state->dmr_so == 0);
        assert(state->payload_algid == 0);
        assert(state->payload_keyid == 0);
        assert(state->payload_mi == 0);
        // The voice chain's gain level carries across calls in both output formats (issue #653).
        assert(fabsf(state->aout_gain - 1.0f) < 1e-6f);
    } else {
        assert(state->dmr_fidR == 0);
        assert(state->dmr_soR == 0);
        assert(state->payload_algidR == 0);
        assert(state->payload_keyidR == 0);
        assert(state->payload_miR == 0);
        assert(fabsf(state->aout_gainR - 2.0f) < 1e-6f);
    }

    assert(state->dmr_alias_block_len[slot] == 0);
    assert(state->dmr_alias_char_size[slot] == 0);
    assert(state->dmr_alias_format[slot] == 0);
    assert(strcmp(state->generic_talker_alias[slot], "") == 0);
    assert(state->dmr_pdu_sf[slot][0] == 0);
    assert(strcmp(state->dmr_embedded_gps[slot], "") == 0);
    assert(strcmp(state->dmr_lrrp_gps[slot], "") == 0);
    assert_call(state, (uint8_t)slot, DSD_CALL_PHASE_ENDED, DSD_CALL_KIND_GROUP_VOICE, slot == 0U ? 1001U : 3003U,
                slot == 0U ? 2002U : 4004U);
}

// A terminator whose LC could not be read (FEC-failed or protected) may really be a mid-call
// voice burst mis-typed as a terminator. Its crypto reset is stashed for the heal, but the
// alias/GPS/superframe metadata has no stash -- so the handler must leave it in place, or a
// healed epoch would print "Invalid Header" for every remaining alias block.
static void
assert_td_lc_slot_crypto_reset_metadata_retained(const dsd_state* state, unsigned int slot) {
    if (slot == 0U) {
        assert(state->dmr_fid == 0);
        assert(state->dmr_so == 0);
        assert(state->payload_algid == 0);
        assert(state->payload_keyid == 0);
        assert(state->payload_mi == 0);
        // The voice chain's gain level carries across calls in both output formats (issue #653).
        assert(fabsf(state->aout_gain - 1.0f) < 1e-6f);
    } else {
        assert(state->dmr_fidR == 0);
        assert(state->dmr_soR == 0);
        assert(state->payload_algidR == 0);
        assert(state->payload_keyidR == 0);
        assert(state->payload_miR == 0);
        assert(fabsf(state->aout_gainR - 2.0f) < 1e-6f);
    }

    assert(state->dmr_alias_block_len[slot] == 7);
    assert(state->dmr_alias_char_size[slot] == 1);
    assert(state->dmr_alias_format[slot] == 2);
    assert(strcmp(state->generic_talker_alias[slot], "alias") == 0);
    assert(state->dmr_pdu_sf[slot][0] == 0x5A);
    assert(strcmp(state->dmr_embedded_gps[slot], "gps") == 0);
    assert(strcmp(state->dmr_lrrp_gps[slot], "lrrp") == 0);
    assert_call(state, (uint8_t)slot, DSD_CALL_PHASE_ENDED, DSD_CALL_KIND_GROUP_VOICE, slot == 0U ? 1001U : 3003U,
                slot == 0U ? 2002U : 4004U);
}

// The single-burst codewords dmr_sbrc() reads: 0x008 (a Kirisun identifier) and 0x225 (DMRA ALG 5, KEY 0x44).
static void
load_single_burst(dsd_state* state, uint8_t slot, uint16_t sb_value) {
    static const uint8_t k_008[16] = {0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0};
    static const uint8_t k_225[16] = {0, 1, 0, 0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 0, 0, 1};
    const uint8_t* encoded = (sb_value == 0x008U) ? k_008 : k_225;
    uint8_t data_matrix[32];
    for (int i = 0; i < 16; i++) {
        data_matrix[i] = encoded[i];
        data_matrix[16 + i] = encoded[i];
    }
    for (int i = 0; i < 32; i++) {
        state->dmr_embedded_signalling[slot][5][i + 8] =
            data_matrix[DeInterleaveReverseChannelBptcPlacement[DeInterleaveReverseChannelBptc[i]]];
    }
}

/* Issue #657: a verified Kirisun LC alone (no PI) arms the slot's Kirisun SB handling, on either slot and under -3. A
 * Kirisun LC takes the unknown-LC path and publishes no service options, so the mode is the encryption evidence. A
 * clear Kirisun LC reads neither Kirisun's identifier nor a DMRA one for its call. */
static void
test_kirisun_lc_arms_sb_handling(void) {
    for (uint8_t slot = 0; slot < 2; slot++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.dmr_le = 0;
        state.currentslot = slot;
        uint8_t bits[80];
        uint32_t irr = 0;
        build_regular_flco(bits, 0x00U, 0x0AU, 0x40U, 1001U, 2002U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
        assert(state.dmr_le_vendor[slot] == DMR_LE_VENDOR_KIRISUN_ENC);
        assert((slot == 0 ? state.dmr_so : state.dmr_soR) == 0U);
        load_single_burst(&state, slot, 0x008U);
        dmr_sbrc(&opts, &state, 0);
        assert((slot == 0 ? state.payload_algid : state.payload_algidR) == 0x35);
        assert(opts.dmr_le == 0);
        dsd_state_ext_free_all(&state);

        DSD_MEMSET(&state, 0, sizeof(state));
        opts.dmr_le = 1;
        state.currentslot = slot;
        irr = 0;
        build_regular_flco(bits, 0x00U, 0x0AU, 0x00U, 1001U, 2002U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
        assert(state.dmr_le_vendor[slot] == DMR_LE_VENDOR_KIRISUN_CLEAR);
        if (slot == 0) {
            state.dmr_so = 0x40U;
        } else {
            state.dmr_soR = 0x40U;
        }
        load_single_burst(&state, slot, 0x225U);
        dmr_sbrc(&opts, &state, 0);
        assert((slot == 0 ? state.payload_algid : state.payload_algidR) == 0);
        dsd_state_ext_free_all(&state);

        // A Kirisun call whose voice opened an identity-less epoch, its terminator missed: the next call's standard
        // voice LC header specializes that epoch rather than opening its own, and still ends the Kirisun mode, so the
        // new call's DMRA identifiers are read.
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.dmr_le = 1;
        state.currentslot = slot;
        irr = 0;
        build_regular_flco(bits, 0x00U, 0x0AU, 0x40U, 1001U, 2002U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
        const dsd_call_observation media_mark = {
            .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
            .slot = slot,
            .kind = DSD_CALL_KIND_VOICE,
        };
        assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
        assert(dsd_call_state_update_media(&state, slot, 1, 0.0) > 0);
        dsd_call_snapshot kirisun_call;
        assert(dsd_call_state_get(&state, slot, &kirisun_call) > 0);
        assert(state.dmr_le_vendor[slot] == DMR_LE_VENDOR_KIRISUN_ENC);
        irr = 0;
        build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 3003U, 4004U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
        dsd_call_snapshot next_call;
        assert(dsd_call_state_get(&state, slot, &next_call) > 0 && next_call.epoch == kirisun_call.epoch);
        assert(state.dmr_le_vendor[slot] == DMR_LE_VENDOR_NONE);
        load_single_burst(&state, slot, 0x225U);
        dmr_sbrc(&opts, &state, 0);
        assert((slot == 0 ? state.payload_algid : state.payload_algidR) == 0x25);
        dsd_state_ext_free_all(&state);

        // A standard voice LC header, the call's verified Kirisun PI, then the same call's embedded LCs: the mode
        // stays, so no DMRA identifier overwrites the PI's ALG ID.
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.dmr_le = 1;
        state.currentslot = slot;
        irr = 0;
        build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 5005U, 6006U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
        uint8_t pi[10] = {0x36, 0x0A, 0x40, 0x11, 0x22, 0x33, 0x44, 0x00, 0x00, 0x01};
        dmr_pi(&opts, &state, pi, 1U, 0U);
        assert(state.dmr_le_vendor[slot] == DMR_LE_VENDOR_KIRISUN_ENC);
        assert(dsd_call_state_update_media(&state, slot, 1, 0.0) > 0);
        irr = 0;
        dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
        assert(state.dmr_le_vendor[slot] == DMR_LE_VENDOR_KIRISUN_ENC);
        load_single_burst(&state, slot, 0x225U);
        dmr_sbrc(&opts, &state, 0);
        assert((slot == 0 ? state.payload_algid : state.payload_algidR) == 0x36);
        dsd_state_ext_free_all(&state);
    }
}

/* Issue #991: -S clears the live privacy bit and ALG ID on every frame. Replaced by -A during a call, the bit comes back
   with the call's next encrypted voice LC (the slot's encrypted classification stood all along); the ALG ID, in a call
   whose checked PI named the cipher, stays cleared: the call's single-burst identifier, which has no CRC, names no
   cipher over a PI's, the same one included. A new checked PI does. */
static void
test_signalling_cleared_by_a_replaced_keystream(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    for (uint8_t slot = 0; slot < 2; slot++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->dmr_le = 1;
        state->currentslot = slot;
        const unsigned int* so = slot == 0 ? &state->dmr_so : &state->dmr_soR;
        const int* algid = slot == 0 ? &state->payload_algid : &state->payload_algidR;
        uint8_t bits[80];
        uint32_t irr = 0;
        build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
        dmr_flco(opts, state, bits, 1U, &irr, 1U);
        uint8_t pi[10] = {0x25, 0x10, 0x44, 0x11, 0x22, 0x33, 0x44, 0x00, 0x00, 0x01};
        dmr_pi(opts, state, pi, 1U, 0U);
        assert(*so == 0x40U && *algid == 0x25 && state->dmr_crypto_pi_verified[slot] == 1U);

        // What a frame under -S leaves (the vocoder clears both), then -A in its place.
        assert(straight_mod_xor_key_load_checked(state, "8:F0", 0, NULL) == DSD_KEY_LOAD_OK);
        if (slot == 0) {
            state->payload_algid = 0;
            state->dmr_so = 0U;
        } else {
            state->payload_algidR = 0;
            state->dmr_soR = 0U;
        }
        assert(anytone_bp_key_load_checked(state, "1234", 0) == DSD_KEY_LOAD_OK);
        assert(state->straight_ks == 0 && state->any_bp == 1);
        assert(*so == 0U && *algid == 0); // the replacement itself brings neither back
        irr = 0;
        dmr_flco(opts, state, bits, 1U, &irr, 3U);
        assert(*so == 0x40U && *algid == 0);
        load_single_burst(state, slot, 0x225U);
        dmr_sbrc(opts, state, 0);
        assert(*algid == 0);
        dmr_pi(opts, state, pi, 1U, 0U);
        assert(*algid == 0x25);
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
}

// Issue #657: the vendor late-entry mode lives with its call. A terminator clears it (an unverified one stashes it and
// the heal restores it with the rest of the slot crypto), and a new transmission replacing the slot's active call
// clears it; evidence decoded before any call was active (a PI after a lost voice LC header) survives the voice LC
// that opens the call, and a header repeat of the same transmission keeps it.
static void
test_le_vendor_mode_follows_the_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    // Verified terminator: cleared, nothing to heal.
    seed_td_lc_slot(&opts, &state, 0U);
    state.dmr_le_vendor[0] = DMR_LE_VENDOR_HYTERA_ENH;
    state.dmr_le_vendor[1] = DMR_LE_VENDOR_KIRISUN_ENC;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_NONE);
    assert(state.dmr_le_vendor[1] == DMR_LE_VENDOR_KIRISUN_ENC);

    // Unverified terminator: cleared, and restored when the media mark heals the epoch.
    seed_td_lc_slot(&opts, &state, 0U);
    state.dmr_le_vendor[0] = DMR_LE_VENDOR_HYTERA_ENH;
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_NONE);
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_HYTERA_ENH);
    dsd_state_ext_free_all(&state);

    // Evidence before any call (a Hytera PI after a lost header) survives the voice LC header that opens the call,
    // and a header repeat of the same transmission keeps it.
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    state.dmr_le_vendor[1] = DMR_LE_VENDOR_HYTERA_ENH;
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 5005U, 6006U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 1U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(state.dmr_le_vendor[1] == DMR_LE_VENDOR_HYTERA_ENH);
    irr = 0;
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(state.dmr_le_vendor[1] == DMR_LE_VENDOR_HYTERA_ENH);

    // Its voice runs, then the next transmission's header arrives with the terminator missed: a new epoch replaces
    // the active call, and the mode was the old call's.
    assert(dsd_call_state_update_media(&state, 1U, 1, 0.0) > 0);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 7007U, 8008U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    dsd_call_snapshot next;
    assert(dsd_call_state_get(&state, 1U, &next) > 0 && next.epoch != call.epoch);
    assert(state.dmr_le_vendor[1] == DMR_LE_VENDOR_NONE);
    dsd_state_ext_free_all(&state);

    // Late entry into a Hytera Enhanced call: its vendor LC publishes no identity, so its voice runs on an
    // identity-less epoch. The call's own standard embedded LC keeps the mode. With the terminator missed, the next
    // call's voice LC header specializes that identity-less epoch rather than opening its own, and still ends the mode.
    uint8_t hytera[9] = {0x02U, 0x68U, 0x34U, 0x01U, 0x23U, 0x45U, 0x67U, 0x89U, 0x09U};
    const dsd_call_observation late_media = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    for (int embedded = 0; embedded <= 1; embedded++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = 0;
        DSD_MEMSET(bits, 0, sizeof(bits));
        for (size_t i = 0; i < sizeof(hytera) * 8U; i++) {
            bits[i] = (uint8_t)((hytera[i / 8U] >> (7U - (i % 8U))) & 1U);
        }
        irr = 0;
        dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
        assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_HYTERA_ENH);
        assert(dsd_call_state_observe(&state, &late_media, DSD_CALL_BOUNDARY_BEGIN) > 0);
        assert(dsd_call_state_update_media(&state, 0U, 1, 0.0) > 0);
        dsd_call_snapshot hytera_call;
        assert(dsd_call_state_get(&state, 0U, &hytera_call) > 0);
        irr = 0;
        if (embedded) {
            build_regular_flco(bits, 0x00U, 0x68U, 0x40U, 1111U, 2222U);
            dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
            assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_HYTERA_ENH);
        } else {
            build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 3333U, 4444U);
            dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
            dsd_call_snapshot after_header;
            assert(dsd_call_state_get(&state, 0U, &after_header) > 0 && after_header.epoch == hytera_call.epoch);
            assert(state.dmr_le_vendor[0] == DMR_LE_VENDOR_NONE);
        }
        dsd_state_ext_free_all(&state);
    }
}

// Issue #729: an LC naming another call that replaced the slot's active one (its terminator and the new call's headers
// missed) forks the epoch without a BEGIN boundary. The old call's superframe chain and the identifiers its PI checked
// go with it, or the new call's SB identifiers would be refused in favour of the old ones; a PI that prepared the new
// call's superframe 0, its voice sync still due, stays. Once the PI'd voice runs, the fork cannot tell that PI from the
// replaced call's: the chain goes, and late entry re-keys it (decided limit).
static void
test_epoch_fork_forgets_the_replaced_calls_crypto_continuity(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    /* 0: an old call's PI'd chain; 1: a PI decoded after the old call's voice, its voice sync still due. */
    for (int fresh_pi = 0; fresh_pi <= 1; fresh_pi++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = 1;
        irr = 0;
        build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 5005U, 6006U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
        assert(dsd_call_state_update_media(&state, 1U, 1, 0.0) > 0);
        dsd_call_snapshot call;
        assert(dsd_call_state_get(&state, 1U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
        state.dmr_vc_ref_state[1] = fresh_pi ? (uint8_t)DMR_VC_REF_FIRST : (uint8_t)DMR_VC_REF_VALID;
        state.dmr_crypto_pi_verified[1] = 1U;

        irr = 0;
        build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 7007U, 8008U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 3U); /* an embedded LC */
        dsd_call_snapshot next;
        assert(dsd_call_state_get(&state, 1U, &next) > 0 && next.epoch != call.epoch);
        if (fresh_pi) {
            assert(state.dmr_vc_ref_state[1] == DMR_VC_REF_FIRST);
            assert(state.dmr_crypto_pi_verified[1] == 1U);
        } else {
            assert(state.dmr_vc_ref_state[1] == DMR_VC_REF_NONE);
            assert(state.dmr_crypto_pi_verified[1] == 0U);
            /* The VC6 this LC was read ahead of has the abandoned MI: it stays muted. */
            assert(state.dmr_vc_untrusted[1] == 1U);
        }
        dsd_state_ext_free_all(&state);
    }

    /* A PI whose voice sync never came on time (that slot's bursts were missed) is no PI of the call a later voice header
       opens: its chain and checked identifiers go. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    state.dmr_vc_ref_state[1] = DMR_VC_REF_FIRST;
    state.dmr_crypto_pi_verified[1] = 1U;
    state.symbol_clock = 100000U; /* long after the PI, read at symbol 0 */
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 9009U, 1010U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(state.dmr_vc_ref_state[1] == DMR_VC_REF_NONE);
    assert(state.dmr_crypto_pi_verified[1] == 0U);
    dsd_state_ext_free_all(&state);
}

static void
test_td_lc_resets_slot_call_privacy_and_alias_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert_td_lc_slot_reset(&state, 0U);

    irr = 0;
    seed_td_lc_slot(&opts, &state, 1U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 3003U, 4004U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert_td_lc_slot_reset(&state, 1U);
    dsd_state_ext_free_all(&state);
}

// A terminator whose link control failed RS(12,9) still ends the call -- on
// RAS systems under the aggressive default every LC fails the masked CRC, so
// gating the end on the CRC would leave those calls active forever -- but with
// the recoverable unverified-terminator reason, so a voice burst mis-typed as
// a terminator mid-call is healed by the next identity-less media mark
// reacquiring the epoch instead of splitting the transmission in two. The
// slot's payload crypto resets either way (stashed first, so the heal can
// restore it); the alias/GPS metadata is cleared only when the LC itself was
// readable, since an unreadable "terminator" may be a mis-typed voice burst
// whose half-built alias the healed epoch still needs.
static void
test_unverified_terminator_ends_call_recoverably(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(irr == 0);
    assert_td_lc_slot_reset(&state, 0U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR);

    // A repeated unverified terminator corroborates the unverified end -- two
    // independently mis-typed bursts in a row is not a plausible fade -- so the
    // reason tightens to the final terminator reason, which retracts the
    // reacquisition permission and releases the held VOICE_END alert where the
    // hangtime repeat runs.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(irr == 0);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ENDED);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);

    // The verified terminator ends with the final terminator reason in one
    // step -- not EXPLICIT, which is the engine's retune/teardown reason and
    // says nothing about the air.
    irr = 0;
    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert_td_lc_slot_reset(&state, 0U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
    dsd_state_ext_free_all(&state);
}

// After an unverified terminator ends the call, what may reopen its epoch
// depends on what the next observation carries. The identity-less media mark
// the vocoder emits when a voice burst was mis-typed as a terminator heals the
// epoch -- same transmission, one row. A same-identity voice LC header inside
// the reacquisition gap is the next PTT's preamble and must open its own
// epoch: the terminator was positive evidence the previous transmission
// ended, and folding the header in would merge two calls into one row.
static void
test_unverified_terminator_reopen_depends_on_identity(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    // Identity-less media mark: heals the epoch in place.
    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR);
    const uint64_t ended_epoch = call.epoch;

    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch != ended_epoch);
    // Reacquired, not new: the healed epoch keeps the terminated call's identity.
    assert(call.ota_source_id == 2002U);
    assert(call.ota_target_id == 1001U);

    // Same-identity header after the unverified end: the next transmission.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR);
    const uint64_t second_ended_epoch = call.epoch;

    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch != second_ended_epoch);
    assert(call.ota_source_id == 2002U);
    // A fresh epoch, not a reacquisition: the new PTT does not merge into the
    // terminated call's row.
    dsd_call_context_snapshot context;
    assert(dsd_call_context_copy_snapshot(&state, &context) > 0);
    assert(context.events[0].reacquired_epoch != call.epoch);
    dsd_state_ext_free_all(&state);
}

// An unverified terminator arriving after a sync loss already ended the epoch
// is the same fallible evidence the recoverable end exists to distrust: it
// must not tighten the reason to explicit, or a single corrupt burst mis-typed
// as a terminator during a fade would retract the reacquisition permission and
// split the resuming transmission in two.
static void
test_unverified_terminator_does_not_tighten_sync_loss_end(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    seed_td_lc_slot(&opts, &state, 0U);
    assert(dsd_call_state_end_ex(&state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) == 1);

    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ENDED);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_SYNC_LOSS);

    // A verified terminator is trustworthy evidence and does retract it.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
    dsd_state_ext_free_all(&state);
}

// The terminator's burst type is FEC-protected separately from its LC payload,
// so a terminator whose LC cannot be read -- irrecoverable FEC errors, a
// protected LC, or an unknown vendor FID whose dispatch returns early -- still
// ends the slot's call instead of leaving it to fade into a sync-loss end the
// next same-identity transmission could merge into.
static void
test_terminator_ends_call_despite_unreadable_lc(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    // Irrecoverable LC FEC errors: the burst type alone ends the call, with
    // the recoverable unverified reason since the CRC could not vouch for it.
    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    irr = 1;
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(irr == 1);
    assert_td_lc_slot_crypto_reset_metadata_retained(&state, 0U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR);

    // Protected LC, even with a verified CRC: the FLCO is hidden, so the burst
    // cannot rule out being a TD_LC that terminates a data session rather than
    // the slot's voice call. It ends the call only recoverably, so a data
    // terminator arriving mid-voice-call heals on the next media mark instead
    // of hard-ending the voice call.
    irr = 0;
    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    bits[0] = 1U;
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert_td_lc_slot_crypto_reset_metadata_retained(&state, 0U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR);

    // Unknown vendor FID: the no-error dispatch returns early for the LC, but
    // the terminator transition has already run, and the clean unprotected CRC
    // makes it a verified end.
    irr = 0;
    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x2AU, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert_td_lc_slot_reset(&state, 0U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
    dsd_state_ext_free_all(&state);
}

// A cleanly read TD_LC terminates a data session, not the slot's voice call:
// the voice call state and its live crypto stay untouched, with or without a
// verified CRC (RAS masks the CRC on every LC).
static void
test_data_terminator_does_not_end_voice_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x30U, 0x00U, 0x00U, 0U, 0U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1001U, 2002U);
    assert(state.payload_algid == 0x22);
    assert(state.dmr_so == 0x40U);
    assert(state.data_header_format[0] == 7);

    irr = 0;
    build_regular_flco(bits, 0x30U, 0x00U, 0x00U, 0U, 0U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(irr == 0);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1001U, 2002U);
    assert(state.payload_algid == 0x22);
    dsd_state_ext_free_all(&state);
}

// A protected LC hides its own FLCO -- the payload bits are ciphertext -- so a protected
// terminator burst whose scrambled FLCO happens to decode as 0x30 must not be trusted as a
// TD_LC: the slot's voice call still ends (recoverably, like every unreadable terminator
// shape), but a live data session's reassembly state stays intact instead of being wiped on
// ciphertext.
static void
test_protected_td_lc_shape_does_not_wipe_data_session(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    seed_td_lc_slot(&opts, &state, 0U);
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = 4;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_conf_data[0] = 1;
    state.data_block_poc[0] = 3;
    state.data_byte_ctr[0] = 42;
    state.data_ks_start[0] = 5;

    build_regular_flco(bits, 0x30U, 0x00U, 0x00U, 0U, 0U);
    bits[0] = 1; /* pf: the LC payload, including its FLCO, is ciphertext */
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);

    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ENDED);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR);
    assert(state.data_header_format[0] == 2);
    assert(state.data_header_sap[0] == 4);
    assert(state.data_header_valid[0] == 1);
    assert(state.data_conf_data[0] == 1);
    assert(state.data_block_poc[0] == 3);
    assert(state.data_byte_ctr[0] == 42);
    assert(state.data_ks_start[0] == 5);
    dsd_state_ext_free_all(&state);
}

// TD_LC is FLCO 0x30 under the standard FID 0x00 (TS 102 361-3 Table 7.1). A terminator of another FID with FLCO 0x30
// (Motorola 0x10, FID 0x08, Hytera 0x68, a Kenwood scrambler LC) is that vendor's LC, not a data terminator: it leaves
// the slot's data session and packet buffer alone, is not named a TD_LC, and names no party (its FLCO is no voice
// channel user of any vendor). Like a TD_LC it ends no voice call: the end-of-call reset would clear the lane's packet
// buffer under an armed assembly (issue #1077).
static void
test_vendor_flco_0x30_terminator_is_no_td_lc(void) {
    static const struct {
        uint8_t fid;
        uint8_t pf;
        uint8_t so;
    } shapes[] = {{0x10U, 0U, 0x00U}, {0x08U, 0U, 0x00U}, {0x68U, 0U, 0x00U}, {0x20U, 1U, 0x40U}};

    for (size_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++) {
        static dsd_opts opts;
        static dsd_state state;
        uint8_t bits[80];
        uint32_t irr = 0;
        dsd_call_snapshot call;

        seed_td_lc_slot(&opts, &state, 0U);
        state.data_header_format[0] = 2;
        state.data_header_sap[0] = 4;
        state.data_header_valid[0] = 1;
        dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
        state.data_conf_data[0] = 1;
        state.data_block_poc[0] = 3;
        state.data_byte_ctr[0] = 42;
        state.data_ks_start[0] = 5;
        build_regular_flco(bits, 0x30U, shapes[i].fid, shapes[i].so, 3003U, 4004U);
        bits[0] = shapes[i].pf;
        s_scan_activity_calls = 0;
        dsd_trunk_scan_hooks hooks = {0};
        hooks.dmr_conventional_activity = capture_scan_dmr_conventional_activity;
        dsd_trunk_scan_hooks_set(&hooks);
        dsd_test_capture_stderr cap;
        assert(dsd_test_capture_stderr_begin(&cap, "dmr_vendor_0x30") == 0);
        dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
        assert(dsd_test_capture_stderr_end(&cap) == 0);
        clear_scan_hooks();
        char out[4096];
        assert(read_file_to_buffer(cap.path, out, sizeof out) == 0);
        (void)remove(cap.path);

        assert(strstr(out, "Data Terminator (TD_LC)") == NULL);
        // No voice channel user: no party is printed and none reaches the conventional scan.
        assert(strstr(out, "TGT=") == NULL && strstr(out, "SRC=") == NULL);
        assert(s_scan_activity_calls == 0);
        assert(state.data_header_format[0] == 2);
        assert(state.data_header_valid[0] == 1);
        assert(state.data_conf_data[0] == 1);
        assert(state.data_byte_ctr[0] == 42);
        assert(state.dmr_pdu_sf[0][0] == 0x5A && state.dmr_pdu_sf[0][sizeof state.dmr_pdu_sf[0] - 1U] == 0x5A);
        assert(dsd_call_state_get(&state, 0U, &call) > 0);
        assert(call.phase == DSD_CALL_PHASE_ACTIVE);
        assert(call.ota_target_id == 1001U && call.ota_source_id == 2002U);
        dsd_state_ext_free_all(&state);
    }
}

// A voice burst mis-typed as a terminator clears the slot's live crypto before
// the identity-less media mark reopens the epoch, but the terminator handler
// stashed the live fields first. The heal restores them so the encrypted
// continuation keeps decrypting; an epoch that ends for real starts the next
// call from cleared crypto as before.
static void
test_reacquired_epoch_restores_cleared_slot_crypto(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    // An encrypted call whose crypto reached the canonical snapshot.
    seed_td_lc_slot(&opts, &state, 0U);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.algid == 0x22U);
    assert(call.mi == 0x123456789AULL);

    // A CRC-failed terminator -- possibly a mis-typed voice burst -- ends the
    // call recoverably and runs the slot reset.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(state.dmr_so == 0U);
    assert(state.payload_algid == 0);
    assert(state.payload_mi == 0ULL);

    // The healing media mark reacquires the epoch and restores the decoder's
    // live slot crypto from the retained snapshot.
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(state.dmr_so == 0x40U);
    assert(state.payload_algid == 0x22);
    assert(state.payload_keyid == 0x33);
    assert(state.payload_mi == 0x123456789AULL);

    // A corroborated end is not recoverable: the media mark opens a fresh
    // epoch and nothing is restored.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(state.dmr_so == 0U);
    assert(state.payload_algid == 0);
    assert(state.payload_mi == 0ULL);

    // Slot 1 restores through the R-side fields.
    irr = 0;
    seed_td_lc_slot(&opts, &state, 1U);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 3003U, 4004U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 3003U, 4004U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(state.dmr_soR == 0U);
    assert(state.payload_algidR == 0);
    const dsd_call_observation media_mark_r = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 1U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark_r, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(state.dmr_soR == 0x40U);
    assert(state.payload_algidR == 0x44);
    assert(state.payload_keyidR == 0x55);
    assert(state.payload_miR == 0xABCDEF0123ULL);
    dsd_state_ext_free_all(&state);
}

// The heal restores the slot's live crypto and its classification, but it is no check of the call's: a slot whose voice
// is held (the receiver moved off its carrier) stays held, even when an embedded LC whose checksum failed wrote the
// FID and service options the heal puts back. A slot a checked LC already released is restored as before. The heal's
// 0.25 s reacquire gap runs on the decode clock, frozen here, so a host pause between the terminator and the media
// mark cannot run it out.
static void
test_heal_keeps_a_voice_hold(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    dsd_decode_clock_use_test(50000000000ULL);
    for (int checked = 0; checked <= 1; checked++) {
        uint32_t irr = 0;
        dsd_state_ext_free_all(&state);
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.dmr_stereo = 1;
        state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state.currentslot = 0;
        dmr_enc_class_hold(&state);
        seed_voice_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 101U, 202U);
        build_regular_flco(bits, 0x00U, 0x10U, 0x00U, 101U, 202U);
        dmr_flco(&opts, &state, bits, (uint32_t)checked, &irr, 3U);
        assert(state.dmr_fid == 0x10U && state.dmr_enc_class_held[0] == (checked ? 0U : 1U));
        build_regular_flco(bits, 0x00U, 0x10U, 0x00U, 101U, 202U);
        dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
        assert(state.dmr_heal_valid[0] == 1U && state.dmr_fid == 0U);
        assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
        assert(state.dmr_fid == 0x10U && state.dmr_heal_valid[0] == 0U);
        assert(dmr_enc_class_established_clear(&state, 0U) == 1);
        assert(state.dmr_enc_class_held[0] == (checked ? 0U : 1U));
        assert(state.dmr_enc_class_held[1] == 1U);
    }
    dsd_state_ext_free_all(&state);
    dsd_decode_clock_use_system();
}

// The heal must put back what the vocoder was actually decrypting with, not what the canonical
// snapshot last recorded. The superframe machinery (the PI/LE LFSR advances) rolls the live MI
// forward without publishing a canonical crypto update, and the Basic Privacy decrypt gates in
// dsd_mbe.c key on the slot FID -- which the canonical snapshot never carried at all. A restore
// sourced from the snapshot resumed with a stale MI (wrong keystream: still noise) and a zero
// FID (Basic Privacy never re-applied); the stash of the live fields carries both.
static void
test_heal_restores_live_mi_and_basic_privacy_fid(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    // Motorola Basic Privacy shape: enc service option set, algid/keyid zero, FID 0x10 gating
    // the keystream application, and a live MI the superframe machinery has advanced past
    // whatever crypto signaling last published.
    seed_td_lc_slot(&opts, &state, 0U);
    state.dmr_fid = 0x10;
    state.dmr_so = 0x40;
    state.payload_algid = 0;
    state.payload_keyid = 0;
    state.payload_mi = 0xDEADBEEFULL;

    // A CRC-failed terminator -- possibly a mis-typed voice burst -- ends the call recoverably
    // and the reset clears every live field, FID included.
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(state.dmr_fid == 0U);
    assert(state.dmr_so == 0U);
    assert(state.payload_mi == 0ULL);

    // The healing media mark restores the live capture: advanced MI, gate-bearing FID.
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(state.dmr_fid == 0x10U);
    assert(state.dmr_so == 0x40U);
    assert(state.payload_algid == 0);
    assert(state.payload_keyid == 0);
    assert(state.payload_mi == 0xDEADBEEFULL);
    dsd_state_ext_free_all(&state);
}

// A lingering stash from one call must never be applied to another epoch's heal: the stash is
// tied to the epoch whose terminator captured it. A later call on the slot that fades into a
// sync-loss end and heals -- with its live crypto simply never signaled -- gets nothing
// restored, rather than the previous call's crypto.
static void
test_stale_heal_stash_does_not_leak_into_later_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    // Call A: encrypted, ends on an unverified terminator, stashing its crypto.
    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(state.dmr_heal_valid[0] == 1U);

    // Call B: a new clear call on the slot (identity-bearing, so it can never heal A's
    // unverified end), which then fades into a sync-loss end and heals identity-lessly.
    const dsd_call_observation call_b = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 7007U,
        .policy_target_id = 7007U,
        .ota_source_id = 8008U,
    };
    assert(dsd_call_state_observe(&state, &call_b, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(dsd_call_state_end_ex(&state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) == 1);
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.ota_target_id == 7007U);
    // A's stash did not leak into B's healed epoch.
    assert(state.dmr_so == 0U);
    assert(state.payload_algid == 0);
    assert(state.payload_mi == 0ULL);
    assert(state.dmr_fid == 0U);
    dsd_state_ext_free_all(&state);
}

// The terminator that explains a fade usually arrives after the fade already ended the epoch by
// sync loss. It cannot tighten that end, but its reset still clears the slot, so the stash must
// cover a recoverably-ended epoch and not only an active one: otherwise a resumption inside the
// window comes back with the snapshot claiming encryption and the vocoder holding nothing.
static void
test_terminator_after_sync_loss_end_still_stashes_crypto(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    // An encrypted call whose crypto reached the canonical snapshot, then a fade.
    seed_td_lc_slot(&opts, &state, 0U);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_end_ex(&state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) == 1);

    // The FEC-failed terminator that explains the fade: the sync-loss end stands, the slot
    // resets, and the stash is taken against the still-reacquirable epoch.
    irr = 1;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_SYNC_LOSS);
    assert(state.payload_algid == 0);
    assert(state.payload_mi == 0ULL);
    assert(state.dmr_heal_valid[0] == 1U);

    // Voice resumes inside the window: the healed epoch decrypts again.
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(state.dmr_so == 0x40U);
    assert(state.payload_algid == 0x22);
    assert(state.payload_keyid == 0x33);
    assert(state.payload_mi == 0x123456789AULL);
    dsd_state_ext_free_all(&state);
}

// A stash outlives its usefulness the moment the end becomes final. A verified terminator says
// so outright; a corroborating repeat tightens an unverified end into TERMINATOR after the stash
// was already taken, so the stash has to be dropped on the settled reason rather than on the
// burst that was just read.
static void
test_corroborated_terminator_drops_the_heal_stash(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    seed_td_lc_slot(&opts, &state, 0U);
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(state.dmr_heal_valid[0] == 1U);

    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
    assert(state.dmr_heal_valid[0] == 0U);
    dsd_state_ext_free_all(&state);
}

// A Hytera-Enhanced-shaped LC (fid 0x68, flco 0x02, valid vendor checksum) arriving as an
// FEC-failed terminator burst: the terminator transition has already ended the call, stashed
// the live crypto, and reset the slot, so the Hytera Enhanced handler must not run afterward
// and re-populate payload_algid/keyid/mi -- that would leave dmr_fid=0 beside a non-zero ALGID,
// make dmr_flco_slot_crypto_is_clear() refuse the restore, and strand the stash forever.
static void
test_irrecoverable_hytera_terminator_does_not_repopulate_crypto(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 1;

    seed_td_lc_slot(&opts, &state, 0U);
    uint8_t bytes[9] = {0x02U, 0x68U, 0x77U, 0x12U, 0x34U, 0x56U, 0x78U, 0x9AU, 0x00U};
    uint8_t sum = 0U;
    for (size_t i = 0U; i < 8U; i++) {
        sum = (uint8_t)(sum + bytes[i]);
    }
    bytes[8] = (uint8_t)(0U - sum);
    DSD_MEMSET(bits, 0, sizeof(bits));
    for (size_t i = 0U; i < 9U; i++) {
        write_bits_u64(bits, i * 8U, bytes[i], 8U);
    }

    dmr_flco(&opts, &state, bits, 0U, &irr, 2U);

    assert_td_lc_slot_crypto_reset_metadata_retained(&state, 0U);
    assert(state.dmr_heal_valid[0] == 1U);

    // And the heal still restores the stashed crypto when the epoch reopens.
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(&state, &media_mark, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(state.dmr_fid == 0x68U);
    assert(state.dmr_so == 0x40U);
    assert(state.payload_mi == 0x123456789AULL);
    dsd_state_ext_free_all(&state);
}

static void
test_capacity_plus_rest_channel_and_call_class_are_packed_fields(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    // The talkgroup is the byte at 40..47 alone: bits 24..39 (0x1234 here) are not part of it.
    build_regular_flco(bits, 0x04U, 0x10U, 0x00U, 0x123456U, 0xA5BEEFU);
    write_bits_u64(bits, 51U, 9U, 5U);
    write_bits_u64(bits, 56U, 0xBEEFU, 16U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert(state.dmr_rest_channel == 9);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 0x56U, 0xBEEFU);

    irr = 0;
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    build_regular_flco(bits, 0x07U, 0x10U, 0x00U, 0x654321U, 0xC0DEU);
    write_bits_u64(bits, 52U, 3U, 4U);
    write_bits_u64(bits, 56U, 0xC0DEU, 16U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert(state.dmr_rest_channel == 3);
    assert_call(&state, 1U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_PRIVATE_VOICE, 0x654321U, 0xC0DEU);
    dsd_state_ext_free_all(&state);
}

// A Cap+ group voice channel user (FID 0x10, FLCO 0x04) with set bits 24..39, as linked Cap+ sites send them.
static void
build_cap_plus_group_lc(uint8_t* bits, uint32_t bits24_39, uint32_t tg, uint32_t rest_lsn, uint32_t radio) {
    DSD_MEMSET(bits, 0, 80);
    write_bits_u64(bits, 2U, 0x04U, 6U);
    write_bits_u64(bits, 8U, 0x10U, 8U);
    write_bits_u64(bits, 24U, bits24_39, 16U);
    write_bits_u64(bits, 40U, tg, 8U);
    write_bits_u64(bits, 48U, 0x7U, 3U);
    write_bits_u64(bits, 51U, rest_lsn, 5U);
    write_bits_u64(bits, 56U, radio, 16U);
}

static void
cap_plus_state_init(dsd_opts* opts, dsd_state* state, Event_History_I history[2]) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(history, 0, 2U * sizeof(history[0]));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state->event_history_s = history;
    state->currentslot = 0;
    state->dmr_rest_channel = -1;
}

// The reported fault: a talkgroup imported from RadioReference (Cap+ IDs run 1..255) never named the call, because the
// header's talkgroup was read as bits 24..47.
static void
test_capacity_plus_header_names_the_imported_talkgroup(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_tg_policy_entry row;

    cap_plus_state_init(&opts, &state, history);
    assert(dsd_tg_policy_make_exact_entry(109U, "A", "Ops 109", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0);
    assert(dsd_tg_policy_append_exact(&state, &row) == 0);

    build_cap_plus_group_lc(bits, 0x2A01U, 109U, 3U, 4321U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 109U, 4321U);
    const Event_History* staged = &history[0].Event_History_Items[0];
    assert(staged->target_id == 109U);
    assert(strcmp(staged->t_name, "Ops 109") == 0);
    dsd_state_ext_free_all(&state);
}

// Cap+ follows calls already in progress, so the embedded LC usually supplies the identity. It carries the header's
// layout, and a header and an embedded LC of one transmission must not disagree (which forks the call).
static void
test_capacity_plus_embedded_lc_matches_header_identity(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    // Late entry: the embedded LC alone names the call.
    cap_plus_state_init(&opts, &state, history);
    build_cap_plus_group_lc(bits, 0x2A01U, 214U, 5U, 0xBEEFU);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 214U, 0xBEEFU);
    assert(state.dmr_rest_channel == 5);
    dsd_state_ext_free_all(&state);

    // Header first, then the embedded LCs of the same transmission: one epoch throughout.
    cap_plus_state_init(&opts, &state, history);
    build_cap_plus_group_lc(bits, 0x2A01U, 214U, 5U, 0xBEEFU);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    const uint64_t epoch = call.epoch;
    for (int i = 0; i < 3; i++) {
        irr = 0;
        build_cap_plus_group_lc(bits, 0x2A01U, 214U, 5U, 0xBEEFU);
        dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
        assert(irr == 0);
    }
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.epoch == epoch);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 214U, 0xBEEFU);
    dsd_state_ext_free_all(&state);
}

// The rest LSN is five bits: LSN 16 is reachable, and 0 announces no rest channel rather than LSN 0.
static void
test_capacity_plus_rest_lsn_spans_sixteen_slots(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;

    cap_plus_state_init(&opts, &state, history);
    build_cap_plus_group_lc(bits, 0U, 90U, 16U, 1001U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert(state.dmr_rest_channel == 16);

    irr = 0;
    build_cap_plus_group_lc(bits, 0U, 90U, 0U, 1001U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert(state.dmr_rest_channel == 16);
    dsd_state_ext_free_all(&state);
}

// The rest LSN steers Cap+ following, so only an LC whose own check passed announces it: a voice header or terminator
// whose RS check failed, or an embedded LC whose 5-bit checksum failed, leaves the last checked rest channel standing
// even though its FEC came back clean.
static void
test_capacity_plus_rest_lsn_needs_a_checked_lc(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    static const uint8_t k_types[] = {1U, 2U, 3U};

    cap_plus_state_init(&opts, &state, history);
    build_cap_plus_group_lc(bits, 0U, 90U, 3U, 1001U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert(state.dmr_rest_channel == 3);

    for (size_t i = 0; i < sizeof k_types / sizeof k_types[0]; i++) {
        irr = 0;
        build_cap_plus_group_lc(bits, 0U, 90U, 5U, 1001U);
        dmr_flco(&opts, &state, bits, 0U, &irr, k_types[i]);
        assert(irr == 0);
        assert(state.dmr_rest_channel == 3);
    }

    irr = 0;
    build_cap_plus_group_lc(bits, 0U, 90U, 5U, 1001U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert(state.dmr_rest_channel == 5);
    dsd_state_ext_free_all(&state);
}

// ---- Capacity Plus channel-status identity: the status that sends Cap+ to a carrier names the calls on it ----

#define CAPPLUS_CC_FREQ   851000000L
#define CAPPLUS_VC_FREQ   853000000L
#define CAPPLUS_OTHER_VC  852000000L
#define CAPPLUS_T0_NS     5000000000000ULL
#define CAPPLUS_FRAME_NS  60000000ULL
#define CAPPLUS_TG_SLOT0  109U
#define CAPPLUS_TG_SLOT1  110U
#define CAPPLUS_LSN_SLOT0 3
#define CAPPLUS_LSN_SLOT1 4

static dsd_trunk_tune_result s_capplus_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
static uint64_t s_capplus_tune_request = 0U;
static uint64_t s_capplus_clock_ns = CAPPLUS_T0_NS;

static dsd_trunk_tune_result
capplus_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)state;
    (void)ted_sps;
    s_capplus_tune_request = request_id;
    opts->rtlsdr_center_freq = (uint32_t)freq;
    opts->trunk_is_tuned = 1;
    return s_capplus_tune_result;
}

static void
capplus_clock_advance(uint64_t ns) {
    s_capplus_clock_ns += ns;
    dsd_decode_clock_test_set_ns(s_capplus_clock_ns);
}

// A Cap+ site whose LSNs 3 and 4 are the two slots of the 853 MHz carrier, parked on its 851 MHz rest channel.
static void
capplus_follow_env(dsd_opts* opts, dsd_state* state, Event_History_I history[2]) {
    cap_plus_state_init(opts, state, history);
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->rtlsdr_center_freq = (uint32_t)CAPPLUS_CC_FREQ;
    state->dmr_stereo = 1;
    state->trunk_cc_freq = CAPPLUS_CC_FREQ;
    state->trunk_chan_map[1] = CAPPLUS_CC_FREQ;
    state->trunk_chan_map[2] = CAPPLUS_CC_FREQ;
    state->trunk_chan_map[CAPPLUS_LSN_SLOT0] = CAPPLUS_VC_FREQ;
    state->trunk_chan_map[CAPPLUS_LSN_SLOT1] = CAPPLUS_VC_FREQ;
    state->trunk_chan_map[5] = CAPPLUS_OTHER_VC;
    state->trunk_chan_map[6] = CAPPLUS_OTHER_VC;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    s_capplus_clock_ns = CAPPLUS_T0_NS;
    dsd_decode_clock_use_test(s_capplus_clock_ns);
    dsd_trunk_tuning_requests_reset();
    s_capplus_tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    s_capplus_tune_request = 0U;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = capplus_tune_to_freq,
        .tune_to_cc_request = capplus_tune_to_freq,
    });
    dmr_sm_init(opts, state);
}

static void
capplus_env_done(dsd_state* state) {
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_trunk_tuning_requests_reset();
    dsd_decode_clock_use_system();
    dsd_state_ext_free_all(state);
}

// Single-block channel status (FL 3, TS1 bank) with rest LSN 1 and group calls on the given LSNs (0 = none).
static void
capplus_run_status(dsd_opts* opts, dsd_state* state, int lsn_a, uint32_t tg_a, int lsn_b, uint32_t tg_b) {
    uint8_t bits[256];
    uint8_t bytes[48];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x3EU;
    bytes[1] = 0x10U;
    write_bits_u64(bits, 16U, 3U, 2U);
    write_bits_u64(bits, 19U, 1U, 5U);
    size_t pos = 32U;
    for (int lsn = 1; lsn <= 8; lsn++) {
        const uint32_t tg = (lsn == lsn_a) ? tg_a : (lsn == lsn_b) ? tg_b : 0U;
        if (tg != 0U) {
            bits[24U + (size_t)(lsn - 1)] = 1U;
            write_bits_u64(bits, pos, tg, 8U);
            pos += 8U;
        }
    }
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

// What the vocoder does on a voice frame no LC has named: open an identity-less epoch.
static void
capplus_anonymous_voice(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    const dsd_call_observation media_mark = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = slot,
        .kind = DSD_CALL_KIND_VOICE,
        .observed_m = dsd_decode_now_mono_s(),
    };
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        (void)dsd_call_state_observe(state, &media_mark, DSD_CALL_BOUNDARY_BEGIN);
        dsd_event_sync_slot(opts, state, slot);
    }
}

// One voice superframe on @p slot: the sync burst, then the frames the vocoder marks.
static void
capplus_voice_superframe(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    capplus_clock_advance(CAPPLUS_FRAME_NS);
    dmr_sm_emit_voice_sync(opts, state, slot);
    capplus_anonymous_voice(opts, state, slot);
    capplus_clock_advance(CAPPLUS_FRAME_NS);
    dmr_sm_emit_voice_sync(opts, state, slot);
}

static uint64_t
capplus_call_target(const dsd_state* state, uint8_t slot) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return UINT64_MAX;
    }
    return call.ota_target_id;
}

// The review's case: Cap+ tunes on the status into calls in progress, no LC on the carrier decodes, and the calls still
// show their talkgroups -- both slots of the carrier, by name.
static void
test_capacity_plus_status_names_calls_no_lc_named(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    dsd_tg_policy_entry row;

    capplus_follow_env(&opts, &state, history);
    assert(dsd_tg_policy_make_exact_entry(CAPPLUS_TG_SLOT0, "A", "Ops 109", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0);
    assert(dsd_tg_policy_append_exact(&state, &row) == 0);
    capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, CAPPLUS_TG_SLOT0, CAPPLUS_LSN_SLOT1, CAPPLUS_TG_SLOT1);
    assert(opts.rtlsdr_center_freq == (uint32_t)CAPPLUS_VC_FREQ);

    capplus_voice_superframe(&opts, &state, 0U);
    capplus_voice_superframe(&opts, &state, 1U);

    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.kind == DSD_CALL_KIND_GROUP_VOICE);
    assert(call.ota_target_id == CAPPLUS_TG_SLOT0);
    assert(call.channel == (uint32_t)CAPPLUS_LSN_SLOT0);
    assert(capplus_call_target(&state, 1U) == CAPPLUS_TG_SLOT1);
    const Event_History* staged = &history[0].Event_History_Items[0];
    assert(staged->target_id == CAPPLUS_TG_SLOT0);
    assert(strcmp(staged->t_name, "Ops 109") == 0);
    capplus_env_done(&state);
}

static void
assert_call_channel(const dsd_state* state, uint8_t slot, uint32_t channel, uint8_t kind) {
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.channel == channel && call.channel_kind == kind);
}

// The row a slot's call stages carries the call's channel.
static void
assert_staged_row_channel(dsd_opts* opts, dsd_state* state, const Event_History_I history[2], uint8_t slot,
                          uint32_t channel) {
    dsd_event_sync_slot(opts, state, slot);
    assert(history[slot].Event_History_Items[0].channel == channel);
}

// A Capacity Plus seed names each slot's call with its own LSN, of kind LSN, and the calls' rows carry it.
static void
test_capplus_seed_lsn_kind(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];

    capplus_follow_env(&opts, &state, history);
    capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, CAPPLUS_TG_SLOT0, CAPPLUS_LSN_SLOT1, CAPPLUS_TG_SLOT1);
    capplus_voice_superframe(&opts, &state, 0U);
    capplus_voice_superframe(&opts, &state, 1U);
    assert_call_channel(&state, 0U, (uint32_t)CAPPLUS_LSN_SLOT0, DSD_CALL_CHANNEL_LSN);
    assert_call_channel(&state, 1U, (uint32_t)CAPPLUS_LSN_SLOT1, DSD_CALL_CHANNEL_LSN);
    assert_staged_row_channel(&opts, &state, history, 0U, (uint32_t)CAPPLUS_LSN_SLOT0);
    assert_staged_row_channel(&opts, &state, history, 1U, (uint32_t)CAPPLUS_LSN_SLOT1);
    capplus_env_done(&state);
}

// A CSBK heard on TS1 inside the DSD_CRC_* scope @p crc_flags (a RAS-accepted burst under -F: DSD_CRC_RAS_UNVERIFIED).
static void
run_csbk_in_scope(dsd_opts* opts, dsd_state* state, uint8_t* bits, uint8_t* bytes, uint8_t crc_flags) {
    state->currentslot = 0;
    const uint8_t saved = state->event_crc_invalid[0];
    state->event_crc_invalid[0] = crc_flags;
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
    state->event_crc_invalid[0] = saved;
}

// A Hytera XPT site status (bank 0) with group calls @p tg_a on LSN 3 (TS1) and @p tg_b on LSN 4 (TS2), heard in the
// CRC scope @p crc_flags.
static void
xpt_run_status(dsd_opts* opts, dsd_state* state, uint8_t tg_a, uint8_t tg_b, uint8_t crc_flags) {
    uint8_t bits[256];
    uint8_t bytes[48];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x0AU;
    bytes[1] = 0x68U;
    write_bits_u64(bits, 20U + 4U, tg_a != 0U ? 3U : 0U, 2U);
    write_bits_u64(bits, 20U + 6U, tg_b != 0U ? 3U : 0U, 2U);
    write_bits_u64(bits, 32U + 16U, tg_a, 8U);
    write_bits_u64(bits, 32U + 24U, tg_b, 8U);
    state->last_vc_sync_time = 0;
    run_csbk_in_scope(opts, state, bits, bytes, crc_flags);
}

// A checked group voice LC header for @p tg from @p radio on @p slot.
static void
run_group_lc(dsd_opts* opts, dsd_state* state, uint8_t slot, uint32_t tg, uint32_t radio) {
    uint8_t bits[80];
    uint32_t irr = 0;
    state->currentslot = slot;
    build_regular_flco(bits, 0x00U, 0x00U, 0U, tg, radio);
    dmr_flco(opts, state, bits, 1U, &irr, 1U);
    assert(irr == 0);
}

// Two group calls on one XPT repeater (LSN 3 on TS1, followed; LSN 4 on TS2): each call, its slot's record and its row
// carry its own LSN, whether the status named the companion slot before its voice LC or after it. The LSN keeps the
// provenance of the status that named it: a RAS-accepted status under -F marks the companion's row [RAS] even though
// its checked LC named the call.
static void
test_xpt_companion_slot_lsn_rows(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];

    for (int variant = 0; variant < 4; variant++) {
        const int status_first = (variant & 1) == 0;
        const uint8_t status_crc = (variant & 2) != 0 ? (uint8_t)DSD_CRC_RAS_UNVERIFIED : 0U;
        capplus_follow_env(&opts, &state, history);
        opts.audio_in_type = AUDIO_IN_RTL;
        xpt_run_status(&opts, &state, 77U, 88U, 0U);
        dmr_sm_ctx_t* sm = dmr_sm_get_ctx();
        assert(opts.rtlsdr_center_freq == (uint32_t)CAPPLUS_VC_FREQ && sm->vc_slot == 0);
        capplus_voice_superframe(&opts, &state, 0U);
        assert_call_channel(&state, 0U, 3U, DSD_CALL_CHANNEL_LSN);
        if (status_first) {
            xpt_run_status(&opts, &state, 77U, 88U, status_crc);
        }
        capplus_clock_advance(CAPPLUS_FRAME_NS);
        run_group_lc(&opts, &state, 1U, 88U, 4321U);
        if (!status_first) {
            assert(sm->slots[1].channel == 0 && sm->slots[1].channel_kind == DSD_CALL_CHANNEL_NONE);
            xpt_run_status(&opts, &state, 77U, 88U, status_crc);
        }
        capplus_voice_superframe(&opts, &state, 1U);
        assert_call(&state, 1U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 88U, 4321U);
        assert_call_channel(&state, 1U, 4U, DSD_CALL_CHANNEL_LSN);
        assert(sm->slots[0].channel == 3 && sm->slots[0].channel_kind == DSD_CALL_CHANNEL_LSN);
        assert(sm->slots[1].channel == 4 && sm->slots[1].channel_kind == DSD_CALL_CHANNEL_LSN);
        assert(sm->slots[1].channel_crc_flags == status_crc);
        assert_staged_row_channel(&opts, &state, history, 0U, 3U);
        assert_staged_row_channel(&opts, &state, history, 1U, 4U);
        assert(history[1].Event_History_Items[0].crc_invalid == status_crc);
        capplus_env_done(&state);
    }
}

// A Connect Plus voice grant (CSBK 0x03, FID 0x06) for group @p tg from @p src on repeater @p lcn, timeslot @p slot.
static void
run_con_plus_grant(dsd_opts* opts, dsd_state* state, uint32_t src, uint32_t tg, uint8_t lcn, uint8_t slot) {
    uint8_t bits[256];
    uint8_t bytes[48];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x03U;
    bytes[1] = 0x06U;
    for (int i = 0; i < 3; i++) {
        bytes[2 + i] = (uint8_t)(src >> (16 - (i * 8)));
        bytes[5 + i] = (uint8_t)(tg >> (16 - (i * 8)));
    }
    bytes[8] = (uint8_t)(((lcn & 0x0FU) << 4U) | ((slot & 1U) << 3U));
    bytes[9] = 2U; // group call
    bytes_to_bits(bits, bytes, 12U);
    state->last_vc_sync_time = 0;
    run_csbk_in_scope(opts, state, bits, bytes, 0U);
}

// A Tier III LPCN names the physical channel, both timeslots (TS 102 361-4 §7.1.1.1.1.1.1), and a Connect Plus LCN the
// repeater: the companion slot's call is on the followed grant's channel too. Its call and row take it with the grant's
// provenance (a RAS-accepted Tier III grant under -F marks the companion's row [RAS]).
static void
test_carrier_wide_companion_channel_rows(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];

    for (int variant = 0; variant < 3; variant++) {
        const int con_plus = variant == 2;
        const uint8_t grant_crc = variant == 1 ? (uint8_t)DSD_CRC_RAS_UNVERIFIED : 0U;
        const uint8_t kind = con_plus ? (uint8_t)DSD_CALL_CHANNEL_LCN : (uint8_t)DSD_CALL_CHANNEL_LPCN;
        capplus_follow_env(&opts, &state, history);
        if (con_plus) {
            run_con_plus_grant(&opts, &state, 4321U, 109U, 3U, 0U);
        } else {
            uint8_t bits[256];
            uint8_t bytes[48];
            build_group_voice_grant_csbk(bits, bytes, 3U, 109U, 4321U);
            run_csbk_in_scope(&opts, &state, bits, bytes, grant_crc);
        }
        assert(opts.rtlsdr_center_freq == (uint32_t)CAPPLUS_VC_FREQ && dmr_sm_get_ctx()->vc_slot == 0);
        capplus_voice_superframe(&opts, &state, 0U);
        assert_call_channel(&state, 0U, 3U, kind);
        capplus_clock_advance(CAPPLUS_FRAME_NS);
        run_group_lc(&opts, &state, 1U, 110U, 5555U);
        capplus_voice_superframe(&opts, &state, 1U);
        assert_call(&state, 1U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 110U, 5555U);
        assert_call_channel(&state, 1U, 3U, kind);
        assert_staged_row_channel(&opts, &state, history, 1U, 3U);
        assert(history[1].Event_History_Items[0].crc_invalid == grant_crc);
        capplus_env_done(&state);
    }
}

// Parked on the rest channel, an anonymous resident call plays on its TS2 (LSN 2). A status naming that LSN's group is
// followed in place (the receiver stays on the carrier, so the call goes on): its seed names the call already on the
// air, which nothing named yet, in its own epoch.
static void
test_capacity_plus_status_seed_names_adopted_resident_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];

    capplus_follow_env(&opts, &state, history);
    capplus_voice_superframe(&opts, &state, 1U);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 1U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.ota_target_id == 0U);
    const uint64_t epoch = call.epoch;

    capplus_clock_advance(CAPPLUS_FRAME_NS);
    capplus_run_status(&opts, &state, 2, CAPPLUS_TG_SLOT1, 0, 0U);
    assert(opts.rtlsdr_center_freq == (uint32_t)CAPPLUS_CC_FREQ);
    assert(dmr_sm_get_ctx()->state == DMR_SM_TUNED && dmr_sm_get_ctx()->vc_freq_hz == CAPPLUS_CC_FREQ);
    capplus_voice_superframe(&opts, &state, 1U);
    assert(dsd_call_state_get(&state, 1U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch == epoch);
    assert(call.ota_target_id == CAPPLUS_TG_SLOT1);
    capplus_env_done(&state);
}

// A voice LC's identity always wins: the seed names only a call no LC has.
static void
test_capacity_plus_status_seed_yields_to_lc_identity(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;

    capplus_follow_env(&opts, &state, history);
    capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, CAPPLUS_TG_SLOT0, CAPPLUS_LSN_SLOT1, CAPPLUS_TG_SLOT1);
    capplus_clock_advance(CAPPLUS_FRAME_NS);
    state.currentslot = 0;
    build_cap_plus_group_lc(bits, 0U, 214U, 1U, 4321U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);

    capplus_voice_superframe(&opts, &state, 0U);
    capplus_voice_superframe(&opts, &state, 1U);
    assert_call(&state, 0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 214U, 4321U);
    assert(capplus_call_target(&state, 1U) == CAPPLUS_TG_SLOT1); // control: the other slot is seeded
    capplus_env_done(&state);
}

// A seed belongs to the tune that armed it and the call the status named; once either is gone it names nothing. Each
// case keeps slot 1 as the control that the same status does name its call.
static void
test_capacity_plus_status_seed_expires_with_its_carrier(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;

    for (int scenario = 0; scenario < 5; scenario++) {
        capplus_follow_env(&opts, &state, history);
        capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, CAPPLUS_TG_SLOT0, CAPPLUS_LSN_SLOT1, CAPPLUS_TG_SLOT1);
        capplus_voice_superframe(&opts, &state, 1U);
        assert(capplus_call_target(&state, 1U) == CAPPLUS_TG_SLOT1);

        switch (scenario) {
            case 0: // a later tune moved the receiver (trunk scan, the DMR SM, a return to rest)
                dsd_trunk_tuning_generation_advance();
                break;
            case 1: // an operator retune: no tuning generation, only the receiver frequency moves
                opts.rtlsdr_center_freq = (uint32_t)CAPPLUS_OTHER_VC;
                break;
            case 2: // no voice within the window
                capplus_clock_advance((uint64_t)((DMR_CAPPLUS_SEED_WINDOW_S + 0.2) * 1e9));
                break;
            case 3: // the call ended (terminator) before its voice was heard here
                state.currentslot = 0;
                irr = 0;
                build_cap_plus_group_lc(bits, 0U, CAPPLUS_TG_SLOT0, 1U, 4321U);
                write_bits_u64(bits, 2U, 0x00U, 6U);
                write_bits_u64(bits, 8U, 0x00U, 8U);
                dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
                break;
            default: // a later status, heard while voice runs, shows the LSN carrying another group
                state.last_vc_sync_time = dsd_decode_time();
                capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, 77U, CAPPLUS_LSN_SLOT1, CAPPLUS_TG_SLOT1);
                break;
        }
        capplus_voice_superframe(&opts, &state, 0U);
        assert(capplus_call_target(&state, 0U) == 0U);
        capplus_env_done(&state);
    }
}

// A follow tune accepted as PENDING: the seed waits for that tune to complete, then names the call.
static void
test_capacity_plus_status_seed_waits_for_pending_tune(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];

    capplus_follow_env(&opts, &state, history);
    s_capplus_tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, CAPPLUS_TG_SLOT0, 0, 0U);
    assert(s_capplus_tune_request != 0U);
    capplus_voice_superframe(&opts, &state, 0U);
    assert(capplus_call_target(&state, 0U) == 0U);

    dsd_trunk_tuning_request_publish(s_capplus_tune_request, DSD_TRUNK_TUNE_RESULT_OK);
    capplus_voice_superframe(&opts, &state, 0U);
    assert(capplus_call_target(&state, 0U) == CAPPLUS_TG_SLOT0);
    capplus_env_done(&state);
}

// The status is only as trustworthy as its weakest fragment: a RAS-accepted initial block marks the call it names.
static void
test_capacity_plus_status_seed_carries_fragment_provenance(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[256];
    uint8_t bytes[48];

    capplus_follow_env(&opts, &state, history);
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x3EU;
    bytes[1] = 0x10U;
    write_bits_u64(bits, 16U, 2U, 2U); // initial block
    write_bits_u64(bits, 19U, 1U, 5U);
    bits[24U + (size_t)(CAPPLUS_LSN_SLOT0 - 1)] = 1U;
    write_bits_u64(bits, 32U, CAPPLUS_TG_SLOT0, 8U);
    state.event_crc_invalid[0] = DSD_CRC_RAS_UNVERIFIED;
    dmr_cspdu(&opts, &state, bits, bytes, 1U, 0U);
    state.event_crc_invalid[0] = 0U;

    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_u64(bits, 16U, 1U, 2U); // final block, CRC clean
    write_bits_u64(bits, 19U, 1U, 5U);
    dmr_cspdu(&opts, &state, bits, bytes, 1U, 0U);

    capplus_voice_superframe(&opts, &state, 0U);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.ota_target_id == CAPPLUS_TG_SLOT0);
    assert((call.crc_invalid & DSD_CRC_RAS_UNVERIFIED) != 0U);
    capplus_env_done(&state);
}

// A verified Cap+ terminator still teaches the rest channel, and it ends the call without opening another.
static void
test_capacity_plus_terminator_reports_rest_lsn_and_ends_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    cap_plus_state_init(&opts, &state, history);
    build_cap_plus_group_lc(bits, 0x2A01U, 109U, 3U, 4321U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    const uint64_t epoch = call.epoch;

    irr = 0;
    build_cap_plus_group_lc(bits, 0x2A01U, 109U, 16U, 4321U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert(state.dmr_rest_channel == 16);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.epoch == epoch);
    assert(call.phase == DSD_CALL_PHASE_ENDED);
    assert(call.ota_target_id == 109U);
    dsd_state_ext_free_all(&state);
}

static dsd_trunk_tune_result
capplus_return_to_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)request_id;
    opts->rtlsdr_center_freq = (uint32_t)state->trunk_cc_freq;
    opts->trunk_is_tuned = 0;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

// A call a Cap+ status followed releases to the rest channel announced last. A voice LC on the followed carrier that
// failed its check and names another rest channel (LSN 5, 852 MHz) must not move that release; a checked one does.
static void
test_capacity_plus_release_takes_rest_only_from_a_checked_lc(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    static const uint8_t k_types[] = {1U, 3U};

    for (uint32_t checked = 0U; checked < 2U; checked++) {
        for (size_t i = 0; i < sizeof k_types / sizeof k_types[0]; i++) {
            uint32_t irr = 0;
            capplus_follow_env(&opts, &state, history);
            opts.frame_dmr = 1; // the machine's ticks run for a DMR session
            dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
                .tune_to_freq_request = capplus_tune_to_freq,
                .tune_to_cc_request = capplus_tune_to_freq,
                .return_to_cc_request = capplus_return_to_cc,
            });
            capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, CAPPLUS_TG_SLOT0, 0, 0U);
            dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
            assert(opts.rtlsdr_center_freq == (uint32_t)CAPPLUS_VC_FREQ && dmr->state == DMR_SM_TUNED);
            assert(state.dmr_rest_channel == 1);

            state.currentslot = 0;
            build_cap_plus_group_lc(bits, 0U, CAPPLUS_TG_SLOT0, 5U, 4321U);
            dmr_flco(&opts, &state, bits, checked, &irr, k_types[i]);
            assert(irr == 0);
            assert(state.dmr_rest_channel == (checked ? 5 : 1));

            dmr->t_tune_m -= dmr->grant_timeout_s + 0.5;
            dmr_sm_tick_ctx(dmr, &opts, &state);
            assert(dmr->state != DMR_SM_TUNED);
            assert(opts.rtlsdr_center_freq == (uint32_t)(checked ? CAPPLUS_OTHER_VC : CAPPLUS_CC_FREQ));
            capplus_env_done(&state);
        }
    }
}

// Issue #637: a caller that abandons the followed carrier (the scan's visit cap, an operator's advance) keeps where the
// release would have returned: the rest channel a checked voice LC named last, not the one the status named.
static void
test_capacity_plus_abandon_keeps_the_rest_channel(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    capplus_follow_env(&opts, &state, history);
    opts.frame_dmr = 1;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = capplus_tune_to_freq,
        .tune_to_cc_request = capplus_tune_to_freq,
        .return_to_cc_request = capplus_return_to_cc,
    });
    capplus_run_status(&opts, &state, CAPPLUS_LSN_SLOT0, CAPPLUS_TG_SLOT0, 0, 0U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    assert(dmr->state == DMR_SM_TUNED && state.dmr_rest_channel == 1);
    state.currentslot = 0;
    build_cap_plus_group_lc(bits, 0U, CAPPLUS_TG_SLOT0, 5U, 4321U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0 && state.dmr_rest_channel == 5);
    const uint32_t tuned = opts.rtlsdr_center_freq;
    dmr_sm_abandon_carrier(dmr, &opts, &state, "scan-visit-limit");
    assert(dmr->state == DMR_SM_ON_CC && opts.trunk_is_tuned == 0);
    assert(opts.rtlsdr_center_freq == tuned); /* the caller owns the tuner */
    assert(state.trunk_cc_freq == CAPPLUS_OTHER_VC);
    capplus_env_done(&state);
}

// A Hytera XPT LC names the site XPT, which changes how later LCs and data headers are read, and its free channel;
// one that failed its check does neither.
static void
test_hytera_xpt_alert_needs_a_checked_lc(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    static const uint8_t k_types[] = {1U, 3U};

    for (size_t i = 0; i < sizeof k_types / sizeof k_types[0]; i++) {
        uint32_t irr = 0;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = 0;
        build_regular_flco(bits, 0x09U, 0x68U, 0x00U, 0U, 0U);
        write_bits_u64(bits, 24U, 6U, 4U);
        dmr_flco(&opts, &state, bits, 0U, &irr, k_types[i]);
        assert(irr == 0);
        assert(state.dmr_branding[0] == '\0');
        assert(state.dmr_branding_sub[0] == '\0');
        assert(state.dmr_site_parms[0] == '\0');
        dsd_state_ext_free_all(&state);
    }
}

// The LC's FID names the vendor (dmr_mfid), which the DMR status line shows as the site's branding ("Hytera"): a voice
// LC that failed its check names none.
static void
test_vendor_id_needs_a_checked_lc(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    static const uint8_t k_types[] = {1U, 2U, 3U};

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.dmr_mfid = -1;
    for (size_t i = 0; i < sizeof k_types / sizeof k_types[0]; i++) {
        uint32_t irr = 0;
        build_regular_flco(bits, 0x00U, 0x68U, 0x00U, 1001U, 2002U);
        dmr_flco(&opts, &state, bits, 0U, &irr, k_types[i]);
        assert(irr == 0);
        assert(state.dmr_mfid == -1);
    }

    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x68U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert(state.dmr_mfid == 0x68);
    dsd_state_ext_free_all(&state);
}

static void
test_hytera_xpt_alert_records_free_lcn_and_targets(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    build_regular_flco(bits, 0x09U, 0x68U, 0x00U, 0U, 0U);
    bits[1] = 1U;
    write_bits_u64(bits, 16U, 4U, 4U);
    write_bits_u64(bits, 24U, 6U, 4U);
    write_bits_u64(bits, 28U, 2U, 4U);
    write_bits_u64(bits, 32U, 0x00FEU, 16U);
    write_bits_u64(bits, 56U, 0xCAFEU, 16U);

    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    assert(irr == 0);
    assert(strcmp(state.dmr_branding, "  Hytera") == 0);
    assert(strcmp(state.dmr_branding_sub, "XPT ") == 0);
    assert(strcmp(state.dmr_site_parms, "Free LCN - 6 ") == 0);
    assert_no_active_call(&state, 0U);
}

static void
test_cach_single_fragment_throttle_and_reject_paths(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slc[17];
    uint8_t cach[25];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    build_slc17(slc, 0x1U, 0x8U, 0x0U);
    build_cach_fragment(cach, 0U, slc);

    assert(dmr_cach(&opts, &state, cach) == 0U);
    assert(state.slco_sfrag_last[0] != 0);
    time_t first_seen = state.slco_sfrag_last[0];

    assert(dmr_cach(&opts, &state, cach) == 0U);
    assert(state.slco_sfrag_last[0] == first_seen);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    build_slc17(slc, 0x1U, 0x8U, 0x0U);
    slc[0] ^= 1U;
    slc[1] ^= 1U;
    slc[2] ^= 1U;
    build_cach_fragment(cach, 0U, slc);

    assert(dmr_cach(&opts, &state, cach) == 1U);
    assert(state.slco_sfrag_last[1] == 0);
}

static void
test_cach_single_fragment_labels_cover_known_and_reserved_codes(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slc[17];
    uint8_t cach[25];
    char out[2048];

    const uint8_t cases[] = {0x0U, 0x2U, 0x3U, 0x8U, 0x9U, 0xAU, 0xEU};
    const char* labels[] = {"SLCO NULL",       "SLC C_SYS_PARMS",           "SLC P_SYS_PARMS",
                            "SLCO Hytera XPT", "SLCO Connect Plus Traffic", "SLCO Connect Plus Control",
                            "OPC=0xE"};

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = 0;
        build_slc17(slc, cases[i], 0x8U, 0xDU);
        build_cach_fragment(cach, 0U, slc);

        dsd_test_capture_stderr cap;
        assert(dsd_test_capture_stderr_begin(&cap, "dmr_cach_single_labels") == 0);
        assert(dmr_cach(&opts, &state, cach) == 0U);
        assert(dsd_test_capture_stderr_end(&cap) == 0);
        assert(read_file_to_buffer(cap.path, out, sizeof(out)) == 0);
        (void)remove(cap.path);
        assert(strstr(out, labels[i]) != NULL);
    }
}

// A decode instant far from any platform clock reading (1e9 s), so a window that read the platform
// clock instead of the decode clock could not land on the expected side of its boundary.
#define DMR_FLCO_TEST_DECODE_T0_NS 1000000000000000000ULL
#define DMR_FLCO_TEST_DECODE_T0_S  1000000000

static size_t
count_occurrences(const char* haystack, const char* needle) {
    size_t count = 0U;
    const size_t len = strlen(needle);
    for (const char* p = strstr(haystack, needle); p != NULL; p = strstr(p + len, needle)) {
        count++;
    }
    return count;
}

// The single-fragment SLCO print is throttled to one line per slot per decode second: two
// fragments at T print one line, and two more at T + 1 s print the second.
static void
test_cach_single_fragment_throttle_runs_on_the_decode_clock(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slc[17];
    uint8_t cach[25];
    char out[4096];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    build_slc17(slc, 0x1U, 0x8U, 0x0U);
    build_cach_fragment(cach, 0U, slc);

    dsd_decode_clock_use_test(DMR_FLCO_TEST_DECODE_T0_NS);
    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_cach_single_throttle") == 0);
    assert(dmr_cach(&opts, &state, cach) == 0U);
    assert(dmr_cach(&opts, &state, cach) == 0U);
    dsd_decode_clock_test_set_ns(DMR_FLCO_TEST_DECODE_T0_NS + 1000000000ULL);
    assert(dmr_cach(&opts, &state, cach) == 0U);
    assert(dmr_cach(&opts, &state, cach) == 0U);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, sizeof(out)) == 0);
    dsd_decode_clock_use_system();

    assert(count_occurrences(out, "SLC Activity (single)") == 2U);
    assert(state.slco_sfrag_last[0] == (time_t)DMR_FLCO_TEST_DECODE_T0_S + 1);
}

// The voice LC header repeat window (2 s) reads decode time: a same-identity header 1.9 s after
// the call started continues its epoch, and one 2.1 s after it opens the next transmission's.
// The call is seeded with an explicit start instant, so the window alone is measured.
static void
test_header_repeat_window_runs_on_the_decode_clock(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    dsd_decode_clock_use_test(DMR_FLCO_TEST_DECODE_T0_NS);
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1001U,
        .policy_target_id = 1001U,
        .ota_source_id = 2002U,
        .observed_m = dsd_decode_now_mono_s(),
    };
    assert(dsd_call_state_observe(&state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    const uint64_t epoch = call.epoch;

    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dsd_decode_clock_test_set_ns(DMR_FLCO_TEST_DECODE_T0_NS + 1900000000ULL);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch == epoch);

    irr = 0;
    dsd_decode_clock_test_set_ns(DMR_FLCO_TEST_DECODE_T0_NS + 2100000000ULL);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch != epoch);
    dsd_decode_clock_use_system();
    dsd_state_ext_free_all(&state);
}

static void
test_cach_completed_fragment_crc_error_reports_voice_payload_context(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36];
    uint8_t cach[4][25];
    char out[2048];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    opts.payload = 1;
    state.currentslot = 0;
    state.dmrburstL = 16;
    write_bits_u64(slco, 0U, 0x1U, 4U);
    write_bits_u64(slco, 4U, 0xCU, 4U);
    write_bits_u64(slco, 8U, 0xFU, 4U);
    build_completed_slco_cach_without_crc_fixup(cach, slco);

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_cach_crc_error") == 0);
    assert(cach_voice_burst(&opts, &state, cach[0]) == 0U);
    assert(cach_voice_burst(&opts, &state, cach[1]) == 0U);
    assert(cach_voice_burst(&opts, &state, cach[2]) == 0U);
    assert(cach_voice_burst(&opts, &state, cach[3]) == 0U);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(read_file_to_buffer(cap.path, out, sizeof(out)) == 0);
    (void)remove(cap.path);
    assert(strstr(out, "SLCO CRC ERR") != NULL);
}

/* A short LC has two continuations: a third one after them joins nothing and clears what was held. */
static void
test_cach_fragment_counter_overflow_resets_fragments(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slc[17];
    uint8_t cach[25];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    build_slc17(slc, 0x0U, 0x0U, 0x0U);

    build_cach_fragment(cach, 1U, slc);
    assert(cach_burst(&opts, &state, cach) == 0U);
    assert(state.dmr_cach_counter == 1);

    build_cach_fragment(cach, 3U, slc);
    assert(cach_burst(&opts, &state, cach) == 0U);
    assert(state.dmr_cach_counter == 2);
    assert(cach_burst(&opts, &state, cach) == 0U);
    assert(state.dmr_cach_counter == 3);
    assert(cach_burst(&opts, &state, cach) == 1U);
    assert(state.dmr_cach_counter == 0);
    assert(state.dmr_cach_fragment[0][0] == 1U);
}

static void
test_encrypted_flco_lockout_inserts_policy_and_event_history(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_tg_policy_lookup lookup;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    assert(irr == 0);
    // The lockout lives in the session ledger and never aliases the user's
    // talkgroup policy table.
    assert(dsd_tg_policy_lookup_id(&state, 1234U, &lookup) == 0);
    assert(lookup.match == DSD_TG_POLICY_MATCH_NONE);
    assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));
    dsd_enc_lockout_entry ledger_entry;
    assert(dsd_enc_lockout_lookup(&state, 1234U, 1, &ledger_entry) == 1);
    // The privacy type never resolved (service-option bit only), so the entry
    // must carry the unknown sentinel, not ALGID 0 (which reads as clear).
    assert(ledger_entry.algid == DSD_ENC_LOCKOUT_ALGID_UNKNOWN);
    assert(strstr(history[0].Event_History_Items[0].internal_str, "Target: 1234; has been locked out;") != NULL);
    dsd_state_ext_free_all(&state);
}

static void
test_encrypted_flco_lockout_return_keeps_canonical_calls_ended(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0U;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    opts.trunk_is_tuned = 1;
    state.currentslot = 0;
    state.trunk_cc_freq = 851250000L;
    state.trunk_vc_freq[0] = 852000000L;
    state.trunk_vc_freq[1] = 852000000L;
    state.dmrburstL = 16;
    state.dmrburstR = 9;
    seed_voice_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 1234U, 5678U);
    // The companion slot's call already ended: a companion whose canonical
    // epoch is still ACTIVE now blocks the forced release (covered by the
    // preserves-active-companion matrix below).
    seed_voice_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 4321U, 8765U);
    assert(dsd_call_state_end(&state, 1U, 0.0) > 0);

    dmr_sm_init(&opts, &state);
    dmr_sm_get_ctx()->state = DMR_SM_TUNED;
    s_return_to_cc_calls = 0;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .return_to_cc_request = capture_return_to_cc_ending_calls,
    });

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});

    assert(irr == 0U);
    assert(s_return_to_cc_calls == 1);
    assert(opts.trunk_is_tuned == 0);
    assert_call(&state, 0U, DSD_CALL_PHASE_ENDED, DSD_CALL_KIND_GROUP_VOICE, 1234U, 5678U);
    assert_call(&state, 1U, DSD_CALL_PHASE_ENDED, DSD_CALL_KIND_GROUP_VOICE, 4321U, 8765U);
    dsd_state_ext_free_all(&state);
}

// The P_CLEAR the lockout synthesizes to release the channel carries FID 0xFF and passes as CRC-checked, but nothing in
// it was received: it still releases the channel, and names nothing in the received identity record, where the vendor a
// checked message noted stays.
static void
test_encrypted_flco_lockout_release_names_no_identity(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0U;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    opts.trunk_is_tuned = 1;
    state.currentslot = 0;
    state.trunk_cc_freq = 851250000L;
    state.trunk_vc_freq[0] = 852000000L;
    state.trunk_vc_freq[1] = 852000000L;
    state.dmrburstL = 16;
    state.dmrburstR = 9;
    dsd_rxid_note_access(&state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 3U);
    dsd_rxid_note_dmr_vendor(&state, 0x68U);
    const dsd_received_identity before = state.rx_id;

    dmr_sm_init(&opts, &state);
    dmr_sm_get_ctx()->state = DMR_SM_TUNED;
    s_return_to_cc_calls = 0;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .return_to_cc_request = capture_return_to_cc_ending_calls,
    });

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});

    assert(irr == 0U);
    assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));
    assert(s_return_to_cc_calls == 1);
    assert(opts.trunk_is_tuned == 0);
    assert(state.rx_id.dmr_vendor == 0x68U);
    assert(state.rx_id.valid == before.valid && state.rx_id.fresh == before.fresh && state.rx_id.epoch == before.epoch);
    assert(state.rx_id.access == 3U && state.rx_id.family == (uint8_t)DSD_RXID_FAMILY_DMR);
    dsd_state_ext_free_all(&state);
}

// The lockout's stay-or-release decision must read the companion's canonical
// call state, not its burst hint: a clear call keeps the canonical epoch
// ACTIVE while the hint walks through PI (0), VLC (1), TLC (2), DATA (6),
// IDLE (9), NULL (15), VOICE (16) and the ERR init value (17), and the action
// retries on every corroborated LC, so any hint misread as "no call" would
// synthesize a P_CLEAR that tears the clear companion call down.
static void
test_encrypted_flco_lockout_preserves_active_companion_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const unsigned int companion_hints[] = {0U, 1U, 2U, 6U, 9U, 15U, 16U, 17U};
    uint8_t bits[80];

    for (int eslot = 0; eslot < 2; eslot++) {
        for (size_t h = 0; h < sizeof(companion_hints) / sizeof(companion_hints[0]); h++) {
            const int other = eslot ^ 1;
            uint32_t irr = 0U;

            DSD_MEMSET(&opts, 0, sizeof(opts));
            DSD_MEMSET(&state, 0, sizeof(state));
            DSD_MEMSET(history, 0, sizeof(history));
            init_event_history(&history[0], 0, 1);
            init_event_history(&history[1], 0, 1);
            state.event_history_s = history;
            opts.trunk_enable = 1;
            opts.trunk_tune_enc_calls = 0;
            opts.trunk_is_tuned = 1;
            state.dmr_stereo = 1;
            state.currentslot = eslot;
            state.trunk_cc_freq = 851250000L;
            state.trunk_vc_freq[0] = 852000000L;
            state.trunk_vc_freq[1] = 852000000L;
            if (eslot == 0) {
                state.dmrburstL = 16;
                state.dmrburstR = companion_hints[h];
            } else {
                state.dmrburstR = 16;
                state.dmrburstL = companion_hints[h];
            }
            seed_voice_call(&state, (uint8_t)eslot, DSD_CALL_KIND_GROUP_VOICE, 1234U, 5678U);
            seed_voice_call(&state, (uint8_t)other, DSD_CALL_KIND_GROUP_VOICE, 4321U, 8765U);

            dmr_sm_init(&opts, &state);
            dmr_sm_get_ctx()->state = DMR_SM_TUNED;
            s_return_to_cc_calls = 0;
            dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
                .return_to_cc_request = capture_return_to_cc_ending_calls,
            });

            build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
            dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
            dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});

            assert(irr == 0U);
            // The lockout still arms the session ledger...
            assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));
            // ...but the channel is retained for the companion's clear call.
            assert(s_return_to_cc_calls == 0);
            assert(opts.trunk_is_tuned == 1);
            assert_call(&state, (uint8_t)other, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 4321U, 8765U);
            dsd_state_ext_free_all(&state);
        }
    }
}

static void
test_encrypted_flco_allowed_tuning_skips_lockout_policy(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_tg_policy_lookup lookup;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 1;
    state.currentslot = 0;

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 4321U, 8765U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    assert(irr == 0);
    assert(dsd_tg_policy_lookup_id(&state, 4321U, &lookup) == 0);
    assert(lookup.match == DSD_TG_POLICY_MATCH_NONE);
    assert(!dsd_enc_lockout_lookup(&state, 4321U, 1, NULL));
    assert(history[0].Event_History_Items[0].internal_str[0] == '\0');
    dsd_state_ext_free_all(&state);
}

// The embedded LC's 5-bit checksum passes a miscorrected payload roughly one time in 32, so a
// lone embedded observation of the privacy bit classifies only tentatively: the slot mutes,
// but the session-permanent blocking entry and the forced release wait for the matching repeat
// one superframe (~360 ms) later.
static void
test_embedded_lc_enc_requires_corroboration_for_lockout(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_tg_policy_lookup lookup;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert((state.dmr_so & 0x40U) != 0U);
    assert(!dsd_enc_lockout_lookup(&state, 1234U, 1, NULL));

    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));
    assert(dsd_tg_policy_lookup_id(&state, 1234U, &lookup) == 0);
    assert(lookup.match == DSD_TG_POLICY_MATCH_NONE);
    dsd_state_ext_free_all(&state);
}

// The ledger is suspended -- not erased -- while the user follows encrypted calls, so clear
// voice observed in follow mode must leave existing entries alone. Erasing them there would
// make a temporary toggle cost a fresh classification probe per target once lockout returns.
static void
test_clear_voice_in_follow_mode_keeps_lockout_entry(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;

    // Arm the entry under lockout policy (corroborated encrypted embedded LCs).
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));

    // Follow encrypted calls: corroborated clear voice must not erase the entry.
    opts.trunk_tune_enc_calls = 1;
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(dmr_enc_class_established_clear(&state, 0U));
    assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));

    // Back under lockout policy the same clear evidence releases it.
    opts.trunk_tune_enc_calls = 0;
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(!dsd_enc_lockout_lookup(&state, 1234U, 1, NULL));
    dsd_state_ext_free_all(&state);
}

// A CRC-verified voice LC header established the call clear; one contradicting embedded LC --
// the exact shape a miscorrected BPTC payload takes -- must not mute the audio, demote the
// published classification, or arm the lockout. A corroborated contradiction is a real
// mid-call change and does all three.
static void
test_lone_contradicting_emb_does_not_flap_established_clear(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;
    dsd_call_snapshot call;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;

    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0);
    assert((state.dmr_so & 0x40U) == 0U);

    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert((state.dmr_so & 0x40U) == 0U);
    assert(!dsd_enc_lockout_lookup(&state, 1234U, 1, NULL));
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.crypto == DSD_CALL_CRYPTO_CLEAR);
    assert(call.audio_permitted == 1U);

    // The repeat corroborates: the classification flips and the lockout acts.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert((state.dmr_so & 0x40U) != 0U);
    assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));
    dsd_state_ext_free_all(&state);
}

// A terminator's privacy bit describes a transmission that already ended; it may print, but it
// must not block the talkgroup or force a release for whatever follows on the channel.
static void
test_terminator_privacy_bit_does_not_lock_out(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);
    assert(irr == 0);
    assert(!dsd_enc_lockout_lookup(&state, 1234U, 1, NULL));
    dsd_state_ext_free_all(&state);
}

// On RAS systems every LC arrives with the masked CRC failed. Such an LC, header or embedded, names its talkgroup with
// no check, so however often it repeats it arms no lockout, which records an event and drops the channel (AGENTS.md,
// CRC/FEC provenance); it would otherwise lock out whatever talkgroup a corrupt LC named. -F accepts RAS LCs
// (CRCCorrect 1), and one of those arms it.
static void
test_crc_failed_header_enc_requires_repeat_for_lockout(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    state.currentslot = 0;

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 1U);
    assert(irr == 0);
    assert((state.dmr_so & 0x40U) != 0U);
    assert(!dsd_enc_lockout_lookup(&state, 1234U, 1, NULL));

    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 0U, &irr, 3U);
    assert(irr == 0);
    assert(!dsd_enc_lockout_lookup(&state, 1234U, 1, NULL));

    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1234U, 5678U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(irr == 0);
    assert(dsd_enc_lockout_entry_active(&state, 1234U, 1));
    dsd_state_ext_free_all(&state);
}

/* The keys file keys talkgroups 123 (Basic Privacy 51) and 202 (68); slot 1's call on talkgroup 123 is keyed with 51.
   Its embedded LC whose checksum failed reads talkgroup 202 with the privacy bit: that is no check of the call's
   identity, so the key line shows the key the call is keyed with (51), never the one talkgroup 202 would select. A
   checked LC naming talkgroup 202 is that call's word, and shows 68. */
static void
test_failed_lc_prints_no_talkgroup_key(void) {
    static dsd_opts opts;
    static dsd_state state;
    char out[4096];
    for (uint32_t crc = 0U; crc <= 1U; crc++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.show_keys = 1;
        state.currentslot = 0;
        state.keyloader = 1;
        state.rkey_array[123] = 51ULL;
        state.rkey_array_loaded[123] = 1U;
        state.rkey_array[202] = 68ULL;
        state.rkey_array_loaded[202] = 1U;
        uint32_t keyed_from = 0U;
        (void)keyring_dmr_tg_autoload_apply(&state, 0U, 123U, &keyed_from);
        assert(state.K == 51ULL);
        uint8_t bits[80];
        uint32_t irr = 0;
        build_regular_flco(bits, 0x00U, 0x10U, 0x40U, 202U, 2002U);
        dsd_test_capture_stderr cap;
        assert(dsd_test_capture_stderr_begin(&cap, "dmr_failed_lc_key") == 0);
        dmr_flco(&opts, &state, bits, crc, &irr, 3U);
        assert(dsd_test_capture_stderr_end(&cap) == 0);
        assert(read_file_to_buffer(cap.path, out, sizeof(out)) == 0);
        (void)remove(cap.path);
        assert(strstr(out, crc ? "Key 68 " : "Key 51 ") != NULL);
        assert(strstr(out, crc ? "Key 51 " : "Key 68 ") == NULL);
        dsd_state_ext_free_all(&state);
    }
}

#define MAPPED_TG_TARGET       123U
#define MAPPED_TG_SOURCE       4567U
#define MAPPED_TG_KID          0x7B
#define MAPPED_TG_SIGNALED_KID 0x03

typedef struct {
    uint8_t slot;              /* 0 drives payload_algid/keyid/R; 1 drives the ...R twins */
    int install_map_row;       /* whether a --dmr-tg-key-csv row exists at all */
    uint32_t map_tg;           /* 0 -> the row names MAPPED_TG_TARGET (a hit); else a deliberate miss */
    int kirisun;               /* non-zero: ALG 0x36, whose verdict is the four-segment quartet */
    int decoy_other_slot;      /* seed decrypting material on the companion slot -- see below */
    int row_material_mismatch; /* mapped kid holds AES segments but no scalar, while the ALG is
                                  RC4 and the SLOT already carries a working RC4 key */
    int forced_algid;          /* non-zero: no OTA ALG ID on the slot (payload_algid stays 0, as a
                                  trunk tune leaves it); --dmr-force-algid 0x21 supplies it */
} mapped_tg_fixture;

// An encrypted group call on TG 123 whose signaled key id has nothing imported behind it and
// whose mapped key id does. The slot itself carries no usable material either way -- no R/RR, no
// quartet -- so a decryptable verdict can only come from resolving the map.
static void
seed_mapped_tg_state(dsd_state* state, const mapped_tg_fixture* fx) {
    static const int kAesOffsets[4] = {0x000, 0x101, 0x201, 0x301};

    state->currentslot = fx->slot;
    state->keyloader = 1;
    const int ota_algid = fx->forced_algid ? 0 : (fx->kirisun ? 0x36 : 0x21); /* RC4 keys off the scalar */
    if (fx->forced_algid) {
        state->M = 0x21;
    }
    if (fx->slot == 0U) {
        state->payload_algid = ota_algid;
        state->payload_keyid = MAPPED_TG_SIGNALED_KID;
    } else {
        state->payload_algidR = ota_algid;
        state->payload_keyidR = MAPPED_TG_SIGNALED_KID;
    }

    if (fx->row_material_mismatch) {
        // Segments 1..3 only. Segment 0 shares the scalar's cell, so leaving it zero is what makes
        // this key id AES-shaped and scalar-empty. The call runs RC4 (0x21), which keys off the
        // scalar, and the slot already carries a working one -- so applying this row makes the
        // call strictly worse off. That is precisely the case "has any material at all" could not
        // see: it looked at the AES segments and said yes.
        for (int i = 1; i < 4; i++) {
            state->rkey_array[MAPPED_TG_KID + kAesOffsets[i]] = 0xC0FFEE00ULL + (unsigned long long)i;
            state->rkey_array_loaded[MAPPED_TG_KID + kAesOffsets[i]] = 1U;
        }
        if (fx->slot == 0U) {
            state->R = 0xAAAAAULL;
        } else {
            state->RR = 0xAAAAAULL;
        }
    } else if (fx->kirisun) {
        // A complete quartet behind the mapped key id only. The slot's own aes_key_segments and
        // A1..A4 stay zero, so dsd_dmr_kirisun_slot_key_complete() reports 0 for it until the
        // voice path activates this key -- which is exactly the window the lockout acts in.
        for (int i = 0; i < 4; i++) {
            state->rkey_array[MAPPED_TG_KID + kAesOffsets[i]] = 0xC0FFEE00ULL + (unsigned long long)i;
            state->rkey_array_loaded[MAPPED_TG_KID + kAesOffsets[i]] = 1U;
        }
    } else {
        state->rkey_array[MAPPED_TG_KID] = 0xBBBBBULL;
        state->rkey_array_loaded[MAPPED_TG_KID] = 1U;
    }

    if (fx->decoy_other_slot) {
        // Decrypting material on the COMPANION slot, never on fx->slot. Without this the two slots
        // hold identical (empty) material and a resolution that read the wrong one would be
        // invisible -- which is exactly what a mutation to slot-0-only reads proved. With it, any
        // site that reads R instead of RR, aes_key_loaded[0] instead of [1], or the wrong slot's
        // quartet turns a deliberate map miss into a false "decryptable" and fails.
        const int other = fx->slot == 0U ? 1 : 0;
        if (other == 0) {
            state->R = 0xDEC0DEULL;
        } else {
            state->RR = 0xDEC0DEULL;
        }
        state->aes_key_loaded[other] = 1;
        state->aes_key_segments[other] = 4U;
        state->A1[other] = 0xA1ULL;
        state->A2[other] = 0xA2ULL;
        state->A3[other] = 0xA3ULL;
        state->A4[other] = 0xA4ULL;
    }

    if (fx->install_map_row) {
        state->dmr_tg_key_map_tg[0] = fx->map_tg != 0U ? fx->map_tg : MAPPED_TG_TARGET;
        state->dmr_tg_key_map_kid[0] = MAPPED_TG_KID;
        state->dmr_tg_key_map_count = 1;
    }
}

static void
assert_mapped_tg_classification(const mapped_tg_fixture* fx, dsd_call_crypto_state want_crypto,
                                uint8_t want_audio_permitted) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_call_snapshot call;
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    seed_mapped_tg_state(&state, fx);

    /* FLCO 0x00 is group voice; SO bit 0x40 is the privacy bit. */
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, MAPPED_TG_TARGET, MAPPED_TG_SOURCE);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    assert(irr == 0U);
    assert(dsd_call_state_get(&state, fx->slot, &call) > 0);
    assert(call.crypto == want_crypto);
    assert(call.audio_permitted == want_audio_permitted);
    /* The published key id is still the OTA one, never the override. */
    assert(call.kid == MAPPED_TG_SIGNALED_KID);
    if (fx->forced_algid) {
        /* Classification borrowed the forced ALG without installing it: the slot and the
         * published ALG ID are still the OTA value (none). Installing it is the voice path's job
         * (dsd_dmr_apply_forced_algid), and only there is the 0xFF key-id sentinel ever written. */
        assert((fx->slot == 0U ? state.payload_algid : state.payload_algidR) == 0);
        assert((fx->slot == 0U ? state.payload_keyid : state.payload_keyidR) == MAPPED_TG_SIGNALED_KID);
        assert(call.algid == 0U);
    }
    dsd_state_ext_free_all(&state);
}

// A mapped talkgroup whose signaled key id has nothing imported, but whose mapped key id does,
// must classify as decryptable. Before the effective-KID seam this classified as encrypted and
// --enc-lockout could synthesize a P_CLEAR and retune away from a call the map decrypts fine --
// which cannot self-heal once the channel is dropped.
static void
test_mapped_tg_classifies_decryptable(void) {
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1}, DSD_CALL_CRYPTO_DECRYPTABLE,
                                    1U);
    // Slot 1 drives payload_algidR / payload_keyidR / state->RR -- the branch of all three changed
    // sites that no other test reaches, and the one that drops channels when it is wrong.
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1}, DSD_CALL_CRYPTO_DECRYPTABLE,
                                    1U);
    // Kirisun 0x36 decides on the four-segment quartet rather than on R/aes_loaded, and activation
    // overwrites that quartet per slot -- so the mapped key id's quartet, not the slot's empty one,
    // has to decide here too.
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .kirisun = 1},
                                    DSD_CALL_CRYPTO_DECRYPTABLE, 1U);
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .kirisun = 1},
                                    DSD_CALL_CRYPTO_DECRYPTABLE, 1U);

    // Only a real map hit may change the classification: a row naming a different talkgroup still
    // resolves from the slot's own key material and stays encrypted. The companion slot is loaded
    // with material that would decrypt, so these also pin that the resolution reads *this* slot.
    assert_mapped_tg_classification(
        &(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .map_tg = 456U, .decoy_other_slot = 1},
        DSD_CALL_CRYPTO_ENCRYPTED_PENDING, 0U);
    assert_mapped_tg_classification(
        &(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .map_tg = 456U, .decoy_other_slot = 1},
        DSD_CALL_CRYPTO_ENCRYPTED_PENDING, 0U);
    assert_mapped_tg_classification(
        &(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .map_tg = 456U, .kirisun = 1, .decoy_other_slot = 1},
        DSD_CALL_CRYPTO_ENCRYPTED_PENDING, 0U);
    assert_mapped_tg_classification(
        &(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .map_tg = 456U, .kirisun = 1, .decoy_other_slot = 1},
        DSD_CALL_CRYPTO_ENCRYPTED_PENDING, 0U);
}

// Trunk tuning zeroes payload_algid on every voice-channel tune and the forced ALG ID is only
// installed on the first voice frame, so on a --dmr-force-algid system every trunked call's first
// LC arrives with no ALG ID. Classifying that LC as "ALG unknown" judged it against whatever key
// the slot last carried -- R is 0 on a fresh session -- instead of against the key the forced ALG
// and the map row will actually select, so the very call the map exists to decrypt published
// ENCRYPTED and, under --enc-lockout, could be locked out before its first voice frame. The LC
// path now classifies under dsd_dmr_classify_algid(), the read-only twin of the voice-path
// fallback.
static void
test_forced_algid_lc_classifies_against_the_map(void) {
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .forced_algid = 1},
                                    DSD_CALL_CRYPTO_DECRYPTABLE, 1U);
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .forced_algid = 1},
                                    DSD_CALL_CRYPTO_DECRYPTABLE, 1U);
    // Negative control: same fixture, the row names another talkgroup, and the companion slot
    // carries a decoy key -- the forced ALG alone must not make this decryptable.
    assert_mapped_tg_classification(
        &(mapped_tg_fixture){
            .slot = 0U, .install_map_row = 1, .map_tg = 456U, .decoy_other_slot = 1, .forced_algid = 1},
        DSD_CALL_CRYPTO_ENCRYPTED_PENDING, 0U);
    assert_mapped_tg_classification(
        &(mapped_tg_fixture){
            .slot = 1U, .install_map_row = 1, .map_tg = 456U, .decoy_other_slot = 1, .forced_algid = 1},
        DSD_CALL_CRYPTO_ENCRYPTED_PENDING, 0U);
}

// Drives a corroborated encrypted group voice header through the real lockout gate and reports
// whether the ledger armed.
static int
run_mapped_tg_lockout_probe(const mapped_tg_fixture* fx) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t bits[80];
    uint32_t irr = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 1);
    init_event_history(&history[1], 0, 1);
    state.event_history_s = history;
    opts.trunk_enable = 1;
    opts.trunk_tune_enc_calls = 0;
    seed_mapped_tg_state(&state, fx);

    // The lockout is quarantined behind hysteresis: a lone corrupt LC must not arm it. Two
    // corroborating observations establish the encrypted class -- see tests/protocol/dmr/
    // test_dmr_enc_class.c:39-46 for the same sequence.
    (void)dmr_enc_class_observe(&state, fx->slot, 0x40U, 0);
    (void)dmr_enc_class_observe(&state, fx->slot, 0x40U, 0);
    assert(dmr_enc_class_established_enc(&state, fx->slot) == 1);

    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, MAPPED_TG_TARGET, MAPPED_TG_SOURCE);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(irr == 0U);

    const int locked = dsd_enc_lockout_entry_active(&state, MAPPED_TG_TARGET, 1);
    dsd_state_ext_free_all(&state);
    return locked;
}

// The same call must never reach the lockout ledger. dmr_flco_slot_can_decrypt() gates
// dmr_flco_arm_enc_lockout(), which synthesizes a P_CLEAR and drops the channel.
//
// Every "not locked" assertion is preceded by its own positive control -- the identical fixture
// with no map row, which does arm -- so a 0 can never be a lockout path the fixture failed to
// reach.
// Each control also carries decrypting material on the *companion* slot, so it fails both ways: 0
// means the arm path was never reached, and a gate that read the wrong slot would see the decoy,
// decide it can decrypt, and also fail to arm.
static void
test_mapped_tg_is_not_locked_out(void) {
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 0U, .decoy_other_slot = 1}) == 1);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1}) == 0);

    // Slot 1 gates on payload_algidR / state->RR and drops the channel just as hard.
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 1U, .decoy_other_slot = 1}) == 1);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1}) == 0);

    // Kirisun 0x36: dsd_dmr_voice_kid_can_decrypt() answered this family from the slot's own
    // quartet regardless of the key material handed to it, so a mapped talkgroup whose mapped key
    // id holds a complete quartet the slot does not yet carry was still locked out and still had a
    // synthesized P_CLEAR drop the channel. mbe_prepare_frame_state() activates the mapped key id
    // for 0x36/0x37 like any other, so that quartet was always going to arrive.
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 0U, .kirisun = 1, .decoy_other_slot = 1}) == 1);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .kirisun = 1}) == 0);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 1U, .kirisun = 1, .decoy_other_slot = 1}) == 1);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .kirisun = 1}) == 0);

    // No OTA ALG ID yet (first LC after a trunk tune) with --dmr-force-algid: the lockout gate has
    // to read the forced ALG and the map row the voice path is about to use. Before, this armed --
    // and the synthesized P_CLEAR dropped the channel before the first voice frame could decrypt.
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 0U, .decoy_other_slot = 1, .forced_algid = 1})
           == 1);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .forced_algid = 1}) == 0);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 1U, .decoy_other_slot = 1, .forced_algid = 1})
           == 1);
    assert(run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .forced_algid = 1}) == 0);
}

// The failure this whole change exists to prevent. TG 123 runs ALG 0x21 (RC4, which keys off the
// scalar) and the slot already carries a working RC4 key. A map row points TG 123 at key id 0x7B,
// which holds AES segments and no scalar. Before the alg-need gate the row applied -- "has any
// material at all" saw the AES segments -- so activation zeroed the slot scalar, the call
// published ENCRYPTED, and dsd_enc_lockout_note() armed the session-permanent ledger, forcing a
// P_CLEAR that dropped the channel for a call the SIGNALED key decrypts. Nothing printed either,
// because from the resolver's view the row applied.
static void
test_row_with_wrong_material_is_not_applied(void) {
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .row_material_mismatch = 1},
                                    DSD_CALL_CRYPTO_DECRYPTABLE, 1U);
    assert_mapped_tg_classification(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .row_material_mismatch = 1},
                                    DSD_CALL_CRYPTO_DECRYPTABLE, 1U);

    // And the lockout must not arm. The probe returns 1 when it did.
    assert(
        run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 0U, .install_map_row = 1, .row_material_mismatch = 1})
        == 0);
    assert(
        run_mapped_tg_lockout_probe(&(mapped_tg_fixture){.slot = 1U, .install_map_row = 1, .row_material_mismatch = 1})
        == 0);
}

static void
test_completed_slco_tier3_site_parameters_update_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0x2U, 4U);
    write_bits_u64(slco, 4U, 1U, 2U);
    write_bits_u64(slco, 6U, 17U, 7U);
    write_bits_u64(slco, 13U, 3U, 5U);
    slco[18] = 1U;
    write_bits_u64(slco, 19U, 0x12U, 9U);

    run_completed_slco(&opts, &state, slco);

    assert(strncmp(state.dmr_site_parms, "TIII Small:", 11U) == 0);
    assert(strstr(state.dmr_site_parms, ";") != NULL);
}

/* Discussion #900 F3: a checked SLC C_SYS_PARMS names the site Tier III and, with no call followed, the tuned carrier
   its TSCC until the receiver leaves it; P_SYS_PARMS (a payload channel's) names Tier III only. */
static void
test_completed_slco_sys_parms_note_tier3(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t slco[36];

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 451000000U;
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0x2U, 4U);
    write_bits_u64(slco, 4U, 1U, 2U);
    write_bits_u64(slco, 6U, 17U, 7U);
    write_bits_u64(slco, 13U, 3U, 5U);
    run_completed_slco(opts, state, slco);
    assert(dmr_t3_tier3_seen(state));
    assert(dmr_t3_cc_confirmed_hz(state) == 451000000L);
    state->carrier_seq++;
    assert(dmr_t3_cc_confirmed_hz(state) == 0);
    dsd_state_ext_free_all(state);

    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0x3U, 4U);
    write_bits_u64(slco, 4U, 1U, 2U);
    write_bits_u64(slco, 6U, 17U, 7U);
    write_bits_u64(slco, 13U, 3U, 5U);
    run_completed_slco(opts, state, slco);
    assert(dmr_t3_tier3_seen(state));
    assert(dmr_t3_cc_confirmed_hz(state) == 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* The site can move its TSCC while the receiver stays on the carrier. A checked P_SYS_PARMS
   after a checked C_SYS_PARMS names the carrier a payload channel: the TSCC evidence ends, Tier III stays known. A
   composite control channel's P_SYS_PARMS (Comp_CC set) keeps it. */
static void
test_completed_slco_p_sys_parms_ends_cc_evidence(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t c_sys[36];
    uint8_t p_sys[36];
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 451000000U;
    DSD_MEMSET(c_sys, 0, sizeof(c_sys));
    write_bits_u64(c_sys, 0U, 0x2U, 4U);
    write_bits_u64(c_sys, 4U, 1U, 2U);
    write_bits_u64(c_sys, 6U, 17U, 7U);
    write_bits_u64(c_sys, 13U, 3U, 5U);
    DSD_MEMCPY(p_sys, c_sys, sizeof(p_sys));
    write_bits_u64(p_sys, 0U, 0x3U, 4U);

    run_completed_slco(opts, state, c_sys);
    assert(dmr_t3_cc_confirmed_hz(state) == 451000000L);
    run_completed_slco(opts, state, p_sys);
    assert(dmr_t3_cc_confirmed_hz(state) == 0 && dmr_t3_tier3_seen(state));
    run_completed_slco(opts, state, c_sys);
    assert(dmr_t3_cc_confirmed_hz(state) == 451000000L);

    p_sys[18] = 1U; /* Comp_CC: a composite control channel */
    run_completed_slco(opts, state, p_sys);
    assert(dmr_t3_cc_confirmed_hz(state) == 451000000L);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void
test_completed_slco_activity_uses_each_slot_value(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36];
    char out[2048];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0x1U, 4U);
    write_bits_u64(slco, 4U, 0x4U, 4U);
    write_bits_u64(slco, 8U, 0x5U, 4U);

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_slco_slot_activity") == 0);
    run_completed_slco(&opts, &state, slco);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(read_file_to_buffer(cap.path, out, sizeof(out)) == 0);
    (void)remove(cap.path);
    assert(strstr(out, "TS1: Res 4") != NULL);
    assert(strstr(out, "TS2: Res 5") != NULL);
}

static void
test_completed_slco_connect_plus_and_xpt_update_site_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0x9U, 4U);
    write_bits_u64(slco, 8U, 0x12U, 8U);
    write_bits_u64(slco, 16U, 0x34U, 8U);
    run_completed_slco(&opts, &state, slco);
    assert(strcmp(state.dmr_site_parms, "18-52 ") == 0);

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0xAU, 4U);
    write_bits_u64(slco, 8U, 0x56U, 8U);
    write_bits_u64(slco, 16U, 0x78U, 8U);
    state.last_vc_sync_time = time(NULL);
    run_completed_slco(&opts, &state, slco);
    assert(strcmp(state.dmr_site_parms, "86-120 ") == 0);

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0x8U, 4U);
    write_bits_u64(slco, 4U, 0x68U, 8U); // Hytera
    write_bits_u64(slco, 12U, 6U, 4U);
    write_bits_u64(slco, 16U, 2U, 4U);
    write_bits_u64(slco, 20U, 0x5AU, 8U);
    run_completed_slco(&opts, &state, slco);
    assert(strcmp(state.dmr_branding_sub, "XPT ") == 0);
    assert(strcmp(state.dmr_site_parms, "Free LCN - 6 ") == 0);
}

/* The machine follows a call, on the frequency the case names in trunk_vc_freq or none, from an XPT site (@p xpt) or
   not: a tuned flag without it would be another machine's follow. */
static void
follow_a_call(int xpt) {
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    dmr_sm_init_ctx(ctx, NULL, NULL);
    ctx->state = DMR_SM_TUNED;
    ctx->site_without_cc = xpt;
}

static void
test_completed_slco_capacity_plus_hold_returns_to_rest_channel(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(slco, 0, sizeof(slco));
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    state.tg_hold = 99U;
    seed_voice_call(&state, 0U, DSD_CALL_KIND_GROUP_VOICE, 11U, 101U);
    seed_voice_call(&state, 1U, DSD_CALL_KIND_GROUP_VOICE, 22U, 202U);
    state.dmrburstL = 16;
    state.dmrburstR = 16;
    state.trunk_vc_freq[0] = 852000000L;
    state.trunk_vc_freq[1] = 852000000L;
    state.p25_vc_freq[0] = 853000000L;
    state.p25_vc_freq[1] = 853000000L;
    state.trunk_chan_map[4] = 851250000L;
    s_tune_to_cc_calls = 0;
    s_tune_to_cc_freq = 0;
    follow_a_call(0);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_cc_request = capture_tune_to_cc,
    });

    write_bits_u64(slco, 0U, 0xFU, 4U);
    write_bits_u64(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
    write_bits_u64(slco, 16U, 4U, 4U);
    write_bits_u64(slco, 20U, 2U, 2U);
    write_bits_u64(slco, 22U, 5U, 3U);
    run_completed_slco(&opts, &state, slco);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});

    assert(s_tune_to_cc_calls == 1);
    assert(s_tune_to_cc_freq == 851250000L);
    assert(opts.trunk_is_tuned == 0);
    assert(state.trunk_vc_freq[0] == 0);
    assert(state.p25_vc_freq[0] == 0);
    dsd_state_ext_free_all(&state);
}

/* The same hold with another manufacturer's bits 4..11 (Capacity Max sends the short LC 0xF with a channel number
   there): no Capacity Plus message, so its rest field names no channel and the receiver stays on the call. */
static void
test_completed_slco_opcode15_without_motorola_byte_holds_nothing(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t slco[36];

    DSD_MEMSET(slco, 0, sizeof(slco));
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    state->tg_hold = 99U;
    seed_voice_call(state, 0U, DSD_CALL_KIND_GROUP_VOICE, 11U, 101U);
    seed_voice_call(state, 1U, DSD_CALL_KIND_GROUP_VOICE, 22U, 202U);
    state->dmrburstL = 16;
    state->dmrburstR = 16;
    state->trunk_vc_freq[0] = 852000000L;
    state->trunk_vc_freq[1] = 852000000L;
    state->trunk_chan_map[4] = 851250000L;
    s_tune_to_cc_calls = 0;
    s_tune_to_cc_freq = 0;
    follow_a_call(0);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_cc_request = capture_tune_to_cc,
    });

    write_bits_u64(slco, 0U, 0xFU, 4U);
    write_bits_u64(slco, 4U, 0x6CU, 8U);
    write_bits_u64(slco, 16U, 4U, 4U);
    write_bits_u64(slco, 22U, 5U, 3U);
    run_completed_slco(opts, state, slco);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});

    assert(s_tune_to_cc_calls == 0);
    assert(opts->trunk_is_tuned == 1);
    assert(state->trunk_vc_freq[0] == 852000000L);
    assert(strcmp(state->dmr_branding_sub, "Cap+ ") != 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* The same hold while following a call on a Tier III payload channel (a checked P_SYS_PARMS names it): a short LC 0xF
   there is not Capacity Plus, so its rest field names no channel. The receiver stays on the call and the control
   channel stays the return point. */
static void
test_completed_slco_capacity_plus_hold_ignored_on_tier3(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t slco[36] = {0};
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    state->tg_hold = 99U;
    seed_voice_call(state, 0U, DSD_CALL_KIND_GROUP_VOICE, 11U, 101U);
    seed_voice_call(state, 1U, DSD_CALL_KIND_GROUP_VOICE, 22U, 202U);
    state->dmrburstL = state->dmrburstR = 16;
    state->trunk_cc_freq = 451000000L;     // the control channel
    state->trunk_chan_map[3] = 451300000L; // a channel of the Tier III map the rest field would name
    write_bits_u64(slco, 0U, 0x3U, 4U);    // P_SYS_PARMS
    write_bits_u64(slco, 4U, 1U, 2U);      // Small
    write_bits_u64(slco, 6U, 17U, 7U);     // network 17
    write_bits_u64(slco, 13U, 3U, 5U);     // site 3
    run_completed_slco(opts, state, slco);
    assert(dsd_rxid_dmr_layout_trunk(state) == (uint8_t)DSD_RXID_DMR_TRUNK_TIER3);
    s_tune_to_cc_calls = 0;
    follow_a_call(0);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = capture_tune_to_cc});
    DSD_MEMSET(slco, 0, sizeof(slco));
    write_bits_u64(slco, 0U, 0xFU, 4U);
    write_bits_u64(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
    write_bits_u64(slco, 16U, 3U, 4U);
    write_bits_u64(slco, 22U, 1U, 3U);
    run_completed_slco(opts, state, slco);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    assert(s_tune_to_cc_calls == 0);
    assert(opts->trunk_is_tuned == 1 && state->trunk_cc_freq == 451000000L);
    assert(state->rx_id.dmr_trunk == (uint8_t)DSD_RXID_DMR_TRUNK_TIER3);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* A Capacity Plus short LC whose rest field (bits 16..19) is 0 names no rest channel, as the voice LC and the 0x3E
   status read theirs, whatever bit 15 holds: channel-map row 0 (the hunt seed a key-0 row names) is neither looked up
   nor tuned to, and the return point stays. */
static void
test_completed_slco_capacity_plus_rest_field_zero_names_no_channel(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    for (unsigned bit15 = 0U; bit15 <= 1U; bit15++) {
        uint8_t slco[36] = {0};
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->trunk_enable = 1;
        opts->trunk_is_tuned = 1;
        state->tg_hold = 99U;
        seed_voice_call(state, 0U, DSD_CALL_KIND_GROUP_VOICE, 11U, 101U);
        seed_voice_call(state, 1U, DSD_CALL_KIND_GROUP_VOICE, 22U, 202U);
        state->dmrburstL = state->dmrburstR = 16;
        state->trunk_cc_freq = 851000000L;
        state->trunk_chan_map[0] = 451112500L;
        state->trunk_chan_map[16] = 851500000L;
        s_tune_to_cc_calls = 0;
        follow_a_call(0);
        dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = capture_tune_to_cc});
        write_bits_u64(slco, 0U, 0xFU, 4U);
        write_bits_u64(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
        write_bits_u64(slco, 15U, bit15, 1U);
        write_bits_u64(slco, 22U, 5U, 3U);
        run_completed_slco(opts, state, slco);
        dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
        assert(s_tune_to_cc_calls == 0);
        assert(opts->trunk_is_tuned == 1 && state->trunk_cc_freq == 851000000L);
        assert((state->rx_id.valid & DSD_RXID_DMR_REST_LSN) == 0U);
        dsd_state_ext_free_all(state);
    }

    // Without trunking, on the frequency map row 0 names: no control-channel activity is noted there. A rest field
    // naming the row of the same frequency does note it.
    for (unsigned rest = 0U; rest <= 4U; rest += 4U) {
        uint8_t slco[36] = {0};
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->audio_in_type = AUDIO_IN_RTL;
        opts->rtlsdr_center_freq = 451112500U;
        state->trunk_chan_map[0] = 451112500L;
        state->trunk_chan_map[4] = 451112500L;
        write_bits_u64(slco, 0U, 0xFU, 4U);
        write_bits_u64(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
        write_bits_u64(slco, 16U, rest, 4U);
        write_bits_u64(slco, 22U, 5U, 3U);
        run_completed_slco(opts, state, slco);
        assert(state->trunk_cc_freq == (rest == 0U ? 0L : 451112500L));
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
}

/* A held TG absent from an idle carrier, and an SLCO naming a rest LSN the map lacks: there is no destination, so the
   old alias, which is no rest channel, is never tuned to. */
static void
test_completed_slco_capacity_plus_hold_needs_a_mapped_rest(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36] = {0};
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    state.tg_hold = 99U;
    state.dmrburstL = state.dmrburstR = 16;
    state.trunk_cc_freq = 851000000L; // the old alias
    s_tune_to_cc_calls = 0;
    follow_a_call(0);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = capture_tune_to_cc});
    write_bits_u64(slco, 0U, 0xFU, 4U);
    write_bits_u64(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
    write_bits_u64(slco, 16U, 4U, 4U);   // rest LSN 4, unmapped
    write_bits_u64(slco, 22U, 5U, 3U);
    run_completed_slco(&opts, &state, slco);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    assert(s_tune_to_cc_calls == 0);
    assert(opts.trunk_is_tuned == 1 && state.trunk_cc_freq == 851000000L);
    dsd_state_ext_free_all(&state);
}

/* The same hold on the rest channel the receiver already listens to: the SLCO confirms it, and nothing retunes or
   restarts the machine's acquisition there on every SLCO. */
static void
test_completed_slco_capacity_plus_hold_on_the_rest_keeps_it(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36] = {0};
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = opts.frame_dmr = 1;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtlsdr_center_freq = 851250000U;
    state.tg_hold = 99U;
    state.dmrburstL = state.dmrburstR = 16;
    state.trunk_cc_freq = 851250000L;
    state.trunk_chan_map[4] = 851250000L;
    dmr_sm_init(&opts, &state);
    s_tune_to_cc_calls = 0;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = capture_tune_to_cc});
    write_bits_u64(slco, 0U, 0xFU, 4U);
    write_bits_u64(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
    write_bits_u64(slco, 16U, 4U, 4U);
    write_bits_u64(slco, 22U, 5U, 3U);
    for (int i = 0; i < 3; ++i) {
        run_completed_slco(&opts, &state, slco);
    }
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    const dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    assert(s_tune_to_cc_calls == 0);
    assert(ctx->cc_confirmed && !ctx->cc_acquiring && ctx->cc_freq_hz == 851250000L);
    dsd_state_ext_free_all(&state);
}

/* A completed XPT SLCO alone identifies the site and names DMR the owner: an eligible session's startup hunt never
   arms there, as an XPT CSBK would leave it. */
static void
test_completed_slco_xpt_identifies_the_site(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36] = {0};
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = opts.frame_dmr = 1;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtlsdr_center_freq = 852000000U;
    DSD_SNPRINTF(opts.chan_in_file, sizeof(opts.chan_in_file), "%s", "site.csv");
    state.trunk_lcn_freq[0] = 852000000L;
    state.lcn_freq_count = 1;
    state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_UNKNOWN;
    dmr_sm_init(&opts, &state);
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    assert(dmr_sm_cold_start_due(ctx, &opts, &state));
    write_bits_u64(slco, 0U, 0x8U, 4U);
    write_bits_u64(slco, 4U, 0x68U, 8U); // Hytera
    write_bits_u64(slco, 12U, 1U, 4U);
    run_completed_slco(&opts, &state, slco);
    assert(state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR && ctx->site_without_cc);
    assert(!dmr_sm_cold_start_due(ctx, &opts, &state));
    dsd_state_ext_free_all(&state);
}

static void
test_completed_slco_xpt_hold_does_not_start_cc_hunt(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t slco[36] = {0};
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_enable = opts.frame_dmr = 1;
    opts.trunk_is_tuned = 1;
    state.tg_hold = 99U;
    state.dmrburstL = state.dmrburstR = 16;
    state.trunk_cc_freq = 851000000L;
    state.trunk_chan_map[11] = 852000000L; // Free LCN 6 maps to LSN 11.
    dmr_sm_init(&opts, &state);
    dsd_trunk_recovery_note_protocol(&state, DSD_TRUNK_RECOVERY_DMR);
    dmr_sm_get_ctx()->site_without_cc = 1; // a call followed from an XPT site
    dmr_sm_get_ctx()->state = DMR_SM_TUNED;
    dmr_sm_get_ctx()->vc_freq_hz = 853000000L;
    s_tune_to_cc_calls = 0;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = capture_tune_to_cc});
    write_bits_u64(slco, 0U, 0x8U, 4U);
    write_bits_u64(slco, 4U, 0x68U, 8U); // Hytera
    write_bits_u64(slco, 12U, 6U, 4U);
    run_completed_slco(&opts, &state, slco);
    assert(s_tune_to_cc_calls == 1 && s_tune_to_cc_freq == 852000000L);
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    // The hop is a tracked acquisition of the free channel, which an XPT site parks on: no control channel to hunt for.
    assert(ctx->site_without_cc && ctx->cc_freq_hz == 852000000L);
    assert(state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR);
    ctx->cc_acquire_start_m = ctx->t_cc_sync_m = dsd_decode_now_mono_s() - 10.0;
    dmr_sm_tick_ctx(ctx, &opts, &state);
    dmr_sm_tick_ctx(ctx, &opts, &state);
    assert(s_tune_to_cc_calls == 1 && ctx->cc_freq_hz == 852000000L);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* A held radio is on a slot when it is either party of the slot's private call; a group call it talks on is not the
   hold's (the talkgroup policy's rule). Capacity Plus (rest channel) and XPT (free channel) hop only when the hold is
   on neither slot. Slot 2 always carries an unrelated group call. */
static int
slco_hold_hops(int xpt, dsd_call_kind kind, uint64_t target, uint64_t source, uint32_t hold) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t slco[36] = {0};
    opts->trunk_enable = opts->frame_dmr = 1;
    opts->trunk_is_tuned = 1;
    state->tg_hold = hold;
    state->dmrburstL = state->dmrburstR = 16;
    state->trunk_cc_freq = 851000000L;
    state->trunk_chan_map[4] = 851250000L;  // Capacity Plus rest LSN 4
    state->trunk_chan_map[11] = 852000000L; // XPT free LCN 6 (LSN 11)
    dmr_sm_init(opts, state);
    follow_a_call(xpt);
    seed_voice_call(state, 0U, kind, target, source);
    seed_voice_call(state, 1U, DSD_CALL_KIND_GROUP_VOICE, 22U, 202U);
    s_tune_to_cc_calls = 0;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = capture_tune_to_cc});
    if (xpt) {
        write_bits_u64(slco, 0U, 0x8U, 4U);
        write_bits_u64(slco, 4U, 0x68U, 8U); // Hytera
        write_bits_u64(slco, 12U, 6U, 4U);
    } else {
        write_bits_u64(slco, 0U, 0xFU, 4U);
        write_bits_u64(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
        write_bits_u64(slco, 16U, 4U, 4U);
        write_bits_u64(slco, 22U, 5U, 3U);
    }
    run_completed_slco(opts, state, slco);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    const int hops = s_tune_to_cc_calls;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return hops;
}

static void
test_completed_slco_hold_on_slot_by_either_private_party(void) {
    for (int xpt = 0; xpt <= 1; xpt++) {
        assert(slco_hold_hops(xpt, DSD_CALL_KIND_PRIVATE_VOICE, 2002U, 1001U, 1001U) == 0); // caller held
        assert(slco_hold_hops(xpt, DSD_CALL_KIND_PRIVATE_VOICE, 2002U, 1001U, 2002U) == 0); // callee held
        assert(slco_hold_hops(xpt, DSD_CALL_KIND_GROUP_VOICE, 11U, 1001U, 11U) == 0);       // group held
        assert(slco_hold_hops(xpt, DSD_CALL_KIND_GROUP_VOICE, 11U, 1001U, 1001U) == 1);     // a group's talker held
        assert(slco_hold_hops(xpt, DSD_CALL_KIND_PRIVATE_VOICE, 2002U, 1001U, 3003U) == 1); // neither party held
    }
}

// The XPT SLCO's free value is a repeater (LCN): a Hold hop goes to its first slot, LSN 2n - 1, in the LSN-keyed map;
// LCN 0 names no free channel (map[0] is no destination).
static void
test_slco_xpt_free_lcn_hint(void) {
    static dsd_opts opts;
    static dsd_state state;

    static const struct {
        uint8_t free_lcn;
        int lsn;
    } cases[] = {{0U, 0}, {1U, 1}, {8U, 15}, {9U, 17}, {15U, 29}};

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t slco[36] = {0};
        dsd_state_ext_free_all(&state);
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.trunk_enable = opts.frame_dmr = 1;
        opts.trunk_is_tuned = 1;
        state.tg_hold = 99U;
        state.dmrburstL = state.dmrburstR = 16;
        state.trunk_cc_freq = 851000000L;
        for (int n = 0; n < 32; n++) {
            state.trunk_chan_map[n] = 852000000L + (long)n * 12500L;
        }
        dmr_sm_init(&opts, &state);
        s_tune_to_cc_calls = 0;
        s_tune_to_cc_freq = 0;
        follow_a_call(1);
        dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = capture_tune_to_cc});
        write_bits_u64(slco, 0U, 0x8U, 4U);
        write_bits_u64(slco, 4U, 0x68U, 8U); // Hytera
        write_bits_u64(slco, 12U, cases[i].free_lcn, 4U);
        run_completed_slco(&opts, &state, slco);
        if (cases[i].lsn == 0) {
            assert(s_tune_to_cc_calls == 0);
        } else {
            assert(s_tune_to_cc_calls == 1 && s_tune_to_cc_freq == state.trunk_chan_map[cases[i].lsn]);
        }
        dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    }
    dsd_state_ext_free_all(&state);
}

// The voice LC header repeats through the start of a transmission for late
// entry, always before the first voice superframe. Repeats that re-describe the
// running call stay in its epoch; a second epoch would commit the first one's
// freshly built row as a duplicate event. Once voice media has run, an
// identical header is a same-identity re-key after a missed terminator and
// marks a transmission boundary. Embedded LCs re-describe the active call and
// must remain in its epoch.
static void
test_repeated_voice_lc_header_keeps_one_epoch(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_flco_repeated_header") == 0);

    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);

    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    const uint64_t first_epoch = call.epoch;

    // An embedded LC continues the transmission described by the header.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.epoch == first_epoch);

    // A header repeat before any voice media is the same transmission.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.epoch == first_epoch);
    assert(call.ota_source_id == 2002U);

    // A header naming a different talker is the next transmission, not a repeat.
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 5005U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.epoch != first_epoch);
    assert(call.ota_source_id == 5005U);
    const uint64_t talker_epoch = call.epoch;

    // Once the epoch has carried voice media, an identical header is a
    // same-identity re-key after a missed terminator: a new transmission.
    assert(dsd_call_state_update_media(&state, 0U, 1, 0.0) > 0);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 5005U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.epoch != talker_epoch);
    assert(call.ota_source_id == 5005U);
    const uint64_t second_epoch = call.epoch;

    // A header after the terminator opens the following transmission.
    assert(dsd_call_state_end(&state, 0U, 0.0) > 0);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch != second_epoch);
    const uint64_t third_epoch = call.epoch;

    // The same header replayed after a sync-loss end is that transmission being reacquired,
    // not a new one, so the reopened epoch is tagged for the event layer to merge. The header
    // passes BEGIN, which is exactly why the tagging cannot depend on the boundary token.
    assert(dsd_call_state_end_ex(&state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) > 0);
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch != third_epoch);
    assert(call.ota_target_id == 1001U);
    assert(call.ota_source_id == 2002U);
    dsd_call_context_snapshot context;
    assert(dsd_call_context_copy_snapshot(&state, &context) > 0);
    assert(context.events[0].reacquired_epoch == call.epoch);

    assert(dsd_test_capture_stderr_end(&cap) == 0);
    (void)remove(cap.path);
    dsd_state_ext_free_all(&state);
}

// Header repeats only precede the transmission's first voice superframe, so an
// active epoch that has gone longer than the repeat window without a single
// decodable voice frame stops absorbing same-identity headers: the next
// identical header is a new transmission, not a preamble repeat. Without the
// bound, a header-only epoch whose voice bursts all failed to decode would
// swallow a PTT on the same talkgroup minutes later as a continuation.
static void
test_stale_headerless_epoch_does_not_absorb_next_header(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;

    // A header-shaped epoch whose start predates the repeat window, with no
    // voice media ever marked on it.
    const dsd_call_observation stale = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1001U,
        .policy_target_id = 1001U,
        .ota_source_id = 2002U,
        .observed_m = dsd_decode_now_mono_s() - 10.0,
    };
    assert(dsd_call_state_observe(&state, &stale, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    const uint64_t stale_epoch = call.epoch;

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_flco_stale_header") == 0);
    uint8_t bits[80];
    uint32_t irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x00U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    (void)remove(cap.path);

    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch != stale_epoch);
    assert(call.ota_source_id == 2002U);
    dsd_state_ext_free_all(&state);
}

// One transmission whose voice LC header repeats must leave exactly one row in
// event history: the repeats stay in the first epoch instead of each minting an
// epoch whose change commits the previous epoch's freshly built row again.
// Reported in discussion #152.
static void
test_repeated_voice_lc_headers_commit_one_history_row(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I event_history[2];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(event_history, 0, sizeof(event_history));
    state.event_history_s = event_history;
    init_event_history(&event_history[0], 0, 255);
    init_event_history(&event_history[1], 0, 255);
    state.currentslot = 0;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_flco_one_row") == 0);

    uint8_t bits[80];
    uint32_t irr = 0;
    for (int header = 0; header < 3; header++) {
        irr = 0;
        build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 1U);
    }
    for (int emb = 0; emb < 3; emb++) {
        irr = 0;
        build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
        dmr_flco(&opts, &state, bits, 1U, &irr, 3U);
    }
    irr = 0;
    build_regular_flco(bits, 0x00U, 0x00U, 0x40U, 1001U, 2002U);
    dmr_flco(&opts, &state, bits, 1U, &irr, 2U);

    assert(dsd_test_capture_stderr_end(&cap) == 0);
    (void)remove(cap.path);

    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 0U, &call) > 0);
    assert(call.phase == DSD_CALL_PHASE_ENDED);

    int rows = 0;
    for (int i = 1; i < 255; i++) {
        if (event_history[0].Event_History_Items[i].event_string[0] != '\0') {
            rows++;
        }
    }
    assert(rows == 1);
    assert(event_history[0].Event_History_Items[1].target_id == 1001U);
    assert(event_history[0].Event_History_Items[1].source_id == 2002U);
    dsd_state_ext_free_all(&state);
}

/* @p text with its colour escapes taken out, in place. */
static void
strip_colour_escapes(char* text) {
    char* w = text;
    const char* r = text;
    while (*r != '\0') {
        if (*r == '\x1b') {
            /* skip the escape through its final 'm' */
            const char* end = strchr(r, 'm');
            if (end == NULL) {
                break;
            }
            r = end + 1;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

enum { SHORT_LC_SINGLE, SHORT_LC_NULL, SHORT_LC_ACTIVITY, SHORT_LC_CRC_ERROR, SHORT_LC_KINDS };

/* One short LC, handed over in a voice burst's CACH (@p voice) or a data burst's, with -Z set by @p payload; stderr in
   @p out with its colour escapes taken out. The burst type left in dmrburstL is the other context's, as one left
   from an earlier burst can be: the context is the caller's to say. */
static void
run_short_lc(int kind, int voice, int payload, char* out, size_t out_size) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t cach[4][25];
    uint8_t slco[36];
    uint8_t slc[17];
    DSD_MEMSET(slco, 0, sizeof(slco));
    opts->payload = payload;
    state->currentslot = 0;
    state->dmrburstL = voice ? 6 : 16;
    int fragments = 4;
    if (kind == SHORT_LC_SINGLE) {
        build_slc17(slc, 0x0U, 0x8U, 0xDU);
        build_cach_fragment(cach[0], 0U, slc);
        fragments = 1;
    } else if (kind == SHORT_LC_CRC_ERROR) {
        write_bits_u64(slco, 0U, 0x1U, 4U);
        write_bits_u64(slco, 4U, 0xCU, 4U);
        build_completed_slco_cach_without_crc_fixup(cach, slco);
    } else {
        if (kind == SHORT_LC_ACTIVITY) {
            write_bits_u64(slco, 0U, 0x1U, 4U);
            write_bits_u64(slco, 4U, 0x8U, 4U);
        }
        build_completed_slco_cach(cach, slco);
    }

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_short_lc_line") == 0);
    for (int i = 0; i < fragments; i++) {
        assert((voice ? cach_voice_burst(opts, state, cach[i]) : cach_burst(opts, state, cach[i])) == 0U);
    }
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, out_size) == 0);
    strip_colour_escapes(out);
    free(state);
    free(opts);
}

/* Discussion #958: under -Z a voice burst's AMBE frames each end their own line, so its short LC starts where they left
   off and ends its own line. Otherwise (a data burst's CACH, or no -Z) it opens a line after the burst's and leaves it
   open for the burst reader to end, as before; under -Z a completed short LC's bytes go on a line of their own within
   it. None leaves a blank line: the bytes' line once ended itself before a data burst's reader ended it too. */
static void
test_cach_short_lc_lines_follow_the_burst_context(void) {
    static char out[4096];
    static const char* const labels[SHORT_LC_KINDS] = {"SLCO NULL (single)", "SLCO NULL", "Activity Update",
                                                       "SLCO CRC ERR"};
    for (int kind = 0; kind < SHORT_LC_KINDS; kind++) {
        for (int voice = 0; voice < 2; voice++) {
            for (int payload = 0; payload < 2; payload++) {
                run_short_lc(kind, voice, payload, out, sizeof(out));
                const size_t len = strlen(out);
                assert(strstr(out, labels[kind]) != NULL);
                assert(len > 1U && strstr(out, "\n\n") == NULL);
                if (voice && payload) {
                    assert(out[0] != '\n' && out[len - 1U] == '\n');
                } else {
                    assert(out[0] == '\n' && out[len - 1U] != '\n');
                }
                const int block = payload && kind == SHORT_LC_ACTIVITY;
                assert((strstr(out, "\n SLCO Completed Block [") != NULL) == block);
            }
        }
    }
}

static dsd_trunk_tune_result s_hop_result;

static dsd_trunk_tune_result
refuse_tune_to_cc(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)capture_tune_to_cc(opts, state, freq, ted_sps, request_id);
    return s_hop_result;
}

/* A session parked on 852 MHz, on an XPT site (@p xpt) or not. */
static void
park_session(dsd_opts* opts, dsd_state* state, int xpt) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_enable = opts->frame_dmr = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 852000000U;
    state->trunk_cc_freq = 852000000L;
    dmr_sm_init(opts, state);
    dmr_sm_get_ctx()->site_without_cc = xpt;
}

/* What the short LCs and the voice LCs say of the site the receiver is parked on (issue #960): Hytera's opcode 8 sets
   the XPT rule only with its 0x68, Motorola's opcode 15 ends it, and those a scrambled XPT short LC can read as leave it;
   the XPT call alert sets it and a Capacity Plus voice LC ends it from a header or terminator, never embedded. */
static void
test_lcs_name_the_parked_site(void) {
    static dsd_opts opts;
    static dsd_state state;

    static const struct {
        uint8_t slco;
        uint8_t vendor;
        int before;
        int after;
    } k_slc[] = {{0x8U, 0x68U, 0, 1}, {0x8U, 0x00U, 0, 0}, {0x8U, 0x10U, 0, 0}, {0xFU, 0x10U, 1, 0},
                 {0xFU, 0x68U, 1, 1}, {0x2U, 0x00U, 1, 1}, {0x3U, 0x00U, 1, 1}, {0x9U, 0x00U, 1, 1},
                 {0xAU, 0x00U, 1, 1}, {0x1U, 0x00U, 1, 1}};

    for (size_t i = 0; i < sizeof k_slc / sizeof k_slc[0]; i++) {
        uint8_t slco[36] = {0};
        park_session(&opts, &state, k_slc[i].before);
        write_bits_u64(slco, 0U, k_slc[i].slco, 4U);
        write_bits_u64(slco, 4U, k_slc[i].vendor, 8U);
        run_completed_slco(&opts, &state, slco);
        assert(dmr_sm_get_ctx()->site_without_cc == k_slc[i].after);
        assert(!k_slc[i].before || !k_slc[i].after || !dmr_sm_get_ctx()->cc_confirmed);
    }
    for (uint8_t type = 1U; type <= 3U; type++) {
        uint8_t bits[96] = {0};
        uint32_t irr = 0U;
        park_session(&opts, &state, 0);
        build_regular_flco(bits, 0x09U, 0x68U, 0U, 100U, 1234U);
        dmr_flco(&opts, &state, bits, 1U, &irr, type);
        assert(dmr_sm_get_ctx()->site_without_cc == (type != 3U));

        DSD_MEMSET(bits, 0, sizeof bits);
        irr = 0U;
        park_session(&opts, &state, 1);
        build_regular_flco(bits, 0x04U, 0x10U, 0U, 100U, 1234U);
        write_bits_u64(bits, 51U, 3U, 5U); // rest LSN 3
        dmr_flco(&opts, &state, bits, 1U, &irr, type);
        assert(dmr_sm_get_ctx()->site_without_cc == (type == 3U));
        assert((state.dmr_rest_channel == 3) == (type != 3U));
    }
    // A radio's own transmission names no site.
    uint8_t alert[96] = {0};
    uint32_t alert_irr = 0U;
    park_session(&opts, &state, 0);
    state.synctype = DSD_SYNC_DMR_MS_DATA;
    build_regular_flco(alert, 0x09U, 0x68U, 0U, 100U, 1234U);
    dmr_flco(&opts, &state, alert, 1U, &alert_irr, 2U);
    assert(!dmr_sm_get_ctx()->site_without_cc);
    // An LC that ends the rule names DMR the owner again, or nothing would hunt.
    uint8_t rest[96] = {0};
    uint32_t rest_irr = 0U;
    park_session(&opts, &state, 1);
    state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    build_regular_flco(rest, 0x04U, 0x10U, 0U, 100U, 1234U);
    write_bits_u64(rest, 51U, 3U, 5U);
    dmr_flco(&opts, &state, rest, 1U, &rest_irr, 1U);
    assert(!dmr_sm_get_ctx()->site_without_cc && state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR);
    dsd_state_ext_free_all(&state);
}

/* A Hold hop the tuner refuses or defers leaves the return where it was; none goes to the channel the receiver is on,
   from another machine's call, or on a short LC of the other kind of site. */
static void
test_slco_hold_hop_guards(void) {
    static dsd_opts opts;
    static dsd_state state;
    static const dsd_trunk_tune_result k_refusals[] = {DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_DEFERRED};
    for (int xpt = 0; xpt <= 1; xpt++) {
        for (int c = 0; c < 5; c++) { // refused, deferred, already there, a foreign follow, the other system's short LC
            uint8_t slco[36] = {0};
            park_session(&opts, &state, c == 4 ? !xpt : xpt);
            state.tg_hold = 99U;
            state.p25_cc_freq = 852000000L;
            state.dmrburstL = state.dmrburstR = 16;
            const long dest = c == 2 ? 852000000L : 853000000L;
            state.trunk_chan_map[xpt ? 11 : 4] = dest;
            if (c == 3) {
                opts.trunk_is_tuned = 1;
                state.trunk_vc_freq[0] = 854000000L;
            }
            if (c == 4) { // heard on the followed call, where it proves nothing of the site parked on
                dmr_sm_get_ctx()->state = DMR_SM_TUNED;
                opts.trunk_is_tuned = 1;
            }
            s_tune_to_cc_calls = 0;
            s_hop_result = c < 2 ? k_refusals[c] : DSD_TRUNK_TUNE_RESULT_OK;
            dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = refuse_tune_to_cc});
            write_bits_u64(slco, 0U, xpt ? 0x8U : 0xFU, 4U);
            write_bits_u64(slco, 4U, xpt ? 0x68U : 0x10U, 8U);
            write_bits_u64(slco, xpt ? 12U : 16U, xpt ? 6U : 4U, 4U);
            run_completed_slco(&opts, &state, slco);
            dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
            assert(s_tune_to_cc_calls == (c < 2 ? 1 : 0));
            assert(state.trunk_cc_freq == 852000000L && state.p25_cc_freq == 852000000L);
            if (c == 0) { // taken: every name of the return moves with it
                s_hop_result = DSD_TRUNK_TUNE_RESULT_OK;
                dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_cc_request = refuse_tune_to_cc});
                run_completed_slco(&opts, &state, slco);
                dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
                assert(state.trunk_cc_freq == 853000000L && state.p25_cc_freq == 0);
            }
        }
    }
    dsd_state_ext_free_all(&state);
}

int
main(void) {
    InitAllFecFunction();

    test_repeated_voice_lc_header_keeps_one_epoch();
    test_failed_lc_prints_no_talkgroup_key();
    test_voice_lc_holds_the_channel_only_when_admitted();
    test_stale_headerless_epoch_does_not_absorb_next_header();
    test_repeated_voice_lc_headers_commit_one_history_row();
    test_unverified_terminator_ends_call_recoverably();
    test_unverified_terminator_reopen_depends_on_identity();
    test_unverified_terminator_does_not_tighten_sync_loss_end();
    test_terminator_ends_call_despite_unreadable_lc();
    test_data_terminator_does_not_end_voice_call();
    test_protected_td_lc_shape_does_not_wipe_data_session();
    test_vendor_flco_0x30_terminator_is_no_td_lc();
    test_reacquired_epoch_restores_cleared_slot_crypto();
    test_heal_restores_live_mi_and_basic_privacy_fid();
    test_heal_keeps_a_voice_hold();
    test_stale_heal_stash_does_not_leak_into_later_call();
    test_terminator_after_sync_loss_end_still_stashes_crypto();
    test_corroborated_terminator_drops_the_heal_stash();
    test_irrecoverable_hytera_terminator_does_not_repopulate_crypto();
    test_flco_output_uses_real_newlines();
    test_ms_direct_flco_reports_internal_slot_one();
    test_single_slot_flco_forces_slot_one_context();
    test_trunked_mono_bs_fallback_preserves_slot_context();
    test_hytera_basic_key_output_uses_segment_count();
    test_hytera_call_is_not_decryptable_with_a_192_bit_key();
    test_kirisun_flco_sets_late_entry_mode();
    test_le_vendor_mode_follows_the_call();
    test_epoch_fork_forgets_the_replaced_calls_crypto_continuity();
    test_kirisun_lc_arms_sb_handling();
    test_signalling_cleared_by_a_replaced_keystream();
    test_flco_canonical_crypto_uses_algorithm_aware_keys();
    test_unfollowed_grant_frequency_stays_off_the_voice_call();
    test_followed_voice_channel_frequency_reaches_the_voice_call();
    test_checked_voice_lc_names_the_trunk_slot();
    test_hytera_enhanced_flco_uses_secondary_checksum();
    test_hytera_enhanced_flco_fec_failed_does_not_rekey();
    test_flco_scan_hook_reports_encrypted_service_option();
    test_hytera_flco_scan_hook_uses_final_call_type();
    test_td_lc_resets_slot_call_privacy_and_alias_state();
    test_capacity_plus_rest_channel_and_call_class_are_packed_fields();
    test_capacity_plus_header_names_the_imported_talkgroup();
    test_capacity_plus_embedded_lc_matches_header_identity();
    test_capacity_plus_rest_lsn_spans_sixteen_slots();
    test_capacity_plus_rest_lsn_needs_a_checked_lc();
    test_capacity_plus_terminator_reports_rest_lsn_and_ends_call();
    test_capacity_plus_release_takes_rest_only_from_a_checked_lc();
    test_capacity_plus_abandon_keeps_the_rest_channel();
    test_capacity_plus_status_names_calls_no_lc_named();
    test_capplus_seed_lsn_kind();
    test_xpt_companion_slot_lsn_rows();
    test_carrier_wide_companion_channel_rows();
    test_capacity_plus_status_seed_yields_to_lc_identity();
    test_capacity_plus_status_seed_names_adopted_resident_call();
    test_capacity_plus_status_seed_expires_with_its_carrier();
    test_capacity_plus_status_seed_waits_for_pending_tune();
    test_capacity_plus_status_seed_carries_fragment_provenance();
    test_hytera_xpt_alert_records_free_lcn_and_targets();
    test_hytera_xpt_alert_needs_a_checked_lc();
    test_vendor_id_needs_a_checked_lc();
    test_cach_single_fragment_throttle_and_reject_paths();
    test_cach_single_fragment_labels_cover_known_and_reserved_codes();
    test_cach_single_fragment_throttle_runs_on_the_decode_clock();
    test_header_repeat_window_runs_on_the_decode_clock();
    test_cach_completed_fragment_crc_error_reports_voice_payload_context();
    test_cach_short_lc_lines_follow_the_burst_context();
    test_cach_fragment_counter_overflow_resets_fragments();
    test_encrypted_flco_lockout_inserts_policy_and_event_history();
    test_encrypted_flco_lockout_return_keeps_canonical_calls_ended();
    test_encrypted_flco_lockout_release_names_no_identity();
    test_encrypted_flco_lockout_preserves_active_companion_call();
    test_encrypted_flco_allowed_tuning_skips_lockout_policy();
    test_embedded_lc_enc_requires_corroboration_for_lockout();
    test_clear_voice_in_follow_mode_keeps_lockout_entry();
    test_lone_contradicting_emb_does_not_flap_established_clear();
    test_terminator_privacy_bit_does_not_lock_out();
    test_crc_failed_header_enc_requires_repeat_for_lockout();
    test_mapped_tg_classifies_decryptable();
    test_forced_algid_lc_classifies_against_the_map();
    test_mapped_tg_is_not_locked_out();
    test_row_with_wrong_material_is_not_applied();
    test_completed_slco_tier3_site_parameters_update_state();
    test_completed_slco_sys_parms_note_tier3();
    test_completed_slco_p_sys_parms_ends_cc_evidence();
    test_completed_slco_activity_uses_each_slot_value();
    test_completed_slco_connect_plus_and_xpt_update_site_state();
    test_completed_slco_capacity_plus_hold_returns_to_rest_channel();
    test_completed_slco_opcode15_without_motorola_byte_holds_nothing();
    test_completed_slco_capacity_plus_hold_ignored_on_tier3();
    test_completed_slco_capacity_plus_rest_field_zero_names_no_channel();
    test_completed_slco_xpt_hold_does_not_start_cc_hunt();
    test_completed_slco_hold_on_slot_by_either_private_party();
    test_slco_xpt_free_lcn_hint();
    test_lcs_name_the_parked_site();
    test_slco_hold_hop_guards();
    test_completed_slco_capacity_plus_hold_needs_a_mapped_rest();
    test_completed_slco_capacity_plus_hold_on_the_rest_keeps_it();
    test_completed_slco_xpt_identifies_the_site();
    printf("DMR FLCO privacy modes: OK\n");
    return 0;
}

// NOLINTEND(bugprone-implicit-widening-of-multiplication-result)
