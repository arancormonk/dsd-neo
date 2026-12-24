// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Regression checks for NXDN element length guards on short payloads.
 */

#include <assert.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_cc_hunt.h>
#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/position.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "nxdn_internal.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

void NXDN_Elements_Content_decode(dsd_opts* opts, dsd_state* state, const uint8_t* ElementsContent,
                                  size_t elements_bits);
void NXDN_SACCH_Full_decode(dsd_opts* opts, dsd_state* state);
void NXDN_decode_scch(dsd_opts* opts, dsd_state* state, const uint8_t* Message, uint8_t direction);

static int g_alias_prop_calls;
static int g_nmea_calls;
static int g_nmea_len;
static int g_nmea_verified;
static const dsd_position_origin* g_nmea_origin;
static int g_alias_arib_calls;
static int g_channel_to_frequency_calls;
static int g_channel_to_frequency_quiet_calls;
static uint16_t g_channel_to_frequency_channel;
static uint16_t g_channel_to_frequency_quiet_channel;
static uint16_t g_channel_to_frequency_channels[8];
static int g_channel_to_frequency_display_calls;
static uint16_t g_channel_to_frequency_display_channels[8];
static uint16_t g_mapped_channel;
static long int g_mapped_channel_freq;

/*
 * Link stubs:
 * Pulling nxdn_element.c directly into this test would duplicate large decoder
 * code paths, so we link against dsd-neo_proto_nxdn and provide focused stubs
 * for external entrypoints that are irrelevant to these bounds checks.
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
nxdn_alias_decode_arib(const dsd_opts* opts, dsd_state* state, const uint8_t* message_bits) {
    (void)opts;
    (void)state;
    (void)message_bits;
    g_alias_arib_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_alias_decode_prop(const dsd_opts* opts, dsd_state* state, const uint8_t* message_bits) {
    (void)opts;
    (void)state;
    (void)message_bits;
    g_alias_prop_calls++;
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
    (void)state;
    g_channel_to_frequency_calls++;
    g_channel_to_frequency_channel = channel;
    if (g_channel_to_frequency_calls
        <= (int)(sizeof(g_channel_to_frequency_channels) / sizeof(g_channel_to_frequency_channels[0]))) {
        g_channel_to_frequency_channels[g_channel_to_frequency_calls - 1] = channel;
    }
    return (channel == g_mapped_channel) ? g_mapped_channel_freq : 0;
}

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_channel_to_frequency_quiet(dsd_state* state, uint16_t channel) {
    (void)state;
    g_channel_to_frequency_quiet_calls++;
    g_channel_to_frequency_quiet_channel = channel;
    return (channel == g_mapped_channel) ? g_mapped_channel_freq : 0;
}

/* The display resolver keeps nothing: its calls are counted apart from the resolver that learns channel map rows. */
long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_channel_to_frequency_display(const dsd_state* state, uint16_t channel) {
    (void)state;
    g_channel_to_frequency_display_calls++;
    if (g_channel_to_frequency_display_calls <= (int)(sizeof(g_channel_to_frequency_display_channels)
                                                      / sizeof(g_channel_to_frequency_display_channels[0]))) {
        g_channel_to_frequency_display_channels[g_channel_to_frequency_display_calls - 1] = channel;
    }
    return (channel == g_mapped_channel) ? g_mapped_channel_freq : 0;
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
    g_nmea_calls++;
    g_nmea_len = len_bytes;
    g_nmea_verified = packet_verified;
    g_nmea_origin = origin;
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

static char g_datacall_event[80];
static uint32_t g_datacall_src;
static uint32_t g_datacall_dst;
static char g_datacall_src_text[DSD_CALL_IDENTITY_TEXT_SIZE];
static char g_datacall_dst_text[DSD_CALL_IDENTITY_TEXT_SIZE];
static uint8_t g_datacall_slot;
static int g_des_fill_enabled;
static int g_aes_fill_enabled;
static int g_des_calls;
static int g_aes_calls;
static unsigned long long g_des_mi;
static unsigned long long g_des_key;
static int g_des_len;
static uint8_t g_aes_iv[16];
static uint8_t g_aes_key[32];
static dsd_aes_key_size g_aes_key_size;
static int g_aes_blocks;
static int g_tune_cc_calls;
static long int g_tune_cc_freq;
static int g_tune_cc_ted_sps;
static int g_tune_freq_calls;
static long int g_tune_freq_freq;
static int g_tune_freq_ted_sps;
static long int g_current_rigctl_freq;

static void
reset_datacall_capture(void) {
    DSD_MEMSET(g_datacall_event, 0, sizeof(g_datacall_event));
    g_datacall_src = 0;
    g_datacall_dst = 0;
    g_datacall_src_text[0] = '\0';
    g_datacall_dst_text[0] = '\0';
    g_datacall_slot = 0xFFU;
}

static uint8_t
des_stub_byte(size_t idx) {
    return (uint8_t)(0xA5U ^ (uint8_t)(idx * 17U));
}

static uint8_t
aes_stub_byte(size_t idx) {
    return (uint8_t)(0x5AU ^ (uint8_t)(idx * 13U));
}

static void
reset_crypto_stub_capture(void) {
    g_des_fill_enabled = 0;
    g_aes_fill_enabled = 0;
    g_des_calls = 0;
    g_aes_calls = 0;
    g_des_mi = 0ULL;
    g_des_key = 0ULL;
    g_des_len = 0;
    DSD_MEMSET(g_aes_iv, 0, sizeof(g_aes_iv));
    DSD_MEMSET(g_aes_key, 0, sizeof(g_aes_key));
    g_aes_key_size = DSD_AES_KEY_128;
    g_aes_blocks = 0;
}

static void
reset_assignment_capture(void) {
    g_tune_cc_calls = 0;
    g_tune_cc_freq = 0;
    g_tune_cc_ted_sps = -1;
    g_tune_freq_calls = 0;
    g_tune_freq_freq = 0;
    g_tune_freq_ted_sps = -1;
    g_current_rigctl_freq = 0;
    g_channel_to_frequency_calls = 0;
    g_channel_to_frequency_quiet_calls = 0;
    g_channel_to_frequency_channel = 0;
    g_channel_to_frequency_quiet_channel = 0;
    DSD_MEMSET(g_channel_to_frequency_channels, 0, sizeof(g_channel_to_frequency_channels));
    g_channel_to_frequency_display_calls = 0;
    DSD_MEMSET(g_channel_to_frequency_display_channels, 0, sizeof(g_channel_to_frequency_display_channels));
    g_mapped_channel = 0;
    g_mapped_channel_freq = 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    (void)opts;
    (void)state;
    g_datacall_src = observation->ota_source_id;
    g_datacall_dst = observation->ota_target_id;
    DSD_SNPRINTF(g_datacall_src_text, sizeof(g_datacall_src_text), "%s", observation->source_text);
    DSD_SNPRINTF(g_datacall_dst_text, sizeof(g_datacall_dst_text), "%s", observation->target_text);
    g_datacall_slot = slot;
    DSD_SNPRINTF(g_datacall_event, sizeof(g_datacall_event), "%s", notice ? notice : "");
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
    g_des_calls++;
    g_des_mi = mi;
    g_des_key = key_ulli;
    g_des_len = nblocks;
    if (output == NULL || nblocks <= 0 || g_des_fill_enabled == 0) {
        return;
    }
    const size_t output_len = (size_t)nblocks * 8U;
    for (size_t i = 0U; i < output_len; i++) {
        output[i] = des_stub_byte(i);
    }
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
aes_ofb_keystream_output(const uint8_t* iv, const uint8_t* key, uint8_t* output, dsd_aes_key_size key_size,
                         int nblocks) {
    g_aes_calls++;
    g_aes_key_size = key_size;
    g_aes_blocks = nblocks;
    if (iv != NULL) {
        DSD_MEMCPY(g_aes_iv, iv, sizeof(g_aes_iv));
    }
    if (key != NULL) {
        DSD_MEMCPY(g_aes_key, key, sizeof(g_aes_key));
    }
    if (output == NULL || nblocks <= 0 || g_aes_fill_enabled == 0) {
        return;
    }
    const size_t output_len = (size_t)nblocks * 16U;
    for (size_t i = 0U; i < output_len; i++) {
        output[i] = aes_stub_byte(i);
    }
}

long int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_rigctl_query_hook_get_current_freq_hz(const dsd_opts* opts) {
    (void)opts;
    return g_current_rigctl_freq;
}

/* Installed through the trunk tuning hook table: the runtime wrappers they sit behind correlate the request. */
static dsd_trunk_tune_result
test_tune_to_cc_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)request_id;
    g_tune_cc_calls++;
    g_tune_cc_freq = freq;
    g_tune_cc_ted_sps = ted_sps;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static dsd_trunk_tune_result
test_tune_to_freq_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)request_id;
    g_tune_freq_calls++;
    g_tune_freq_freq = freq;
    g_tune_freq_ted_sps = ted_sps;
    /* What the engine's tune does on success (dsd_engine_update_vc_tune_state()). */
    if (opts != NULL) {
        opts->trunk_is_tuned = 1;
    }
    if (state != NULL) {
        state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    }
    return DSD_TRUNK_TUNE_RESULT_OK;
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
set_extended_message_type(uint8_t* bits, uint8_t type) {
    bits[0] = (uint8_t)((type >> 7U) & 1U);
    bits[1] = (uint8_t)((type >> 6U) & 1U);
    set_message_type(bits, (uint8_t)(type & 0x3FU));
}

static void
write_bits_u64(uint8_t* bits, size_t start, uint64_t value, size_t nbits) {
    for (size_t i = 0U; i < nbits; i++) {
        size_t shift = (nbits - 1U) - i;
        bits[start + i] = (uint8_t)((value >> shift) & 1U);
    }
}

static void
write_ascii_bits(uint8_t* bits, size_t start, const char* text) {
    for (size_t i = 0U; text[i] != '\0'; i++) {
        write_bits_u64(bits, start + (i * 8U), (uint8_t)text[i], 8U);
    }
}

static void
write_data_call_header_fields(uint8_t* bits, uint8_t message_type, uint8_t cipher_type, uint8_t key_id, uint16_t source,
                              uint16_t destination, uint8_t block_count, uint8_t padding) {
    set_message_type(bits, message_type);
    write_bits_u64(bits, 16U, 1U, 3U);
    write_bits_u64(bits, 19U, 2U, 5U);
    write_bits_u64(bits, 24U, source, 16U);
    write_bits_u64(bits, 40U, destination, 16U);
    write_bits_u64(bits, 56U, cipher_type, 2U);
    write_bits_u64(bits, 58U, key_id, 6U);
    write_bits_u64(bits, 68U, block_count, 4U);
    write_bits_u64(bits, 72U, padding, 5U);
}

static void
write_standard_alias_marker(uint8_t* bits) {
    write_bits_u64(bits, 8U, 0x68U, 8U);
    write_bits_u64(bits, 16U, 0x8204U, 16U);
    write_bits_u64(bits, 32U, 1U, 4U);
    write_bits_u64(bits, 36U, 1U, 4U);
    write_ascii_bits(bits, 40U, "TEST");
}

static void
write_data_payload_frame(uint8_t* bits, uint8_t message_type, uint8_t pf_num, uint8_t blk_num, const uint8_t* payload,
                         size_t payload_len) {
    set_message_type(bits, message_type);
    write_bits_u64(bits, 8U, pf_num, 4U);
    write_bits_u64(bits, 12U, blk_num, 4U);
    for (size_t i = 0U; i < payload_len; i++) {
        write_bits_u64(bits, 16U + (i * 8U), payload[i], 8U);
    }
}

/* Encrypt @p plain with the stub keystream from byte @p skip on: an NXDN data call's DES/AES OFB keystream starts at
   the second output block (TS 1-D 5.3.2.1 e-iv to e-vi), so the decoder skips one block (8 or 16 bytes). */
static void
xor_payload(uint8_t* out, const uint8_t* plain, size_t len, size_t skip, uint8_t (*ks_byte)(size_t)) {
    for (size_t i = 0U; i < len; i++) {
        out[i] = (uint8_t)(plain[i] ^ ks_byte(skip + i));
    }
}

static int
expect_bytes(const char* tag, const uint8_t* got, const uint8_t* want, size_t len) {
    if (memcmp(got, want, len) != 0) {
        DSD_FPRINTF(stderr, "%s: byte arrays differ\n", tag);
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
expect_u64(const char* tag, uint64_t got, uint64_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%llX want 0x%llX\n", tag, (unsigned long long)got, (unsigned long long)want);
        return 1;
    }
    return 0;
}

static int
expect_string(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_contains(const char* tag, const char* got, const char* want) {
    if (strstr(got, want) == NULL) {
        DSD_FPRINTF(stderr, "%s: expected output to contain '%s', got '%s'\n", tag, want, got);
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
load_sacch_segments_from_bits(dsd_state* state, const uint8_t* bits) {
    for (size_t frame = 0U; frame < 4U; frame++) {
        DSD_MEMCPY(state->nxdn_sacch_frame_segment[frame], &bits[frame * 18U], 18U);
    }
}

static int
read_capture_file(const char* path, char* out, size_t out_size) {
    if (path == NULL || out == NULL || out_size == 0U) {
        return 1;
    }
    out[0] = '\0';
    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        return 1;
    }
    size_t nread = fread(out, 1U, out_size - 1U, fp);
    out[nread] = '\0';
    (void)fclose(fp);
    return 0;
}

static int
test_decode_guards_and_unknown_dispatch(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[16];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    state->NxdnElementsContent.MessageType = 0x55U;
    NXDN_Elements_Content_decode(NULL, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, NULL, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, NULL, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, 7U);

    int rc = 0;
    rc |= expect_int("decode-guards-type-preserved", state->NxdnElementsContent.MessageType, 0x55);

    set_message_type(bits, 0x2AU);
    state->data_header_valid[0] = 1U;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("unknown-type-recorded", state->NxdnElementsContent.MessageType, 0x2A);
    rc |= expect_int("unknown-keeps-data-state", state->data_header_valid[0], 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_sacch_full_decode_crc_gate_and_reset(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[72];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    reset_datacall_capture();

    set_message_type(bits, 0x17U);
    bits[8] = 1U;
    bits[9] = 1U;
    write_bits_u64(bits, 10U, 3U, 6U);
    write_ascii_bits(bits, 16U, "NODE");
    load_sacch_segments_from_bits(state, bits);
    state->nxdn_sacch_frame_segcrc[0] = 0U;
    state->nxdn_sacch_frame_segcrc[1] = 1U;
    state->nxdn_sacch_frame_segcrc[2] = 0U;
    state->nxdn_sacch_frame_segcrc[3] = 0U;

    /* One failed segment CRC must keep the assembled superframe out of the element decoder
     * entirely: the caller is the gate (issue #411). The sentinel is what the decoder would
     * overwrite with the real message type had it run. */
    state->NxdnElementsContent.MessageType = 0x22U;

    NXDN_SACCH_Full_decode(opts, state);

    int rc = 0;
    rc |= expect_string("sacch-bad-crc-no-event", g_datacall_event, "");
    rc |= expect_int("sacch-bad-crc-skips-elements", state->NxdnElementsContent.MessageType, 0x22);
    rc |= expect_int("sacch-bad-crc-reset", all_sacch_segments_are(1U, state), 1);

    load_sacch_segments_from_bits(state, bits);
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 0, sizeof(state->nxdn_sacch_frame_segcrc));
    reset_datacall_capture();

    NXDN_SACCH_Full_decode(opts, state);

    rc |= expect_string("sacch-good-crc-event", g_datacall_event, "NXDN Digital Station ID: NODE");
    rc |= expect_int("sacch-good-crc-reset", all_sacch_segments_are(1U, state), 1);
    rc |= expect_int("sacch-recorded-type", state->NxdnElementsContent.MessageType, 0x17);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_disc_trunk_return_clears_call_state(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x11U);
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    state->p25_cc_freq = 851012500L;
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x4567U,
        .policy_target_id = 0x4567U,
        .ota_source_id = 0x1234U,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    state->nxdn_cipher_type = 2;
    state->data_header_valid[0] = 1;
    state->data_header_blocks[0] = 7;
    state->payload_algid = 3;
    state->payload_keyid = 44;
    state->payload_mi = 0x1122334455667788ULL;
    state->dmr_lrrp_source[0] = 99;
    state->dmr_lrrp_target[0] = 100;
    const dsd_call_observation activity = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x4567U,
        .channel = 3U,
    };
    assert(dsd_recent_activity_publish(state, 3U, &activity, "busy", 1U) == 1);
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 0, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 0, sizeof(state->nxdn_sacch_frame_segcrc));
    g_alias_prop_calls = 0;
    g_tune_cc_calls = 0;
    g_tune_cc_freq = 0;
    g_tune_cc_ted_sps = -1;

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("disc-tune-cc-called", g_tune_cc_calls, 1);
    rc |= expect_int("disc-tune-cc-freq", (int)g_tune_cc_freq, (int)851012500L);
    rc |= expect_int("disc-tune-cc-sps", g_tune_cc_ted_sps, 0);
    rc |= expect_int("disc-trunk-cleared", opts->trunk_is_tuned, 0);
    dsd_call_snapshot call;
    rc |= expect_int("disc-call-present", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("disc-call-ended", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("disc-cipher-reset", state->nxdn_cipher_type, 0);
    dsd_recent_activity_snapshot recent;
    rc |= expect_int("disc-recent-activity-snapshot", dsd_recent_activity_copy_snapshot(state, &recent), 1);
    rc |= expect_int("disc-recent-activity-cleared", recent.entries[3].notice[0], '\0');
    rc |= expect_int("disc-data-valid-reset", state->data_header_valid[0], 0);
    rc |= expect_int("disc-data-blocks-reset", state->data_header_blocks[0], 0);
    rc |= expect_int("disc-payload-alg-reset", state->payload_algid, 0);
    rc |= expect_int("disc-payload-key-reset", state->payload_keyid, 0);
    rc |= expect_u64("disc-payload-mi-reset", (uint64_t)state->payload_mi, 0ULL);
    rc |= expect_int("disc-lrrp-src-reset", state->dmr_lrrp_source[0], 0);
    rc |= expect_int("disc-lrrp-tgt-reset", state->dmr_lrrp_target[0], 0);
    rc |= expect_int("disc-sacch-reset", all_sacch_segments_are(1U, state), 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_idle_keeps_active_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[8] = {0};
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }

    set_message_type(bits, 0x10U);
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x4567U,
        .policy_target_id = 0x4567U,
        .ota_source_id = 0x1234U,
    };
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_snapshot before;
    assert(dsd_call_state_get(state, 0U, &before) == 1);

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    dsd_call_snapshot after;
    int rc = 0;
    rc |= expect_int("idle-call-present", dsd_call_state_get(state, 0U, &after), 1);
    rc |= expect_int("idle-call-active", after.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_u64("idle-call-epoch", after.epoch, before.epoch);
    rc |= expect_u64("idle-call-target", after.ota_target_id, before.ota_target_id);
    rc |= expect_u64("idle-call-source", after.ota_source_id, before.ota_source_id);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_release_ends_call_with_terminator_reason(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }

    int rc = 0;
    // 0x07 TX_REL_EX ends the epoch only via the VCALL release path; 0x08 TX_REL and 0x11 DISC
    // end it earlier in nxdn_message_type(). All three are CRC-verified over-the-air release
    // signaling and must record the terminator end reason, not EXPLICIT (a retune/teardown),
    // or the event layer drops an audible identity-less epoch's row.
    const uint8_t release_types[] = {0x07U, 0x08U, 0x11U};
    for (size_t i = 0U; i < sizeof(release_types) / sizeof(release_types[0]); i++) {
        const dsd_call_observation observation = {
            .protocol = DSD_SYNC_NXDN_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 0x4567U,
            .policy_target_id = 0x4567U,
            .ota_source_id = 0x1234U,
        };
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
        dsd_call_snapshot before;
        assert(dsd_call_state_get(state, 0U, &before) == 1);
        state->nxdn_confirmed = 1;

        DSD_MEMSET(bits, 0, sizeof(bits));
        set_message_type(bits, release_types[i]);
        state->nxdn_frame_ends_voice = 0U;
        /* A fragment of the length a non-superframe SACCH carries names the type, but is no release to end the voice by. */
        NXDN_Elements_Content_decode(opts, state, bits, 26U);
        rc |= expect_int("release-fragment-leaves-the-voice", state->nxdn_frame_ends_voice, 0);
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
        /* A DISC ends the call alone: the encryption lockout makes one up for a transmission that may go on. */
        rc |= expect_int("release-ends-the-voice", state->nxdn_frame_ends_voice, release_types[i] != 0x11U);

        dsd_call_snapshot after;
        rc |= expect_int("release-terminator-call-present", dsd_call_state_get(state, 0U, &after), 1);
        rc |= expect_int("release-terminator-call-ended", after.phase, DSD_CALL_PHASE_ENDED);
        rc |= expect_int("release-terminator-end-reason", after.end_reason, (int)DSD_CALL_END_TERMINATOR);
        rc |= expect_u64("release-terminator-call-epoch", after.epoch, before.epoch);
    }

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_sdcall_header_short_is_ignored(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[26];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    set_message_type(bits, 0x38U);
    state->data_header_valid[0] = 0U;
    state->payload_algid = 77;

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("sdcall-header-short-valid", state->data_header_valid[0], 0);
    rc |= expect_int("sdcall-header-short-algid", state->payload_algid, 77);
    free(state);
    free(opts);
    return rc;
}

static int
test_sdcall_iv_short_type_c_is_ignored(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[26];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    set_message_type(bits, 0x3AU);
    state->payload_mi = 0x1122334455667788ULL;

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = expect_u64("sdcall-iv-short-type-c", (uint64_t)state->payload_mi, 0x1122334455667788ULL);
    free(state);
    free(opts);
    return rc;
}

static int
test_sdcall_iv_type_d_min_length_is_accepted(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[30];
    const uint64_t iv22 = 0x2A55A1ULL;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    set_message_type(bits, 0x3AU);
    DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", "Type-D");
    write_bits_u64(bits, 8U, iv22, 22U);

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = expect_u64("sdcall-iv-type-d-min-len", (uint64_t)state->payload_mi, iv22);
    free(state);
    free(opts);
    return rc;
}

static int
test_prop_form_alias_requires_marker(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }

    int rc = 0;
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x3FU);
    g_alias_prop_calls = 0;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("prop-form-no-marker", g_alias_prop_calls, 0);

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x3FU);
    write_standard_alias_marker(bits);
    g_alias_prop_calls = 0;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("prop-form-marker", g_alias_prop_calls, 1);

    free(state);
    free(opts);
    return rc;
}

static int
test_short_dcall_data_is_rejected(uint8_t message_type, const char* tag_prefix) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[26];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    set_message_type(bits, message_type);
    state->data_header_valid[0] = 1U;
    state->data_header_blocks[0] = 1;
    state->data_header_padding[0] = 0U;
    state->data_header_format[0] = 3U; //8-byte block (still requires 80 bits total)
    DSD_MEMSET(state->dmr_pdu_sf[0], 0xA5, sizeof(state->dmr_pdu_sf[0]));

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    char tag_valid[64];
    char tag_copy[64];
    DSD_SNPRINTF(tag_valid, sizeof(tag_valid), "%s-valid-cleared", tag_prefix);
    DSD_SNPRINTF(tag_copy, sizeof(tag_copy), "%s-no-copy", tag_prefix);
    rc |= expect_int(tag_valid, state->data_header_valid[0], 0);
    rc |= expect_int(tag_copy, state->dmr_pdu_sf[0][64], 0xA5);
    free(state);
    free(opts);
    return rc;
}

static int
test_dst_id_info_complete_event(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    reset_datacall_capture();

    set_message_type(bits, 0x17U);
    bits[8] = 1U;
    bits[9] = 1U;
    write_bits_u64(bits, 10U, 4U, 6U);
    write_ascii_bits(bits, 16U, "RADIO");

    /* A non-superframe SACCH hands over the message's head behind a 6-bit CRC: on a transmission nothing has confirmed
       yet it is printed and published nowhere. */
    NXDN_Elements_Content_decode(opts, state, bits, 26U);
    int rc = 0;
    rc |= expect_string("dst-id-unconfirmed-no-event", g_datacall_event, "");

    state->nxdn_confirmed = 1; // the FACCH1 that carried it confirmed the transmission
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    rc |= expect_string("dst-id-event", g_datacall_event, "NXDN Digital Station ID: RADIO");
    rc |= expect_int("dst-id-src", (int)g_datacall_src, 65520);
    rc |= expect_int("dst-id-dst", (int)g_datacall_dst, 0);
    rc |= expect_int("dst-id-slot", (int)g_datacall_slot, 0);
    free(state);
    free(opts);
    return rc;
}

static int
test_srv_info_anchors_control_channel_from_rigctl(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    const uint32_t location_id = (1U << 12U) | 0x234U;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    set_message_type(bits, 0x19U);
    write_bits_u64(bits, 8U, location_id, 24U);
    write_bits_u64(bits, 32U, 0x1200U, 16U);
    write_bits_u64(bits, 48U, 0x345678U, 24U);
    opts->trunk_enable = 1;
    opts->use_rigctl = 1;
    state->nxdn_confirmed = 1;
    state->nxdn_frame_channel = NXDN_FRAME_CHANNEL_CONTROL; // a CAC carried it
    state->p25_cc_freq = 851012500L;
    state->trunk_cc_freq = 851012500L;
    state->nxdn_grant_chan = 77U;
    g_current_rigctl_freq = 851012500L;
    nxdn_cc_hunt_note_control(opts, state); // a CAC on 851.0125: the hunt attributes the receiver there
    g_current_rigctl_freq = 855262500L;     // the receiver moved outside the decoder (an external VFO change)

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("srv-info-message-type", state->NxdnElementsContent.MessageType, 0x19);
    rc |= expect_int("srv-info-ran", state->nxdn_last_ran, 0x34);
    rc |= expect_int("srv-info-site-code", state->nxdn_location_site_code, 0x234);
    rc |= expect_int("srv-info-sys-code", state->nxdn_location_sys_code, 1);
    rc |= expect_string("srv-info-category", state->nxdn_location_category, "Global");
    rc |= expect_int("srv-info-cc-freq", (int)state->p25_cc_freq, (int)855262500L);
    rc |= expect_int("srv-info-trunk-cc-freq", (int)state->trunk_cc_freq, (int)855262500L);
    nxdn_cc_hunt_note_control(opts, state); // the next CAC keeps what the site message's query found
    rc |= expect_int("srv-info-cc-freq-after-cac", (int)state->p25_cc_freq, (int)855262500L);

    g_current_rigctl_freq = 0;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Two sites of one Global system: system 2, sites 0x21 and 0x22. */
enum {
    CCH_SITE_A = (2U << 12U) | 0x021U,
    CCH_SITE_B = (2U << 12U) | 0x022U,
};

/* A DFA SITE_INFO (0x18) naming @p location, decoded while no traffic channel is followed: it latches this site and
 * sets its channel access parameters (the resolver is stubbed, so their values do not matter). */
static void
decode_dfa_site_info(dsd_opts* opts, dsd_state* state, uint32_t location) {
    uint8_t bits[160];
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x18U);
    write_bits_u64(bits, 8U, location, 24U);
    write_bits_u64(bits, 88U, 1U, 1U); // RCN 1: DFA
    write_bits_u64(bits, 89U, 2U, 2U); // step
    write_bits_u64(bits, 91U, 1U, 3U); // base
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
}

/* A DFA CCH_INFO (0x1A) naming @p location with status @p sts and channel 1 at @p ofn1 / @p ifn1. */
static void
decode_dfa_cch_info(dsd_opts* opts, dsd_state* state, uint32_t location, uint32_t sts, uint16_t ofn1, uint16_t ifn1) {
    uint8_t bits[128];
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x1AU);
    write_bits_u64(bits, 8U, location, 24U);
    write_bits_u64(bits, 32U, sts, 6U);
    write_bits_u64(bits, 38U, 1U, 2U);
    write_bits_u64(bits, 40U, ofn1, 16U);
    write_bits_u64(bits, 56U, ifn1, 16U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
}

/*
 * This site's CCH_INFO (New, both channels present) maps its secondary channels and seeds the control channel. It names
 * a site but is not that site's identity (TS 1-A §6.4.3.3 "for certain site"): the identity stays what this site's own
 * SITE_INFO left, here nothing, since that one came before the transmission was confirmed.
 */
static int
test_cch_dfa_maps_secondary_channels_and_seeds_control_frequency(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[128];
    const uint32_t location_id = CCH_SITE_A;
    const uint16_t ofn1 = 0x1221U;
    const uint16_t ifn1 = 0x2332U;
    const uint16_t ofn2 = 0x3443U;
    const uint16_t ifn2 = 0x4554U;
    const long int cc_freq = 852262500L;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    reset_assignment_capture();

    decode_dfa_site_info(opts, state, location_id); // this site, its parameters; unconfirmed, so no identity
    state->nxdn_confirmed = 1;                      // a CAC's CRC-16 confirms the transmission it carries
    g_mapped_channel = ofn1;
    g_mapped_channel_freq = cc_freq;

    set_message_type(bits, 0x1AU);
    write_bits_u64(bits, 8U, location_id, 24U);
    write_bits_u64(bits, 32U, 0x13U, 6U);
    write_bits_u64(bits, 38U, 1U, 2U);
    write_bits_u64(bits, 40U, ofn1, 16U);
    write_bits_u64(bits, 56U, ifn1, 16U);
    write_bits_u64(bits, 80U, ofn2, 16U);
    write_bits_u64(bits, 96U, ifn2, 16U);

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("cch-dfa-message-type", state->NxdnElementsContent.MessageType, 0x1A);
    rc |= expect_int("cch-dfa-keeps-no-ran", state->nxdn_last_ran, 0);
    rc |= expect_int("cch-dfa-keeps-no-site-code", state->nxdn_location_site_code, 0);
    rc |= expect_int("cch-dfa-keeps-no-sys-code", state->nxdn_location_sys_code, 0);
    rc |= expect_string("cch-dfa-keeps-no-category", state->nxdn_location_category, "");
    rc |= expect_int("cch-dfa-keeps-no-rx-id", (int)state->rx_id.valid, 0);
    rc |= expect_int("cch-dfa-frequency-calls", g_channel_to_frequency_calls, 4);
    rc |= expect_int("cch-dfa-call-ofn2", g_channel_to_frequency_channels[0], ofn2);
    rc |= expect_int("cch-dfa-call-ifn2", g_channel_to_frequency_channels[1], ifn2);
    rc |= expect_int("cch-dfa-call-ofn1", g_channel_to_frequency_channels[2], ofn1);
    rc |= expect_int("cch-dfa-call-ifn1", g_channel_to_frequency_channels[3], ifn1);
    rc |= expect_int("cch-dfa-last-channel", g_channel_to_frequency_channel, ifn1);
    rc |= expect_int("cch-dfa-lcn-freq", (int)state->trunk_lcn_freq[0], (int)cc_freq);
    rc |= expect_int("cch-dfa-p25-cc", (int)state->p25_cc_freq, (int)cc_freq);
    rc |= expect_int("cch-dfa-trunk-cc", (int)state->trunk_cc_freq, (int)cc_freq);
    rc |= expect_int("cch-dfa-lcn-count", state->lcn_freq_count, 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int g_parked_scan_ctx_marker;

static void*
parked_scan_ctx_marker(void) {
    return &g_parked_scan_ctx_marker;
}

/*
 * Model which scan-target context the coordinator would expose while parked: 1 = p25-trunk,
 * 2 = dmr-trunk, 0 = anything else (nxdn-trunk or a conventional target).
 */
static void
set_parked_scan_target_ctx(int parked_ctx) {
    dsd_trunk_scan_hooks hooks = {0};
    if (parked_ctx == 1) {
        hooks.p25_ctx = parked_scan_ctx_marker;
    } else if (parked_ctx == 2) {
        hooks.dmr_ctx = parked_scan_ctx_marker;
    }
    dsd_trunk_scan_hooks_set(&hooks);
}

/*
 * CCH_INFO DFA control-channel adoption. This site's own broadcast is the authority on its outbound control channel: it
 * must override a trunk-scan target's CSV park frequency (which is a guess), but never an operator-supplied LCN list,
 * and never a target the coordinator shaped for another protocol. Only this site's Curr or New names its control
 * channel (TS 1-A §6.4.3.3): Add and Del edit a hunt list, and another site's control channel is never announced so.
 */
typedef struct {
    const char* tag;
    int trunk_scan_enabled;
    int trunk_enable;
    int parked_ctx;
    int seeded_lcn_count;
    long int seeded_lcn0;
    long int seeded_p25_cc;
    long int seeded_trunk_cc;
    uint32_t latched; /* the SITE_INFO decoded first (this site, its parameters); 0 for none */
    uint32_t named;   /* the site the CCH_INFO names */
    uint32_t sts;     /* its status: Curr 0x20, New 0x10, Add 0x08, Del 0x04, with the channel-present bits */
    int expect_adopt;
} cch_adoption_case;

static int
run_cch_dfa_adoption_case(const cch_adoption_case* c) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    const uint16_t ofn1 = 0x1221U;
    const uint16_t ifn1 = 0x2332U;
    const long int cc_freq = 852262500L;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    reset_assignment_capture();

    opts->trunk_scan_enabled = c->trunk_scan_enabled;
    opts->trunk_enable = c->trunk_enable;
    set_parked_scan_target_ctx(c->parked_ctx);
    if (c->latched != 0U) {
        decode_dfa_site_info(opts, state, c->latched);
    } else {
        state->nxdn_rcn = 1; // the notation without a site or parameters
    }
    g_mapped_channel = ofn1;
    g_mapped_channel_freq = cc_freq;
    state->trunk_lcn_freq[0] = c->seeded_lcn0;
    state->p25_cc_freq = c->seeded_p25_cc;
    state->trunk_cc_freq = c->seeded_trunk_cc;
    state->lcn_freq_count = c->seeded_lcn_count;

    decode_dfa_cch_info(opts, state, c->named, c->sts, ofn1, ifn1);

    char label[96];
    int rc = 0;
    const int adopt = c->expect_adopt;
    DSD_SNPRINTF(label, sizeof label, "%s-lcn0", c->tag);
    rc |= expect_int(label, (int)state->trunk_lcn_freq[0], (int)(adopt ? cc_freq : c->seeded_lcn0));
    DSD_SNPRINTF(label, sizeof label, "%s-p25-cc", c->tag);
    rc |= expect_int(label, (int)state->p25_cc_freq, (int)(adopt ? cc_freq : c->seeded_p25_cc));
    DSD_SNPRINTF(label, sizeof label, "%s-trunk-cc", c->tag);
    rc |= expect_int(label, (int)state->trunk_cc_freq, (int)(adopt ? cc_freq : c->seeded_trunk_cc));
    /* Adoption seeds slot 0, so it may only raise lcn_freq_count - never assign it down over an
     * operator-supplied list that is longer than the one slot this writer knows about. */
    DSD_SNPRINTF(label, sizeof label, "%s-lcn-count", c->tag);
    rc |= expect_int(label, state->lcn_freq_count,
                     c->seeded_lcn_count > 1 ? c->seeded_lcn_count : (adopt ? 1 : c->seeded_lcn_count));
    /* A channel the CCH_INFO names that is not this site's control channel is resolved for the log only. */
    DSD_SNPRINTF(label, sizeof label, "%s-learning-resolver", c->tag);
    const int names_this_cc =
        c->latched != 0U && c->latched == c->named && ((c->sts & 0x3CU) == 0x20U || (c->sts & 0x3CU) == 0x10U);
    rc |= expect_int(label, g_channel_to_frequency_calls > 0, names_this_cc);

    set_parked_scan_target_ctx(0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_cch_dfa_control_channel_adoption_pinning(void) {
    enum { A = CCH_SITE_A, B = CCH_SITE_B };

    const long int park = 461000000L;
    /* Status values: New 0x13 and Curr 0x23 with both channels present; Add 0x0B, Del 0x07; Curr and New at once 0x33. */
    const cch_adoption_case cases[] = {
        /* Fields: tag, trunk scan, trunking, parked context, seeded LCN count, seeded LCN 0, P25 CC and trunk CC, the
           latched site, the site named, the status, whether it is adopted. */
        /* Plain -T with nothing learned yet: this site's first broadcast seeds the control channel. */
        {"cch-adopt-plain-unseeded", 0, 1, 0, 0, 0, 0, 0, A, A, 0x13U, 1},
        /* Plain -T after adoption (or with an imported LCN list): the existing value is pinned. */
        {"cch-adopt-plain-pinned", 0, 1, 0, 1, park, park, park, A, A, 0x13U, 0},
        /* Trunk scan parks an nxdn-trunk target on its CSV frequency: this site's New (a TS 1-C §16.5 switch) and its
           Curr both correct it. */
        {"cch-adopt-scan-park", 1, 1, 0, 1, park, park, park, A, A, 0x13U, 1},
        {"cch-adopt-scan-park-curr", 1, 1, 0, 1, park, park, park, A, A, 0x23U, 1},
        /* A per-target chan_csv with LCN rows is operator intent: pinned even under scan. */
        {"cch-adopt-scan-lcn-list", 1, 1, 0, 2, park, park, park, A, A, 0x13U, 0},
        /* A dmr-trunk target keeps p25_cc_freq at 0: a stray NXDN broadcast must not retune it. */
        {"cch-adopt-scan-dmr-target", 1, 1, 2, 1, park, 0, park, A, A, 0x13U, 0},
        /* A p25-trunk target carries its own control channel in p25_cc_freq: a stray NXDN element decoded under -fa
           must not move it to an NXDN frequency. */
        {"cch-adopt-scan-p25-target", 1, 1, 1, 1, park, park, park, A, A, 0x13U, 0},
        /* Conventional targets run with trunk_enable == 0 and have no control channel to adopt. */
        {"cch-adopt-scan-conventional-target", 1, 0, 0, 0, 0, 0, 0, A, A, 0x13U, 0},
        /* An imported map is positional: an unparseable row 1 stores 0 on purpose to keep LCN numbering, so slot 0
           alone cannot be read as "nothing imported". The list is operator intent and must survive the broadcast. */
        {"cch-adopt-plain-placeholder-row", 0, 1, 0, 40, 0, 0, 0, A, A, 0x13U, 0},
        /* A long learned list must not be truncated to the single slot this writer seeds. */
        {"cch-adopt-scan-long-list", 1, 1, 0, 40, park, park, park, A, A, 0x13U, 0},
        /* A candidate added to or deleted from this site's hunt list is not its control channel. */
        {"cch-adopt-scan-add", 1, 1, 0, 1, park, park, park, A, A, 0x0BU, 0},
        {"cch-adopt-scan-del", 1, 1, 0, 1, park, park, park, A, A, 0x07U, 0},
        {"cch-adopt-plain-del", 0, 1, 0, 0, 0, 0, 0, A, A, 0x07U, 0},
        /* Another site's control channel, whatever the flag. */
        {"cch-adopt-scan-other-site-curr", 1, 1, 0, 1, park, park, park, A, B, 0x23U, 0},
        {"cch-adopt-plain-other-site-new", 0, 1, 0, 0, 0, 0, 0, A, B, 0x13U, 0},
        /* No site latched (no SITE_INFO or SRV_INFO yet): nothing says the CCH_INFO is this site's. */
        {"cch-adopt-plain-no-site", 0, 1, 0, 0, 0, 0, 0, 0U, A, 0x13U, 0},
        /* The standard asserts one flag at a time: a message with two is not trusted. */
        {"cch-adopt-scan-two-flags", 1, 1, 0, 1, park, park, park, A, A, 0x33U, 0},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc |= run_cch_dfa_adoption_case(&cases[i]);
    }
    return rc;
}

/*
 * Plain -T, unseeded: the first CCH_INFO heard names another site, and is not adopted (nor pinned into the hunt map);
 * this site's Curr that follows is, and pins the control channel.
 */
static int
test_cch_dfa_first_cch_info_of_another_site(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    reset_assignment_capture();
    opts->trunk_enable = 1;
    decode_dfa_site_info(opts, state, CCH_SITE_A);
    g_mapped_channel = 0x1221U;
    g_mapped_channel_freq = 853000000L;
    decode_dfa_cch_info(opts, state, CCH_SITE_B, 0x13U, 0x1221U, 0x2332U);
    int rc = 0;
    rc |= expect_int("cch-first-other-site-lcn0", (int)state->trunk_lcn_freq[0], 0);
    rc |= expect_int("cch-first-other-site-cc", (int)state->trunk_cc_freq, 0);
    rc |= expect_int("cch-first-other-site-count", state->lcn_freq_count, 0);

    g_mapped_channel = 0x1001U;
    g_mapped_channel_freq = 852000000L;
    decode_dfa_cch_info(opts, state, CCH_SITE_A, 0x23U, 0x1001U, 0x2002U);
    rc |= expect_int("cch-then-this-site-lcn0", (int)state->trunk_lcn_freq[0], (int)852000000L);
    rc |= expect_int("cch-then-this-site-cc", (int)state->trunk_cc_freq, (int)852000000L);
    rc |= expect_int("cch-then-this-site-count", state->lcn_freq_count, 1);

    set_parked_scan_target_ctx(0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Control: a channel-notation CCH_INFO, even this site's Curr, adopts nothing (as before): only the DFA layout does. */
static int
test_cch_channel_notation_adopts_nothing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[160];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    reset_assignment_capture();
    opts->trunk_enable = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x18U);
    write_bits_u64(bits, 8U, CCH_SITE_A, 24U); // channel notation (RCN 0)
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    g_mapped_channel = 0x123U;
    g_mapped_channel_freq = 852000000L;
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x1AU);
    write_bits_u64(bits, 8U, CCH_SITE_A, 24U);
    write_bits_u64(bits, 32U, 0x20U, 6U); // Curr
    write_bits_u64(bits, 38U, 0x123U, 10U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    int rc = 0;
    rc |= expect_int("cch-channel-notation-this-site", (int)state->nxdn_site.location_id, CCH_SITE_A);
    rc |= expect_int("cch-channel-notation-no-adoption", (int)state->trunk_cc_freq, 0);
    rc |= expect_int("cch-channel-notation-no-lcn", (int)state->trunk_lcn_freq[0], 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/*
 * The #748 case on NXDN: the voice channel F the receiver follows is also site B's control channel. B's SITE_INFO
 * heard there neither moves this site nor its parameters, B's CCH_INFO Curr naming F is not adopted, and the DISC that
 * ends the call returns to this site's control channel, not to F.
 */
static int
test_cch_dfa_foreign_cc_on_followed_channel(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t disc[96];
    const long int cc_a = 851012500L;
    const long int freq_f = 853000000L;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    reset_assignment_capture();
    opts->trunk_enable = 1;
    decode_dfa_site_info(opts, state, CCH_SITE_A); // on A's control channel
    state->p25_cc_freq = cc_a;                     // anchored from the tuner; no LCN list (unseeded plain -T)
    state->trunk_cc_freq = cc_a;
    const uint32_t generation = state->nxdn_ca.generation;
    opts->trunk_is_tuned = 1; // a grant followed to F
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq_f;

    decode_dfa_site_info(opts, state, CCH_SITE_B);
    int rc = 0;
    rc |= expect_int("foreign-cc-site-kept", (int)state->nxdn_site.location_id, CCH_SITE_A);
    rc |= expect_int("foreign-cc-parameters-kept", (int)state->nxdn_ca.generation, (int)generation);
    rc |= expect_int("foreign-cc-parameters-site", (int)state->nxdn_ca.location_id, CCH_SITE_A);

    g_mapped_channel = 0x1221U;
    g_mapped_channel_freq = freq_f;
    decode_dfa_cch_info(opts, state, CCH_SITE_B, 0x23U, 0x1221U, 0x2332U);
    rc |= expect_int("foreign-cc-not-adopted-p25", (int)state->p25_cc_freq, (int)cc_a);
    rc |= expect_int("foreign-cc-not-adopted-trunk", (int)state->trunk_cc_freq, (int)cc_a);
    rc |= expect_int("foreign-cc-not-in-hunt-map", (int)state->trunk_lcn_freq[0], 0);

    DSD_MEMSET(disc, 0, sizeof(disc));
    set_message_type(disc, 0x11U);
    NXDN_Elements_Content_decode(opts, state, disc, sizeof(disc));
    rc |= expect_int("foreign-cc-disc-returns", g_tune_cc_calls, 1);
    rc |= expect_int("foreign-cc-disc-returns-to-a", (int)g_tune_cc_freq, (int)cc_a);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int g_scan_activity_calls;
static uint32_t g_scan_activity_target;
static uint32_t g_scan_activity_source;
static int g_scan_activity_is_private;
static int g_scan_activity_encrypted;
static int g_scan_activity_data_call;

static void
capture_scan_nxdn_conventional_activity(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source,
                                        int is_private, int encrypted, int data_call) {
    (void)opts;
    (void)state;
    g_scan_activity_calls++;
    g_scan_activity_target = target;
    g_scan_activity_source = source;
    g_scan_activity_is_private = is_private;
    g_scan_activity_encrypted = encrypted;
    g_scan_activity_data_call = data_call;
}

static void
reset_scan_activity_capture(void) {
    g_scan_activity_calls = 0;
    g_scan_activity_target = 0;
    g_scan_activity_source = 0;
    g_scan_activity_is_private = 0;
    g_scan_activity_encrypted = 0;
    g_scan_activity_data_call = 0;

    dsd_trunk_scan_hooks hooks = {0};
    hooks.nxdn_conventional_activity = capture_scan_nxdn_conventional_activity;
    dsd_trunk_scan_hooks_set(&hooks);
}

/*
 * A conventional NXDN scan target holds its park on decoded activity. Data traffic counts:
 * SDCALL and DCALL headers are the only data elements carrying a call identity, so they are
 * what the coordinator can run through talkgroup policy.
 */
static int
run_data_header_scan_activity_case(const char* tag, uint8_t message_type, uint8_t confirmed, uint8_t call_type,
                                   uint8_t cipher, uint16_t source, uint16_t target, int expect_calls,
                                   int expect_private, int expect_encrypted) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[128];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    reset_assignment_capture();
    reset_scan_activity_capture();

    set_message_type(bits, message_type);
    write_bits_u64(bits, 16U, call_type, 3U);
    write_bits_u64(bits, 24U, source, 16U);
    write_bits_u64(bits, 40U, target, 16U);
    write_bits_u64(bits, 56U, cipher, 2U);
    write_bits_u64(bits, 68U, 2U, 4U); /* block count */

    /* The element decoder is only ever handed CRC-verified content, so what admits a data header
     * to the scan hold is whether that CRC evidence has confirmed the transmission yet
     * (issue #398). */
    state->nxdn_confirmed = confirmed;

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    char label[96];
    int rc = 0;
    DSD_SNPRINTF(label, sizeof label, "%s-calls", tag);
    rc |= expect_int(label, g_scan_activity_calls, expect_calls);
    if (expect_calls > 0) {
        DSD_SNPRINTF(label, sizeof label, "%s-target", tag);
        rc |= expect_int(label, (int)g_scan_activity_target, (int)target);
        DSD_SNPRINTF(label, sizeof label, "%s-source", tag);
        rc |= expect_int(label, (int)g_scan_activity_source, (int)source);
        DSD_SNPRINTF(label, sizeof label, "%s-private", tag);
        rc |= expect_int(label, g_scan_activity_is_private, expect_private);
        DSD_SNPRINTF(label, sizeof label, "%s-encrypted", tag);
        rc |= expect_int(label, g_scan_activity_encrypted, expect_encrypted);
        DSD_SNPRINTF(label, sizeof label, "%s-data-call", tag);
        rc |= expect_int(label, g_scan_activity_data_call, 1);
    }

    dsd_trunk_scan_hooks_set(NULL);
    free(state);
    free(opts);
    return rc;
}

static int
test_data_call_headers_report_conventional_scan_activity(void) {
    int rc = 0;

    /* Clear group data call over a DCALL header. */
    rc |= run_data_header_scan_activity_case("dcall-group", 0x09U, 1U, 1U, 0U, 1234U, 5678U, 1, 0, 0);
    /* Encrypted private data call: the header's own cipher field is the only classification. */
    rc |= run_data_header_scan_activity_case("dcall-private-enc", 0x09U, 1U, 4U, 1U, 4321U, 8765U, 1, 1, 1);
    /* Short data calls carry the same identity and must hold the target too. */
    rc |= run_data_header_scan_activity_case("sdcall-group", 0x38U, 1U, 1U, 0U, 11U, 22U, 1, 0, 0);
    /* A header whose transmission has not confirmed itself must never park the coordinator. */
    rc |= run_data_header_scan_activity_case("dcall-unconfirmed", 0x09U, 0U, 1U, 0U, 1234U, 5678U, 0, 0, 0);
    rc |= run_data_header_scan_activity_case("sdcall-unconfirmed", 0x38U, 0U, 1U, 0U, 11U, 22U, 0, 0, 0);
    /* Elements without a call identity are not activity reports. */
    rc |= run_data_header_scan_activity_case("sdcall-iv", 0x3AU, 1U, 1U, 0U, 11U, 22U, 0, 0, 0);
    rc |= run_data_header_scan_activity_case("dcall-data-block", 0x0BU, 1U, 1U, 0U, 11U, 22U, 0, 0, 0);

    return rc;
}

static int
test_adj_site_skips_disabled_entries_for_channel_and_dfa_versions(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t ch_bits[128];
    uint8_t dfa_bits[112];
    const uint32_t site1 = (3U << 12U) | 0x011U;
    const uint32_t site2 = (4U << 12U) | 0x022U;
    const uint32_t site3 = (5U << 12U) | 0x033U;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(ch_bits, 0, sizeof(ch_bits));
    DSD_MEMSET(dfa_bits, 0, sizeof(dfa_bits));
    reset_assignment_capture();

    set_message_type(ch_bits, 0x1BU);
    write_bits_u64(ch_bits, 8U, site1, 24U);
    write_bits_u64(ch_bits, 32U, 0x10U, 6U);
    write_bits_u64(ch_bits, 38U, 0x111U, 10U);
    write_bits_u64(ch_bits, 48U, site2, 24U);
    write_bits_u64(ch_bits, 72U, 0x12U, 6U);
    write_bits_u64(ch_bits, 78U, 0x222U, 10U);
    write_bits_u64(ch_bits, 88U, site3, 24U);
    write_bits_u64(ch_bits, 112U, 0x03U, 6U);
    write_bits_u64(ch_bits, 118U, 0x333U, 10U);

    NXDN_Elements_Content_decode(opts, state, ch_bits, sizeof(ch_bits));

    int rc = 0;
    /* An adjacent site's channels are resolved for the log only: none is learned as one of this site's. */
    rc |= expect_int("adj-site-ch-calls", g_channel_to_frequency_display_calls, 2);
    rc |= expect_int("adj-site-ch-first", g_channel_to_frequency_display_channels[0], 0x222);
    rc |= expect_int("adj-site-ch-second", g_channel_to_frequency_display_channels[1], 0x333);
    rc |= expect_int("adj-site-ch-learns-nothing", g_channel_to_frequency_calls, 0);
    rc |= expect_int("adj-site-current-site-preserved", state->nxdn_location_site_code, 0);
    rc |= expect_int("adj-site-current-sys-preserved", state->nxdn_location_sys_code, 0);

    reset_assignment_capture();
    state->nxdn_rcn = 1;
    set_message_type(dfa_bits, 0x1BU);
    write_bits_u64(dfa_bits, 8U, site1, 24U);
    write_bits_u64(dfa_bits, 32U, 0x20U, 6U);
    write_bits_u64(dfa_bits, 38U, 2U, 2U);
    write_bits_u64(dfa_bits, 40U, 0x1771U, 16U);
    write_bits_u64(dfa_bits, 56U, site2, 24U);
    write_bits_u64(dfa_bits, 80U, 0x04U, 6U);
    write_bits_u64(dfa_bits, 86U, 1U, 2U);
    write_bits_u64(dfa_bits, 88U, 0x2882U, 16U);

    NXDN_Elements_Content_decode(opts, state, dfa_bits, sizeof(dfa_bits));

    rc |= expect_int("adj-site-dfa-calls", g_channel_to_frequency_display_calls, 1);
    rc |= expect_int("adj-site-dfa-first", g_channel_to_frequency_display_channels[0], 0x2882);
    rc |= expect_int("adj-site-dfa-learns-nothing", g_channel_to_frequency_calls, 0);
    rc |= expect_int("adj-site-dfa-current-site-preserved", state->nxdn_location_site_code, 0);
    rc |= expect_int("adj-site-dfa-current-sys-preserved", state->nxdn_location_sys_code, 0);

    free(state);
    free(opts);
    return rc;
}

static int
test_sdcall_des_data_decrypts_and_resets(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t header_bits[96];
    uint8_t first_bits[80];
    uint8_t final_bits[80];
    uint8_t encrypted[16];
    static const uint8_t plain[16] = {
        0x12U, 0x34U, 0x56U, 0x78U, 0x9AU, 0xBCU, 0xDEU, 0xF0U, 0x10U, 0x32U, 0x54U, 0x76U, 0x22U, 0x4EU, 0x9CU, 0xA1U,
    };
    const uint8_t key_id = 0x05U;
    const uint64_t des_key = 0x0123456789ABCDEFULL;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    state->event_history_s = (Event_History_I*)calloc(1, sizeof(*state->event_history_s));
    if (state->event_history_s == NULL) {
        DSD_FPRINTF(stderr, "alloc-failed: event_history\n");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(header_bits, 0, sizeof(header_bits));
    DSD_MEMSET(first_bits, 0, sizeof(first_bits));
    DSD_MEMSET(final_bits, 0, sizeof(final_bits));
    reset_datacall_capture();
    reset_crypto_stub_capture();
    g_des_fill_enabled = 1;
    state->keyloader = 1;
    state->rkey_array[key_id] = des_key;

    write_data_call_header_fields(header_bits, 0x38U, 2U, key_id, 0x1234U, 0x4567U, 1U, 0U);
    NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));
    state->data_header_format[0] = 3U;

    xor_payload(encrypted, plain, sizeof(encrypted), 8U, des_stub_byte);
    write_data_payload_frame(first_bits, 0x39U, 1U, 1U, encrypted, 8U);
    write_data_payload_frame(final_bits, 0x39U, 0U, 0U, encrypted + 8U, 8U);
    NXDN_Elements_Content_decode(opts, state, first_bits, sizeof(first_bits));
    NXDN_Elements_Content_decode(opts, state, final_bits, sizeof(final_bits));

    int rc = 0;
    rc |= expect_int("sdcall-des-calls", g_des_calls, 1);
    rc |= expect_u64("sdcall-des-mi", (uint64_t)g_des_mi, 0ULL);
    rc |= expect_u64("sdcall-des-key", (uint64_t)g_des_key, des_key);
    rc |= expect_int("sdcall-des-len", g_des_len, 3); /* two blocks of 16 octets, after the one discarded */
    rc |= expect_string("sdcall-des-event", dsd_event_staged_text(state, 0), "Unknown Data Call Format: 1234;");
    rc |= expect_string("sdcall-des-watchdog", g_datacall_event, "DATA CALL SRC: 4660; TGT: 17767;");
    rc |= expect_int("sdcall-des-src", (int)g_datacall_src, 0x1234);
    rc |= expect_int("sdcall-des-dst", (int)g_datacall_dst, 0x4567);
    rc |= expect_int("sdcall-des-slot", (int)g_datacall_slot, 0);
    rc |= expect_int("sdcall-des-valid-reset", state->data_header_valid[0], 0);
    rc |= expect_int("sdcall-des-blocks-reset", state->data_header_blocks[0], 0);
    rc |= expect_int("sdcall-des-format-reset", state->data_header_format[0], 0);
    rc |= expect_int("sdcall-des-alg-reset", state->payload_algid, 0);
    rc |= expect_int("sdcall-des-keyid-reset", state->payload_keyid, 0);

    free(state->event_history_s);
    free(state);
    free(opts);
    return rc;
}

/* Data DES with an imported zero key decrypts (the import flag makes it a key); with nothing imported it does not. */
static int
test_sdcall_des_imported_zero_key(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t header_bits[96];
    uint8_t final_bits[80];
    uint8_t payload[8] = {0x12U, 0x34U, 0x56U, 0x78U, 0x9AU, 0xBCU, 0xDEU, 0xF0U};
    const uint8_t key_id = 0x05U;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    state->event_history_s = (Event_History_I*)calloc(1, sizeof(*state->event_history_s));
    if (state->event_history_s == NULL) {
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    for (int imported = 1; imported >= 0; imported--) {
        DSD_MEMSET(header_bits, 0, sizeof(header_bits));
        DSD_MEMSET(final_bits, 0, sizeof(final_bits));
        reset_datacall_capture();
        reset_crypto_stub_capture();
        g_des_fill_enabled = 1;
        state->keyloader = 1;
        state->rkey_array_loaded[key_id] = (unsigned char)imported;
        /* One block: Block Count 0 (NXDN TS 1-A Table 6.5-15). */
        write_data_call_header_fields(header_bits, 0x38U, 2U, key_id, 0x1234U, 0x4567U, 0U, 0U);
        NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));
        state->data_header_format[0] = 3U;
        write_data_payload_frame(final_bits, 0x39U, 0U, 0U, payload, 8U);
        NXDN_Elements_Content_decode(opts, state, final_bits, sizeof(final_bits));
        rc |= expect_int(imported ? "sdcall-zero-des-decrypts" : "sdcall-absent-des-refused", g_des_calls, imported);
    }
    free(state->event_history_s);
    free(state);
    free(opts);
    return rc;
}

uint32_t nxdn_crc32_bits(const uint8_t* bits, size_t bit_count);

/* NMEA in a data call (format 0x06): the sentences end where the packet's CRC32 begins, so the checker is handed the
   octets between the opcode and the CRC32 (issue #800 2.4), with the packet verified and the header's reception. */
static int
test_dcall_nmea_length_excludes_crc32(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    static const char sentence[] = "$GPTXT*4F\r\n";
    uint8_t payload[16];
    DSD_MEMSET(payload, 0, sizeof(payload));
    payload[0] = 0x06U;
    DSD_MEMCPY(payload + 1, sentence, sizeof(sentence) - 1U);
    uint8_t crc_bits[12 * 8];
    for (size_t i = 0U; i < 12U; i++) {
        write_bits_u64(crc_bits, i * 8U, payload[i], 8U);
    }
    const uint32_t crc = nxdn_crc32_bits(crc_bits, sizeof(crc_bits));
    payload[12] = (uint8_t)(crc >> 24);
    payload[13] = (uint8_t)(crc >> 16);
    payload[14] = (uint8_t)(crc >> 8);
    payload[15] = (uint8_t)crc;

    uint8_t header_bits[96];
    uint8_t first_bits[80];
    uint8_t final_bits[80];
    DSD_MEMSET(header_bits, 0, sizeof(header_bits));
    DSD_MEMSET(first_bits, 0, sizeof(first_bits));
    DSD_MEMSET(final_bits, 0, sizeof(final_bits));
    write_data_call_header_fields(header_bits, 0x09U, 0U, 0U, 0x0102U, 0x0304U, 1U, 0U);
    NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));
    state->data_header_format[0] = 3U;
    write_data_payload_frame(first_bits, 0x0BU, 1U, 1U, payload, 8U);
    write_data_payload_frame(final_bits, 0x0BU, 0U, 0U, payload + 8U, 8U);
    g_nmea_calls = 0;
    g_nmea_len = -1;
    g_nmea_verified = -1;
    g_nmea_origin = NULL;
    NXDN_Elements_Content_decode(opts, state, first_bits, sizeof(first_bits));
    NXDN_Elements_Content_decode(opts, state, final_bits, sizeof(final_bits));

    int rc = 0;
    rc |= expect_int("dcall-nmea-calls", g_nmea_calls, 1);
    rc |= expect_int("dcall-nmea-len-excludes-crc32", g_nmea_len, 16 - 1 - 4);
    rc |= expect_int("dcall-nmea-verified", g_nmea_verified, 1);
    rc |= expect_int("dcall-nmea-origin", g_nmea_origin == &state->nxdn_data_origin, 1);
    free(state);
    free(opts);
    return rc;
}

/* One clear data packet (NXDN TS 1-A 6.4.1.3/6.4.1.4): a header naming @p count_field (blocks less one, Table 6.5-15)
   and @p pad, then its blocks of @p block_len octets, Block Number and Packet Frame Number counting down to 0 on the
   last (Tables 6.5-16/17). The user octets are opcode 0x06 and an NMEA sentence (opcode 0x07 and the same octets,
   which name the data call instead, with @p other_format), then the Message CRC32 and the pad octets of the last block.
   @p first_blk is the Block Number the first frame carries (count_field when well formed); @p corrupt_crc flips a CRC
   bit. */
typedef struct {
    const char* tag;
    uint8_t header_type;  /* 0x09 DCALL header, 0x38 SDCALL_REQ header */
    uint8_t payload_type; /* 0x0B DCALL user data, 0x39 SDCALL_REQ user data */
    uint8_t format;       /* data_header_format: 1 UDCH, 2 UPCH, 3 FACCH1 */
    int type_d;           /* UDCH blocks of 18 octets (NXDN TS 1-E) */
    int block_len;
    int count_field;
    int pad;
    int first_blk;
    int corrupt_crc;
    int want_nmea;
    int other_format; /* a format the decoder names as the data call's row (nxdn_dcall_handle_crc_ok()) */
    int want_row;     /* the data call's row is published */
} nxdn_packet_case;

static int
run_nxdn_packet_case(const nxdn_packet_case* c) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    /* Event history on, so a packet's notice is published wherever one would be (nxdn_dcall_prepare()). */
    state->event_history_s = (Event_History_I*)calloc(1, sizeof(*state->event_history_s));
    if (state->event_history_s == NULL) {
        free(state);
        free(opts);
        return 1;
    }
    if (c->type_d) {
        DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", "Type-D");
    }

    enum { MAX_OCTETS = 16 * 20 };

    uint8_t packet[MAX_OCTETS];
    DSD_MEMSET(packet, 0, sizeof(packet));
    const int blocks = c->count_field + 1;
    const int crc_len = 4;
    /* The octets the packet carries: user octets, the CRC32, then the last block's pad (left zero). A pad larger than
       a block is laid out the same way, so only the pad guard can refuse it. */
    const int carried = (blocks * c->block_len) - c->pad;
    const int user_len = carried - crc_len;
    packet[0] = c->other_format ? 0x07U : 0x06U;
    packet[1] = (uint8_t)'$';
    for (int i = 2; i < user_len; i++) {
        packet[i] = (uint8_t)('A' + (i % 26));
    }
    uint8_t crc_bits[MAX_OCTETS * 8];
    for (int i = 0; i < user_len; i++) {
        write_bits_u64(crc_bits, (size_t)i * 8U, packet[i], 8U);
    }
    uint32_t crc = nxdn_crc32_bits(crc_bits, (size_t)user_len * 8U);
    if (c->corrupt_crc) {
        crc ^= 0x00010000U;
    }
    packet[user_len] = (uint8_t)(crc >> 24);
    packet[user_len + 1] = (uint8_t)(crc >> 16);
    packet[user_len + 2] = (uint8_t)(crc >> 8);
    packet[user_len + 3] = (uint8_t)crc;

    uint8_t header_bits[96];
    DSD_MEMSET(header_bits, 0, sizeof(header_bits));
    write_data_call_header_fields(header_bits, c->header_type, 0U, 0U, 0x0102U, 0x0304U, (uint8_t)c->count_field,
                                  (uint8_t)c->pad);
    reset_datacall_capture();
    NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));
    state->data_header_format[0] = c->format;
    g_nmea_calls = 0;
    g_nmea_len = -1;
    g_nmea_verified = -1;
    for (int blk = c->first_blk; blk >= 0; blk--) {
        uint8_t frame_bits[16 + (20 * 8)];
        DSD_MEMSET(frame_bits, 0, sizeof(frame_bits));
        const int slot = c->count_field - blk;
        const int at = (slot >= 0 && slot < blocks) ? slot * c->block_len : 0;
        write_data_payload_frame(frame_bits, c->payload_type, (uint8_t)blk, (uint8_t)blk, packet + at,
                                 (size_t)c->block_len);
        NXDN_Elements_Content_decode(opts, state, frame_bits, 16U + ((size_t)c->block_len * 8U));
    }

    int rc = 0;
    char label[96];
    DSD_SNPRINTF(label, sizeof label, "%s-nmea", c->tag);
    rc |= expect_int(label, g_nmea_calls, c->want_nmea);
    if (c->want_nmea) {
        DSD_SNPRINTF(label, sizeof label, "%s-nmea-len", c->tag);
        rc |= expect_int(label, g_nmea_len, user_len - 1);
        DSD_SNPRINTF(label, sizeof label, "%s-nmea-verified", c->tag);
        rc |= expect_int(label, g_nmea_verified, 1);
    }
    /* A packet of another format that completes names its data call; an NMEA one hands its sentences on instead, and
       one refused or failing its CRC names none. */
    DSD_SNPRINTF(label, sizeof label, c->want_row ? "%s-row" : "%s-no-row", c->tag);
    rc |= expect_string(label, g_datacall_event, c->want_row ? "DATA CALL SRC: 258; TGT: 772;" : "");
    free(state->event_history_s);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Block Count carries the blocks less one (NXDN TS 1-A Table 6.5-15), so a header with 0 announces one block and its
   one frame (Block Number 0) completes the packet, on each channel a data call uses: UDCH (20 octets, 18 in Type-D),
   UPCH (14) and FACCH1 (8). The pad octets are the last block's: more than one block holds is refused. */
static int
test_data_call_block_count_and_pad(void) {
    static const nxdn_packet_case cases[] = {
        {"dcall-udch-1", 0x09U, 0x0BU, 1U, 0, 20, 0, 4, 0, 0, 1, 0, 0},
        {"dcall-type-d-1", 0x09U, 0x0BU, 1U, 1, 18, 0, 2, 0, 0, 1, 0, 0},
        {"sdcall-upch-1", 0x38U, 0x39U, 2U, 0, 14, 0, 0, 0, 0, 1, 0, 0},
        {"sdcall-facch1-1", 0x38U, 0x39U, 3U, 0, 8, 0, 0, 0, 0, 1, 0, 0},
        {"dcall-udch-2", 0x09U, 0x0BU, 1U, 0, 20, 1, 7, 1, 0, 1, 0, 0},
        {"dcall-udch-16", 0x09U, 0x0BU, 1U, 0, 20, 15, 3, 15, 0, 1, 0, 0},
        {"dcall-udch-16-full-pad", 0x09U, 0x0BU, 1U, 0, 20, 15, 20, 15, 0, 1, 0, 0},
        {"sdcall-upch-16", 0x38U, 0x39U, 2U, 0, 14, 15, 14, 15, 0, 1, 0, 0},
        /* A header announcing one block, then a frame naming Block Number 1: no such block. */
        {"dcall-udch-1-blk1", 0x09U, 0x0BU, 1U, 0, 20, 0, 4, 1, 0, 0, 0, 0},
        /* Pads larger than the last block: refused, even where the CRC sits where the pad puts it. */
        {"dcall-udch-pad21", 0x09U, 0x0BU, 1U, 0, 20, 1, 21, 1, 0, 0, 0, 0},
        {"sdcall-upch-pad15", 0x38U, 0x39U, 2U, 0, 14, 1, 15, 1, 0, 0, 0, 0},
        {"sdcall-facch1-pad9", 0x38U, 0x39U, 3U, 0, 8, 2, 9, 2, 0, 0, 0, 0},
        {"dcall-type-d-pad19", 0x09U, 0x0BU, 1U, 1, 18, 1, 19, 1, 0, 0, 0, 0},
        /* A Message CRC that does not match. */
        {"dcall-udch-1-bad-crc", 0x09U, 0x0BU, 1U, 0, 20, 0, 4, 0, 1, 0, 0, 0},
        {"sdcall-facch1-1-bad-crc", 0x38U, 0x39U, 3U, 0, 8, 0, 0, 0, 1, 0, 0, 0},
        /* The same packets in a format the decoder names as the data call's row, event history on: the good ones name
           it (the capture sees a notice), the refused and failed ones do not. */
        {"dcall-udch-1-other", 0x09U, 0x0BU, 1U, 0, 20, 0, 4, 0, 0, 0, 1, 1},
        {"sdcall-facch1-1-other", 0x38U, 0x39U, 3U, 0, 8, 0, 0, 0, 0, 0, 1, 1},
        {"dcall-udch-1-blk1-other", 0x09U, 0x0BU, 1U, 0, 20, 0, 4, 1, 0, 0, 1, 0},
        {"dcall-udch-pad21-other", 0x09U, 0x0BU, 1U, 0, 20, 1, 21, 1, 0, 0, 1, 0},
        {"sdcall-facch1-pad9-other", 0x38U, 0x39U, 3U, 0, 8, 2, 9, 2, 0, 0, 1, 0},
        {"dcall-udch-1-bad-crc-other", 0x09U, 0x0BU, 1U, 0, 20, 0, 4, 0, 1, 0, 1, 0},
        {"sdcall-facch1-1-bad-crc-other", 0x38U, 0x39U, 3U, 0, 8, 0, 0, 0, 1, 0, 1, 0},
    };
    int rc = 0;
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc |= run_nxdn_packet_case(&cases[i]);
    }
    return rc;
}

/* A one-block FACCH1 packet (8 octets) with the CRC32 and @p pad pad octets leaves 4 - pad user octets: the data call's
   row names only those, never a CRC octet as user data. */
static int
run_short_user_data_case(int pad, const char* want_event) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    state->event_history_s = (Event_History_I*)calloc(1, sizeof(*state->event_history_s));
    if (state->event_history_s == NULL) {
        free(state);
        free(opts);
        return 1;
    }
    uint8_t block[8];
    DSD_MEMSET(block, 0, sizeof(block));
    const int user_len = 8 - pad - 4;
    for (int i = 0; i < user_len; i++) {
        block[i] = (uint8_t)(0x41 + i);
    }
    uint8_t crc_bits[8 * 8];
    for (int i = 0; i < user_len; i++) {
        write_bits_u64(crc_bits, (size_t)i * 8U, block[i], 8U);
    }
    const uint32_t crc = nxdn_crc32_bits(crc_bits, (size_t)user_len * 8U);
    block[user_len] = (uint8_t)(crc >> 24);
    block[user_len + 1] = (uint8_t)(crc >> 16);
    block[user_len + 2] = (uint8_t)(crc >> 8);
    block[user_len + 3] = (uint8_t)crc;

    uint8_t header_bits[96];
    uint8_t frame_bits[80];
    DSD_MEMSET(header_bits, 0, sizeof(header_bits));
    DSD_MEMSET(frame_bits, 0, sizeof(frame_bits));
    reset_datacall_capture();
    write_data_call_header_fields(header_bits, 0x38U, 0U, 0U, 0x0102U, 0x0304U, 0U, (uint8_t)pad);
    NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));
    state->data_header_format[0] = 3U;
    write_data_payload_frame(frame_bits, 0x39U, 0U, 0U, block, sizeof(block));
    NXDN_Elements_Content_decode(opts, state, frame_bits, sizeof(frame_bits));

    char label[64];
    DSD_SNPRINTF(label, sizeof label, "short-user-data-pad%d-event", pad);
    int rc = expect_string(label, dsd_event_staged_text(state, 0), want_event);
    DSD_SNPRINTF(label, sizeof label, "short-user-data-pad%d-row", pad);
    rc |= expect_string(label, g_datacall_event, "DATA CALL SRC: 258; TGT: 772;");
    free(state->event_history_s);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_data_call_short_user_data(void) {
    int rc = 0;
    rc |= run_short_user_data_case(4, "Data Call With No User Data;");
    rc |= run_short_user_data_case(3, "Unknown Data Call Format: 41;");
    rc |= run_short_user_data_case(2, "Unknown Data Call Format: 4142;");
    return rc;
}

static int
test_dcall_aes_data_decrypts_with_manual_key_and_iv(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t header_bits[160];
    uint8_t first_bits[80];
    uint8_t final_bits[80];
    uint8_t encrypted[16];
    char output[512];
    dsd_test_capture_stderr cap;
    static const uint8_t plain[16] = {
        0xABU, 0xCDU, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U, 0x99U, 0xAAU, 0x3BU, 0x9BU, 0x17U, 0xDDU,
    };
    static const uint8_t expected_key[32] = {
        0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U, 0x11U, 0x12U, 0x13U, 0x14U, 0x15U, 0x16U, 0x17U, 0x18U,
        0x21U, 0x22U, 0x23U, 0x24U, 0x25U, 0x26U, 0x27U, 0x28U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
    };
    const uint8_t key_id = 0x11U;
    const uint64_t iv = 0x0102030405060708ULL;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    state->event_history_s = (Event_History_I*)calloc(1, sizeof(*state->event_history_s));
    if (state->event_history_s == NULL) {
        DSD_FPRINTF(stderr, "alloc-failed: event_history\n");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(header_bits, 0, sizeof(header_bits));
    DSD_MEMSET(first_bits, 0, sizeof(first_bits));
    DSD_MEMSET(final_bits, 0, sizeof(final_bits));
    reset_datacall_capture();
    reset_crypto_stub_capture();
    g_aes_fill_enabled = 1;
    opts->show_keys = 1;
    state->keyloader = 0;
    state->K1 = 0x0102030405060708ULL;
    state->K2 = 0x1112131415161718ULL;
    state->K3 = 0x2122232425262728ULL;
    state->K4 = 0ULL;

    write_data_call_header_fields(header_bits, 0x09U, 3U, key_id, 0x0201U, 0x0302U, 1U, 0U);
    write_bits_u64(header_bits, 88U, iv, 64U);
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_nxdn_dcall_aes") != 0) {
        DSD_FPRINTF(stderr, "capture stderr begin failed\n");
        free(state->event_history_s);
        free(state);
        free(opts);
        return 1;
    }
    NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));
    state->data_header_format[0] = 3U;

    xor_payload(encrypted, plain, sizeof(encrypted), 16U, aes_stub_byte);
    write_data_payload_frame(first_bits, 0x0BU, 1U, 1U, encrypted, 8U);
    write_data_payload_frame(final_bits, 0x0BU, 0U, 0U, encrypted + 8U, 8U);
    NXDN_Elements_Content_decode(opts, state, first_bits, sizeof(first_bits));
    NXDN_Elements_Content_decode(opts, state, final_bits, sizeof(final_bits));
    if (dsd_test_capture_stderr_end(&cap) != 0 || read_capture_file(cap.path, output, sizeof output) != 0) {
        DSD_FPRINTF(stderr, "capture stderr read failed\n");
        (void)remove(cap.path);
        free(state->event_history_s);
        free(state);
        free(opts);
        return 1;
    }
    (void)remove(cap.path);

    const uint8_t zero_iv[16] = {0};
    int rc = 0;
    rc |= expect_int("dcall-aes-calls", g_aes_calls, 1);
    rc |= expect_int("dcall-aes-key-size", g_aes_key_size, DSD_AES_KEY_256);
    rc |= expect_int("dcall-aes-blocks", g_aes_blocks, 2); /* one block of 16 octets, after the one discarded */
    rc |= expect_bytes("dcall-aes-key", g_aes_key, expected_key, sizeof(expected_key));
    rc |= expect_contains("dcall-aes-reveal-full-key", output,
                          "Key: 0102030405060708111213141516171821222324252627280000000000000000;");
    rc |= expect_string("dcall-aes-event", dsd_event_staged_text(state, 0), "Unknown Data Call Format: ABCD;");
    rc |= expect_string("dcall-aes-watchdog", g_datacall_event, "DATA CALL SRC: 513; TGT: 770;");
    rc |= expect_int("dcall-aes-src", (int)g_datacall_src, 0x0201);
    rc |= expect_int("dcall-aes-dst", (int)g_datacall_dst, 0x0302);
    rc |= expect_int("dcall-aes-valid-reset", state->data_header_valid[0], 0);
    rc |= expect_int("dcall-aes-alg-reset", state->payload_algid, 0);
    rc |= expect_int("dcall-aes-keyid-reset", state->payload_keyid, 0);
    rc |= expect_u64("dcall-aes-mi-reset", (uint64_t)state->payload_mi, 0ULL);
    rc |= expect_bytes("dcall-aes-iv-reset", state->aes_ivR, zero_iv, sizeof(zero_iv));

    free(state->event_history_s);
    free(state);
    free(opts);
    return rc;
}

static void
write_arib_vcall_fields(uint8_t* bits, uint8_t message_type, uint8_t mfid, uint8_t cc_option, uint8_t call_type,
                        uint8_t voice_call_option, uint16_t source, uint16_t destination, uint8_t cipher_type,
                        uint8_t key_id) {
    set_extended_message_type(bits, message_type);
    write_bits_u64(bits, 8U, mfid, 8U);
    write_bits_u64(bits, 16U, cc_option, 8U);
    write_bits_u64(bits, 24U, call_type, 3U);
    write_bits_u64(bits, 27U, voice_call_option, 5U);
    write_bits_u64(bits, 32U, source, 16U);
    write_bits_u64(bits, 48U, destination, 16U);
    write_bits_u64(bits, 64U, cipher_type, 2U);
    write_bits_u64(bits, 66U, key_id, 6U);
}

static void
write_vcall_fields(uint8_t* bits, uint8_t message_type, uint8_t cc_option, uint8_t call_type, uint8_t voice_call_option,
                   uint16_t source, uint16_t destination, uint8_t cipher_type, uint8_t key_id) {
    set_message_type(bits, message_type);
    write_bits_u64(bits, 8U, cc_option, 8U);
    write_bits_u64(bits, 16U, call_type, 3U);
    write_bits_u64(bits, 19U, voice_call_option, 5U);
    write_bits_u64(bits, 24U, source, 16U);
    write_bits_u64(bits, 40U, destination, 16U);
    write_bits_u64(bits, 56U, cipher_type, 2U);
    write_bits_u64(bits, 58U, key_id, 6U);
}

static void
write_assignment_fields(uint8_t* bits, uint8_t message_type, uint8_t cc_option, uint8_t call_type,
                        uint8_t voice_call_option, uint16_t source, uint16_t destination, uint16_t channel,
                        uint16_t ofn) {
    set_message_type(bits, message_type);
    write_bits_u64(bits, 8U, cc_option, 8U);
    write_bits_u64(bits, 16U, call_type, 3U);
    write_bits_u64(bits, 19U, voice_call_option, 5U);
    write_bits_u64(bits, 24U, source, 16U);
    write_bits_u64(bits, 40U, destination, 16U);
    write_bits_u64(bits, 62U, channel, 10U);
    if (ofn != 0U) {
        write_bits_u64(bits, 64U, ofn, 16U);
    }
}

static void
write_vcall_iv_fields(uint8_t* bits, uint64_t iv) {
    set_message_type(bits, 0x03U);
    write_bits_u64(bits, 8U, iv, 64U);
}

static int
test_arib_vcall_uses_shifted_fields(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    /* A VCALL publishes once its transmission is confirmed; in the decoder the CRC that
     * carries the VCALL does that in the same frame (issue #398). */
    state->nxdn_confirmed = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));

    write_arib_vcall_fields(bits, 0xE1U, 0xABU, 0xA0U, 1U, 2U, 0x1234U, 0x4567U, 1U, 0x2AU);

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("arib-vcall-cc-option", state->NxdnElementsContent.CCOption, 0xA0);
    rc |= expect_int("arib-vcall-call-type", state->NxdnElementsContent.CallType, 1);
    rc |= expect_int("arib-vcall-voice-option", state->NxdnElementsContent.VoiceCallOption, 2);
    rc |= expect_int("arib-vcall-src", state->NxdnElementsContent.SourceUnitID, 0x1234);
    rc |= expect_int("arib-vcall-dst", state->NxdnElementsContent.DestinationID, 0x4567);
    rc |= expect_int("arib-vcall-cipher", state->NxdnElementsContent.CipherType, 1);
    rc |= expect_int("arib-vcall-key", state->NxdnElementsContent.KeyID, 0x2A);
    dsd_call_snapshot call;
    rc |= expect_int("arib-vcall-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("arib-vcall-source", call.ota_source_id, 0x1234U);
    rc |= expect_u64("arib-vcall-target", call.ota_target_id, 0x4567U);
    rc |= expect_int("arib-vcall-kind", call.kind, DSD_CALL_KIND_GROUP_VOICE);
    rc |= expect_int("arib-vcall-key-state", state->nxdn_key, 0x2A);
    rc |= expect_int("arib-vcall-encrypted", state->dmr_encL, 1);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_vcall_des_keyloader_and_iv_signal(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    uint8_t iv_bits[96];
    const uint8_t key_id = 0x2AU;
    const uint64_t des_key = 0x0123456789ABCDEFULL;
    const uint64_t iv = 0x1122334455667788ULL;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(iv_bits, 0, sizeof(iv_bits));

    state->keyloader = 1;
    state->rkey_array[key_id] = des_key;
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 2U, key_id);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("vcall-des-cipher", state->nxdn_cipher_type, 2);
    rc |= expect_int("vcall-des-key-id", state->nxdn_key, key_id);
    rc |= expect_u64("vcall-des-key", (uint64_t)state->R, des_key);
    rc |= expect_int("vcall-des-current-frame", state->NxdnElementsContent.PartOfCurrentEncryptedFrame, 1);
    rc |= expect_int("vcall-des-next-frame", state->NxdnElementsContent.PartOfNextEncryptedFrame, 2);
    rc |= expect_int("vcall-des-unmutes-loaded-key", state->dmr_encL, 0);

    write_vcall_iv_fields(iv_bits, iv);
    NXDN_Elements_Content_decode(opts, state, iv_bits, sizeof(iv_bits));
    rc |= expect_u64("vcall-des-iv", (uint64_t)state->nxdn_payload_mi, iv);
    rc |= expect_int("vcall-des-new-iv", state->nxdn_session.iv_waits, 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_vcall_scrambler_keyloader_uses_active_nxdn48_profile(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    const uint8_t key_id = 0x2AU;
    const uint64_t scrambler_key = 0x5A5AU;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    opts->frame_nxdn48 = 1;
    opts->frame_nxdn96 = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    state->keyloader = 1;
    state->rkey_array[key_id] = scrambler_key;
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 1U, key_id);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("vcall-scrambler-active-variant", dsd_frame_sync_active_nxdn_variant(opts, state),
                     DSD_NXDN_VARIANT_48);
    rc |= expect_int("vcall-scrambler-cipher", state->nxdn_cipher_type, 1);
    rc |= expect_u64("vcall-scrambler-key", (uint64_t)state->R, scrambler_key);
    rc |= expect_int("vcall-scrambler-unmutes-loaded-key", state->dmr_encL, 0);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_vcall_aes_keyloader_and_iv_signal(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    uint8_t iv_bits[96];
    const uint8_t key_id = 0x13U;
    const uint64_t a1 = 0x0102030405060708ULL;
    const uint64_t a2 = 0x1112131415161718ULL;
    const uint64_t a3 = 0x2122232425262728ULL;
    const uint64_t a4 = 0x3132333435363738ULL;
    const uint64_t iv = 0xA1A2A3A4A5A6A7A8ULL;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    /* A VCALL publishes once its transmission is confirmed; in the decoder the CRC that
     * carries the VCALL does that in the same frame (issue #398). */
    state->nxdn_confirmed = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(iv_bits, 0, sizeof(iv_bits));

    state->keyloader = 1;
    state->rkey_array[key_id + 0x000U] = a1;
    state->rkey_array[key_id + 0x101U] = a2;
    state->rkey_array[key_id + 0x201U] = a3;
    state->rkey_array[key_id + 0x301U] = a4;
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 3U, key_id);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("vcall-aes-cipher", state->nxdn_cipher_type, 3);
    rc |= expect_int("vcall-aes-key-id", state->nxdn_key, key_id);
    rc |= expect_u64("vcall-aes-a1", (uint64_t)state->A1[0], a1);
    rc |= expect_u64("vcall-aes-a2", (uint64_t)state->A2[0], a2);
    rc |= expect_u64("vcall-aes-a3", (uint64_t)state->A3[0], a3);
    rc |= expect_u64("vcall-aes-a4", (uint64_t)state->A4[0], a4);
    rc |= expect_int("vcall-aes-loaded", state->aes_key_loaded[0], 1);
    rc |= expect_u64("vcall-aes-display-key", (uint64_t)state->R, a1);
    rc |= expect_int("vcall-aes-unmutes-loaded-key", state->dmr_encL, 0);
    rc |= expect_int("vcall-aes-key-byte-0", state->aes_key[0], 0x01);
    rc |= expect_int("vcall-aes-key-byte-31", state->aes_key[31], 0x38);

    write_vcall_iv_fields(iv_bits, iv);
    NXDN_Elements_Content_decode(opts, state, iv_bits, sizeof(iv_bits));
    rc |= expect_u64("vcall-aes-iv", (uint64_t)state->nxdn_payload_mi, iv);
    rc |= expect_int("vcall-aes-new-iv", state->nxdn_session.iv_waits, 1);
    dsd_call_snapshot call;
    rc |= expect_int("vcall-aes-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("vcall-aes-canonical-decryptable", call.crypto, DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_int("vcall-aes-canonical-audio", call.audio_permitted, 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* An imported key is present by its import flags, an all-zero one included, as the same value entered directly is;
 * a key ID nothing was imported for is still refused. */
/* The key a call reports is the one its cipher selected. A scrambler call on NXDN48 whose key ID 0x2A holds no key
 * takes the destination's key (0x4567); another destination's scalar key at 0x12B sits on 0x2A's first AES cell
 * (0x2A + 0x101) and must not make 0x2A read as keyed. An AES call needs all four segments at its key ID: a scalar
 * alone there is no AES key. */
/* AES is usable only at its full width. With nothing at the call's key ID 0x13 and only an imported zero scalar at
 * ID 0, the AES fallback to key 0 finds one segment, not four: the call stays muted and undecryptable. */
static int
test_vcall_aes_fallback_needs_a_full_key(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    dsd_call_snapshot call;
    state->nxdn_confirmed = 1;
    state->keyloader = 1;
    state->rkey_array_loaded[0x00U] = 1U;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 3U, 0x13U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("aes-narrow-fallback-not-loaded", state->aes_key_loaded[0], 0);
    rc |= expect_int("aes-narrow-fallback-muted", state->dmr_encL, 1);
    rc |= expect_int("aes-narrow-fallback-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("aes-narrow-fallback-not-decryptable", call.crypto != DSD_CALL_CRYPTO_DECRYPTABLE, 1);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* VCALL and VCALL_IV load the same key and the call reports it: with only a scalar at the signalled ID 0x13 and a
 * complete AES key at 0, both load key 0, and the report says 0 throughout. */
static int
test_vcall_iv_keeps_the_vcall_key_choice(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    uint8_t iv_bits[96];
    static const uint64_t key0[4] = {0x0102030405060708ULL, 0x1112131415161718ULL, 0x2122232425262728ULL,
                                     0x3132333435363738ULL};
    static const int offsets[4] = {0x000, 0x101, 0x201, 0x301};
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    dsd_call_snapshot call;
    state->nxdn_confirmed = 1;
    state->keyloader = 1;
    for (int i = 0; i < 4; i++) {
        state->rkey_array[offsets[i]] = key0[i];
        state->rkey_array_loaded[offsets[i]] = 1U;
    }
    state->rkey_array[0x13U] = 0x5555ULL;
    state->rkey_array_loaded[0x13U] = 1U;
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(iv_bits, 0, sizeof(iv_bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 3U, 0x13U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_u64("vcall-loads-key-0", (uint64_t)state->A1[0], key0[0]);
    rc |= expect_int("vcall-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("vcall-reports-key-0", call.key_selection.effective_id, 0);

    write_vcall_iv_fields(iv_bits, 0xA1A2A3A4A5A6A7A8ULL);
    NXDN_Elements_Content_decode(opts, state, iv_bits, sizeof(iv_bits));
    rc |= expect_u64("vcall-iv-keeps-key-0", (uint64_t)state->A1[0], key0[0]);
    rc |= expect_u64("vcall-iv-keeps-key-0-last-word", (uint64_t)state->A4[0], key0[3]);
    rc |= expect_int("vcall-iv-key-loaded", state->aes_key_loaded[0], 1);
    rc |= expect_int("vcall-iv-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("vcall-iv-reports-key-0", call.key_selection.effective_id, 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_vcall_reports_the_key_its_cipher_selected(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    dsd_call_snapshot call;

    state->nxdn_confirmed = 1;
    opts->frame_nxdn48 = 1;
    opts->frame_nxdn96 = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    state->keyloader = 1;
    state->rkey_array[0x4567U] = 0x1234U;
    state->rkey_array_loaded[0x4567U] = 1U;
    state->rkey_array[0x12BU] = 0x0777U;
    state->rkey_array_loaded[0x12BU] = 1U;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 1U, 0x2AU);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_u64("scrambler-loads-destination-key", (uint64_t)state->R, 0x1234U);
    rc |= expect_int("scrambler-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("scrambler-reports-destination-source", call.key_selection.source, DSD_CALL_KEY_DESTINATION);
    rc |= expect_int("scrambler-reports-destination-key", call.key_selection.effective_id, 0x4567);
    dsd_state_ext_free_all(state);

    DSD_MEMSET(state, 0, sizeof(*state));
    opts->frame_nxdn48 = 0;
    opts->frame_nxdn96 = 0;
    state->nxdn_confirmed = 1;
    state->keyloader = 1;
    state->rkey_array[0x13U] = 0x0101010101010101ULL;
    state->rkey_array_loaded[0x13U] = 1U;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 3U, 0x13U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("aes-scalar-only-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("aes-scalar-only-not-signaled", call.key_selection.source, DSD_CALL_KEY_DEFAULT);
    rc |= expect_int("aes-scalar-only-reports-key-0", call.key_selection.effective_id, 0);
    rc |= expect_u64("aes-scalar-only-loads-key-0", (uint64_t)state->A1[0], 0U);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/*
 * A Type-D data call header (SD 0x38 or packet 0x09) names its 16-bit addresses, prefix and 11-bit ID (NXDN TS 1-E
 * §6.6.6-§6.6.8). The IDs every policy-keyed consumer reads stay 11-bit -- the scan activity hold, position attribution
 * (dmr_lrrp_*) and the data call's numeric row IDs -- and the row names them under their prefixes, "pp-iiii" (issue
 * #903 D7). A Type-C header's IDs are 16-bit and get no text.
 */
static int
run_type_d_data_header_prefix_case(const char* tag, uint8_t header_type, uint8_t payload_type, int type_d) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    state->event_history_s = (Event_History_I*)calloc(1, sizeof(*state->event_history_s));
    if (state->event_history_s == NULL) {
        DSD_FPRINTF(stderr, "alloc-failed: event_history\n");
        free(state);
        free(opts);
        return 1;
    }
    if (type_d) {
        DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", "Type-D");
    }
    state->nxdn_confirmed = 1;
    reset_datacall_capture();
    reset_scan_activity_capture();

    /* Source prefix 3, ID 100; destination prefix 7, ID 5. Scrambled with no key: the payload fails its CRC and the
       data call's row is written ("Encrypted PDU"). */
    uint8_t header_bits[96];
    uint8_t first_bits[80];
    uint8_t final_bits[80];
    uint8_t payload[16];
    DSD_MEMSET(header_bits, 0, sizeof(header_bits));
    DSD_MEMSET(first_bits, 0, sizeof(first_bits));
    DSD_MEMSET(final_bits, 0, sizeof(final_bits));
    DSD_MEMSET(payload, 0x55, sizeof(payload));
    write_data_call_header_fields(header_bits, header_type, 1U, 0U, 0x1864U, 0x3805U, 1U, 0U);
    NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));

    char label[96];
    int rc = 0;
    const uint32_t want_src = type_d ? 100U : 0x1864U;
    const uint32_t want_dst = type_d ? 5U : 0x3805U;
    DSD_SNPRINTF(label, sizeof label, "%s-lrrp-source", tag);
    rc |= expect_int(label, (int)state->dmr_lrrp_source[0], (int)want_src);
    DSD_SNPRINTF(label, sizeof label, "%s-lrrp-target", tag);
    rc |= expect_int(label, (int)state->dmr_lrrp_target[0], (int)want_dst);
    DSD_SNPRINTF(label, sizeof label, "%s-scan-target", tag);
    rc |= expect_int(label, (int)g_scan_activity_target, (int)want_dst);
    DSD_SNPRINTF(label, sizeof label, "%s-scan-source", tag);
    rc |= expect_int(label, (int)g_scan_activity_source, (int)want_src);

    state->data_header_format[0] = 3U;
    write_data_payload_frame(first_bits, payload_type, 1U, 1U, payload, 8U);
    write_data_payload_frame(final_bits, payload_type, 0U, 0U, payload + 8U, 8U);
    NXDN_Elements_Content_decode(opts, state, first_bits, sizeof(first_bits));
    NXDN_Elements_Content_decode(opts, state, final_bits, sizeof(final_bits));

    DSD_SNPRINTF(label, sizeof label, "%s-row-line", tag);
    rc |= expect_string(label, g_datacall_event,
                        type_d ? "DATA CALL SRC: 03-0100; TGT: 07-0005;" : "DATA CALL SRC: 6244; TGT: 14341;");
    DSD_SNPRINTF(label, sizeof label, "%s-row-source", tag);
    rc |= expect_int(label, (int)g_datacall_src, (int)want_src);
    DSD_SNPRINTF(label, sizeof label, "%s-row-target", tag);
    rc |= expect_int(label, (int)g_datacall_dst, (int)want_dst);
    DSD_SNPRINTF(label, sizeof label, "%s-row-source-text", tag);
    rc |= expect_string(label, g_datacall_src_text, type_d ? "03-0100" : "");
    DSD_SNPRINTF(label, sizeof label, "%s-row-target-text", tag);
    rc |= expect_string(label, g_datacall_dst_text, type_d ? "07-0005" : "");

    dsd_trunk_scan_hooks_set(NULL);
    dsd_state_ext_free_all(state);
    free(state->event_history_s);
    free(state);
    free(opts);
    return rc;
}

static int
test_type_d_data_headers_keep_prefix_text(void) {
    int rc = 0;
    rc |= run_type_d_data_header_prefix_case("type-d-sdcall", 0x38U, 0x39U, 1);
    rc |= run_type_d_data_header_prefix_case("type-d-dcall", 0x09U, 0x0BU, 1);
    rc |= run_type_d_data_header_prefix_case("type-c-sdcall", 0x38U, 0x39U, 0);
    return rc;
}

/* The NXDN48 scrambler's destination-key fallback finds a key filed under a Type-D group's 11-bit ID whatever prefix
 * the call names (issue #903 D7): 03-0005 and 07-0005 both decrypt with key 5, the call's ID stays 5, and the prefix
 * is only the call's text. */
static int
test_type_d_vcall_destination_key_uses_low_id(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    static const uint16_t k_destinations[] = {0x1805U, 0x3805U};
    static const char* const k_texts[] = {"03-0005", "07-0005"};
    for (size_t i = 0U; i < 2U; i++) {
        dsd_state_ext_free_all(state);
        DSD_MEMSET(state, 0, sizeof(*state));
        DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", "Type-D");
        state->nxdn_confirmed = 1;
        opts->frame_nxdn48 = 1;
        opts->frame_nxdn96 = 1;
        state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
        state->keyloader = 1;
        state->rkey_array[5U] = 0x1234U;
        state->rkey_array_loaded[5U] = 1U;
        DSD_MEMSET(bits, 0, sizeof(bits));
        write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1864U, k_destinations[i], 1U, 0x2AU);
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
        dsd_call_snapshot call;
        rc |= expect_u64("type-d-scrambler-loads-destination-key", (uint64_t)state->R, 0x1234U);
        rc |= expect_int("type-d-scrambler-canonical", dsd_call_state_get(state, 0U, &call), 1);
        rc |= expect_int("type-d-scrambler-destination-source", call.key_selection.source, DSD_CALL_KEY_DESTINATION);
        rc |= expect_int("type-d-scrambler-destination-key", call.key_selection.effective_id, 5);
        rc |= expect_int("type-d-scrambler-target-id", (int)call.ota_target_id, 5);
        rc |= expect_int("type-d-scrambler-source-id", (int)call.ota_source_id, 100);
        rc |= expect_string("type-d-scrambler-target-text", call.target_text, k_texts[i]);
        rc |= expect_string("type-d-scrambler-source-text", call.source_text, "03-0100");
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A VCALL of call type 010 (only a TX_REL carries it, TS 1-A Table 6.5-8) names no call: on a clear call, two of them
 * carrying DES key 5 load no key and move neither the live cipher nor the call. */
static int
test_vcall_type_010_changes_no_cipher(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    state->nxdn_confirmed = 1;
    state->keyloader = 1;
    state->rkey_array[5U] = 0x0102030405060708ULL;
    state->rkey_array_loaded[5U] = 1U;
    for (int i = 0; i < 2; i++) {
        DSD_MEMSET(bits, 0, sizeof(bits));
        write_vcall_fields(bits, 0x01U, 0x00U, 1U, 0U, 100U, 200U, 0U, 0U);
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    }
    for (int i = 0; i < 2; i++) {
        DSD_MEMSET(bits, 0, sizeof(bits));
        write_vcall_fields(bits, 0x01U, 0x00U, 2U, 0U, 100U, 200U, 2U, 5U);
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    }
    dsd_call_snapshot call;
    rc |= expect_int("vcall-010-live-cipher", (int)state->nxdn_cipher_type, 0);
    rc |= expect_u64("vcall-010-no-key-loaded", (uint64_t)state->R, 0U);
    rc |= expect_int("vcall-010-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("vcall-010-call-clear", call.crypto, DSD_CALL_CRYPTO_CLEAR);
    rc |= expect_int("vcall-010-call-target", (int)call.ota_target_id, 200);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A Type-D address splits into its prefix and 11-bit ID only on positive Type-D evidence (issue #903): the "Type-D"
 * category a checked SCCH set, on an RTCH2 frame, a Type-C site notwithstanding (there a composite LICH reads as
 * RTCH_C, so an RTCH2 reading is unambiguous). A late-entry FACCH VCALL or data header on an RTCH2 reading before any
 * SCCH, which a composite Type-C channel's shared LICH values also give, keeps the full 16-bit ID with no prefix text,
 * as Type-C does; so does a conventional traffic frame under a "Type-D" category an earlier SCCH left, and an element
 * decoded with no frame on a site Type-C decoded. */
static int
test_type_d_split_needs_positive_evidence(void) {
    static const struct {
        const char* tag;
        uint8_t frame_channel;
        int category;
        int type_c;
        int split;
    } cases[] = {
        {"rtch2-late-entry", NXDN_FRAME_CHANNEL_TYPE_D, 0, 0, 0},
        {"rtch2-checked-scch", NXDN_FRAME_CHANNEL_TYPE_D, 1, 0, 1},
        {"rtch2-type-c-site", NXDN_FRAME_CHANNEL_TYPE_D, 1, 1, 1},
        {"no-frame-type-c-site", NXDN_FRAME_CHANNEL_NONE, 1, 1, 0},
        {"no-frame-checked-scch", NXDN_FRAME_CHANNEL_NONE, 1, 0, 1},
        {"conventional-stale-category", NXDN_FRAME_CHANNEL_TRAFFIC, 1, 0, 0},
        {"composite-stale-category", NXDN_FRAME_CHANNEL_COMPOSITE, 1, 0, 0},
    };

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        dsd_state_ext_free_all(state);
        DSD_MEMSET(state, 0, sizeof(*state));
        state->nxdn_confirmed = 1;
        state->nxdn_frame_channel = cases[i].frame_channel;
        if (cases[i].category) {
            DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", "Type-D");
        }
        state->nxdn_site.type_c = (uint8_t)cases[i].type_c;
        /* The frame's classification (nxdn_frame_classify()): an RTCH2 frame of a value a composite channel shares,
           with no SCCH of its own, reads the Type-D layout on the carrier's fresh evidence, the category above. */
        state->nxdn_frame_type_d =
            (uint8_t)(cases[i].frame_channel == NXDN_FRAME_CHANNEL_TYPE_D && cases[i].category != 0);
        DSD_MEMSET(bits, 0, sizeof(bits));
        write_vcall_fields(bits, 0x01U, 0x00U, 1U, 0U, 0x1864U, 0x1805U, 0U, 0U);
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
        dsd_call_snapshot call;
        const int split = cases[i].split;
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "layout-%s-call", cases[i].tag);
        rc |= expect_int(label, dsd_call_state_get(state, 0U, &call), 1);
        DSD_SNPRINTF(label, sizeof label, "layout-%s-target", cases[i].tag);
        rc |= expect_int(label, (int)call.ota_target_id, split ? 5 : 0x1805);
        DSD_SNPRINTF(label, sizeof label, "layout-%s-policy-target", cases[i].tag);
        rc |= expect_int(label, (int)call.policy_target_id, split ? 5 : 0x1805);
        DSD_SNPRINTF(label, sizeof label, "layout-%s-source", cases[i].tag);
        rc |= expect_int(label, (int)call.ota_source_id, split ? 100 : 0x1864);
        DSD_SNPRINTF(label, sizeof label, "layout-%s-target-text", cases[i].tag);
        rc |= expect_string(label, call.target_text, split ? "03-0005" : "");

        uint8_t header_bits[96];
        DSD_MEMSET(header_bits, 0, sizeof(header_bits));
        write_data_call_header_fields(header_bits, 0x38U, 0U, 0U, 0x1864U, 0x3805U, 1U, 0U);
        NXDN_Elements_Content_decode(opts, state, header_bits, sizeof(header_bits));
        DSD_SNPRINTF(label, sizeof label, "layout-%s-data-target", cases[i].tag);
        rc |= expect_int(label, (int)state->dmr_lrrp_target[0], split ? 5 : 0x3805);
        DSD_SNPRINTF(label, sizeof label, "layout-%s-data-prefix", cases[i].tag);
        rc |= expect_int(label, nxdn_data_call_prefixes(state, NULL, NULL), split ? 1 : 0);
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_vcall_imported_zero_keys_are_present(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;

    /* AES-256, key ID 0x13: four imported zero segments. */
    state->nxdn_confirmed = 1;
    state->keyloader = 1;
    state->rkey_array_loaded[0x13U + 0x000U] = 1U;
    state->rkey_array_loaded[0x13U + 0x101U] = 1U;
    state->rkey_array_loaded[0x13U + 0x201U] = 1U;
    state->rkey_array_loaded[0x13U + 0x301U] = 1U;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 3U, 0x13U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("vcall-zero-aes-loaded", state->aes_key_loaded[0], 1);
    rc |= expect_int("vcall-zero-aes-unmutes", state->dmr_encL, 0);
    dsd_call_snapshot call;
    rc |= expect_int("vcall-zero-aes-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("vcall-zero-aes-decryptable", call.crypto, DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_int("vcall-zero-aes-signaled-key", call.key_selection.effective_id, 0x13);
    rc |= expect_int("vcall-zero-aes-signaled-source", call.key_selection.source, DSD_CALL_KEY_SIGNALED);
    dsd_state_ext_free_all(state);

    /* DES, key ID 0x2A: one imported zero key. */
    DSD_MEMSET(state, 0, sizeof(*state));
    state->keyloader = 1;
    state->rkey_array_loaded[0x2AU] = 1U;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 2U, 0x2AU);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("vcall-zero-des-present", state->scalar_key_present[0], 1);
    rc |= expect_u64("vcall-zero-des-key", (uint64_t)state->R, 0ULL);
    rc |= expect_int("vcall-zero-des-unmutes", state->dmr_encL, 0);
    dsd_state_ext_free_all(state);

    /* Scrambler on NXDN48, key ID 0x2A: one imported zero key. */
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->frame_nxdn48 = 1;
    opts->frame_nxdn96 = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    state->keyloader = 1;
    state->rkey_array_loaded[0x2AU] = 1U;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 1U, 0x2AU);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("vcall-zero-scrambler-present", state->scalar_key_present[0], 1);
    rc |= expect_int("vcall-zero-scrambler-unmutes", state->dmr_encL, 0);
    dsd_state_ext_free_all(state);

    /* Nothing imported for the key ID: DES and AES stay refused. */
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->frame_nxdn48 = 0;
    opts->frame_nxdn96 = 0;
    state->keyloader = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 2U, 0x2AU);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("vcall-absent-des-absent", state->scalar_key_present[0], 0);
    rc |= expect_int("vcall-absent-des-muted", state->dmr_encL, 1);
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    state->keyloader = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 3U, 0x13U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("vcall-absent-aes-unloaded", state->aes_key_loaded[0], 0);
    rc |= expect_int("vcall-absent-aes-muted", state->dmr_encL, 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_vcall_aes_key_flag_drives_crypto_state(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    /* A VCALL publishes once its transmission is confirmed; in the decoder the CRC that
     * carries the VCALL does that in the same frame (issue #398). */
    state->nxdn_confirmed = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 3U, 0x13U);

    state->aes_key_loaded[0] = 1;
    state->A1[0] = 0U;
    state->A2[0] = 0x1112131415161718ULL;
    state->R = 0U;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    dsd_call_snapshot call;
    rc |= expect_int("zero-first-word AES canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("zero-first-word AES decryptable", call.crypto, DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_int("zero-first-word AES permits audio", call.audio_permitted, 1);
    rc |= expect_int("zero-first-word AES unmutes", state->dmr_encL, 0);

    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    state->nxdn_confirmed = 1;
    state->R = 0xDEADBEEFU;
    state->aes_key_loaded[0] = 0;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("stale-R AES canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("stale-R AES remains pending", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("stale-R AES blocks audio", call.audio_permitted, 0);
    rc |= expect_int("stale-R AES remains muted", state->dmr_encL, 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #995: an NXDN call's key ID is what its own applied VCALL or INFO1 named. A confirmed transmission's first VCALL
 * names it unchecked, a corroborating one received; Type-C key ID 0 (user definable) is one. A Type-D INFO1 names it
 * unchecked, and its key ID 0 ("Non-Ciphered Mode Default or Unspecified", TS 1-E Table 6.6-32) withdraws it. */
static int
test_named_key_is_the_calls_key_id(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    uint8_t message[32];
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    dsd_call_snapshot call;
    uint16_t kid = 0xBEEFU;
    state->nxdn_confirmed = 1;
    opts->frame_nxdn48 = 1;
    opts->frame_nxdn96 = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x20U, 1U, 2U, 0x1234U, 0x4567U, 1U, 0x00U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("named-key-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("first vcall names key 0", dsd_call_snapshot_key_id(&call, &kid), 1);
    rc |= expect_int("first vcall key 0 value", kid, 0);
    rc |= expect_int("first vcall unchecked", call.kid_evidence, DSD_CALL_KID_EVIDENCE_UNCHECKED);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("named-key-canonical-2", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("corroborated vcall received", call.kid_evidence, DSD_CALL_KID_EVIDENCE_RECEIVED);
    rc |= expect_int("corroborated key 0", dsd_call_snapshot_key_id(&call, &kid) == 1 && kid == 0U, 1);
    dsd_state_ext_free_all(state);

    DSD_MEMSET(state, 0, sizeof(*state));
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    state->nxdn_confirmed = 1;
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 0U, 3U, 2U);
    write_bits_u64(message, 16U, 1U, 2U);
    write_bits_u64(message, 18U, 0x2AU, 6U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("info1-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("info1 names key 2A", dsd_call_snapshot_key_id(&call, &kid) == 1 && kid == 0x2AU, 1);
    rc |= expect_int("info1 unchecked", call.kid_evidence, DSD_CALL_KID_EVIDENCE_UNCHECKED);
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 0U, 3U, 2U);
    write_bits_u64(message, 16U, 1U, 2U);
    write_bits_u64(message, 18U, 0x00U, 6U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("info1-canonical-2", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("type-d key 0 names no key", dsd_call_snapshot_key_id(&call, &kid), 0);
    rc |= expect_int("type-d key 0 applied", state->nxdn_key, 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A Type-D INFO1 call option publishes its cipher and key. An INFO1 with its Spare bit set (not defined, NXDN TS 1-E
 * Fig 6.5-10) changes neither the call's crypto nor the IV the decoder holds. */
static int
test_type_d_scch_publishes_call_option_crypto(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t message[32];
    const uint8_t cipher = 1U; // Scramble, the cipher Type-D defines (NXDN TS 1-E Table 6.6-31)
    const uint8_t key_id = 0x2AU;
    const uint64_t held_iv = 0x155ULL << 11;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }

    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    state->nxdn_confirmed = 1; // the SCCH run confirmed the transmission

    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 0U, 3U, 2U);
    write_bits_u64(message, 16U, cipher, 2U);
    write_bits_u64(message, 18U, key_id, 6U);
    NXDN_decode_scch(opts, state, message, 1U);

    int rc = 0;
    dsd_call_snapshot call;
    rc |= expect_int("type-d-scch-option-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("type-d-scch-option-crypto", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("type-d-scch-option-algid", call.algid, cipher);
    rc |= expect_int("type-d-scch-option-key", call.kid, key_id);
    rc |= expect_u64("type-d-scch-option-mi", call.mi, 0U);
    rc |= expect_int("type-d-scch-option-audio", call.audio_permitted, 0);
    rc |= expect_int("type-d-scch-option-legacy-cipher", state->nxdn_cipher_type, cipher);
    rc |= expect_int("type-d-scch-option-legacy-key", state->nxdn_key, key_id);

    state->nxdn_payload_mi = held_iv;
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 0U, 3U, 2U);
    write_bits_u64(message, 8U, 0x12U, 5U);
    write_bits_u64(message, 18U, 0x2DU, 6U);
    message[24] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);

    rc |= expect_int("type-d-scch-spare-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("type-d-scch-spare-crypto", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("type-d-scch-spare-algid", call.algid, cipher);
    rc |= expect_int("type-d-scch-spare-key", call.kid, key_id);
    rc |= expect_u64("type-d-scch-spare-mi", call.mi, 0U);
    rc |= expect_u64("type-d-scch-spare-legacy-mi", state->nxdn_payload_mi, held_iv);
    rc |= expect_int("type-d-scch-spare-legacy-key", state->nxdn_key, key_id);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* The Type-D messages test_unconfirmed_type_d_scch_acts_on_nothing() and its control drive: an INFO1 call option with a
 * cipher and key, an INFO1 with its Spare bit set, an INFO4 busy repeater message and an INFO4 termination. */
static void
decode_type_d_scch_set(dsd_opts* opts, dsd_state* state) {
    uint8_t message[32];
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 0U, 3U, 2U);
    write_bits_u64(message, 16U, 1U, 2U);
    write_bits_u64(message, 18U, 0x2AU, 6U);
    NXDN_decode_scch(opts, state, message, 1U);

    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 0U, 3U, 2U);
    write_bits_u64(message, 8U, 0x12U, 5U);
    write_bits_u64(message, 18U, 0x2DU, 6U);
    message[24] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);

    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 3U, 6U, 5U);
    write_bits_u64(message, 8U, 3U, 5U);
    write_bits_u64(message, 13U, 1400U, 11U);
    NXDN_decode_scch(opts, state, message, 1U);

    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 3U, 31U, 5U);
    write_bits_u64(message, 8U, 3U, 5U);
    write_bits_u64(message, 13U, 1400U, 11U);
    NXDN_decode_scch(opts, state, message, 1U);
}

static int
recent_activity_entries(const dsd_state* state) {
    dsd_recent_activity_snapshot recent;
    if (dsd_recent_activity_copy_snapshot(state, &recent) != 1) {
        return -1;
    }
    int entries = 0;
    for (size_t i = 0; i < DSD_RECENT_ACTIVITY_COUNT; i++) {
        entries += recent.entries[i].updated_m_ms != 0U ? 1 : 0;
    }
    return entries;
}

/*
 * An SCCH passes a 7-bit CRC, which noise clears one time in 128: one that passes on a transmission nothing has
 * confirmed yet (a false IDAS sync on a P25 carrier, say) is printed and acts on nothing -- no crypto, key, IV, recent
 * activity or call end. The same messages on a confirmed transmission act (the control at the end).
 */
static int
test_unconfirmed_type_d_scch_acts_on_nothing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    state->nxdn_payload_mi = 0x155ULL << 11;

    decode_type_d_scch_set(opts, state);

    int rc = 0;
    dsd_call_snapshot call;
    rc |= expect_int("unconfirmed-scch-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("unconfirmed-scch-call-active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("unconfirmed-scch-crypto", call.crypto, DSD_CALL_CRYPTO_UNKNOWN);
    rc |= expect_int("unconfirmed-scch-algid", call.algid, 0);
    rc |= expect_int("unconfirmed-scch-cipher", state->nxdn_cipher_type, 0);
    rc |= expect_int("unconfirmed-scch-key", state->nxdn_key, 0);
    /* No SCCH writes the decoder's working IV (NXDN TS 1-E §6.5 carries none). */
    rc |= expect_u64("unconfirmed-scch-iv-kept", state->nxdn_payload_mi, 0x155ULL << 11);
    rc |= expect_u64("unconfirmed-scch-call-mi", call.mi, 0U);
    rc |= expect_int("unconfirmed-scch-recent-activity", recent_activity_entries(state), 0);

    state->nxdn_confirmed = 1;
    decode_type_d_scch_set(opts, state);
    rc |= expect_int("confirmed-scch-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("confirmed-scch-algid", call.algid, 1);
    rc |= expect_int("confirmed-scch-key", state->nxdn_key, 0x2A);
    rc |= expect_int("confirmed-scch-recent-activity", recent_activity_entries(state), 1);
    rc |= expect_int("confirmed-scch-termination-ends-call", call.phase, DSD_CALL_PHASE_ENDED);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A confirmed transmission's SCCH still ends and gives crypto to an NXDN call only: another protocol's call on slot 0
 * (a P25 call, its carrier misread as IDAS) keeps its phase and crypto. */
static int
test_type_d_scch_never_touches_another_protocols_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1U,
        .policy_target_id = 1U,
        .ota_source_id = 3840U,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    state->nxdn_confirmed = 1;

    decode_type_d_scch_set(opts, state);

    int rc = 0;
    dsd_call_snapshot call;
    rc |= expect_int("p25-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("p25-call-active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("p25-call-crypto", call.crypto, DSD_CALL_CRYPTO_UNKNOWN);
    rc |= expect_int("p25-call-algid", call.algid, 0);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* The NXDN access code a call history row takes from the state now (issue #575): RAN `want_ran` when `want_valid`,
 * else none. */
static int
expect_nxdn_access_code(const char* tag, const dsd_state* state, int want_valid, uint16_t want_ran) {
    uint8_t kind = 0xA5U;
    uint16_t value = 0xBEEFU;
    const int valid = dsd_access_code_current(state, DSD_SYNC_NXDN_POS, 0U, 0U, &kind, &value);
    const uint8_t want_kind = want_valid ? (uint8_t)DSD_ACCESS_CODE_RAN : (uint8_t)DSD_ACCESS_CODE_NONE;
    const uint16_t want_value = want_valid ? want_ran : 0U;
    if (valid != want_valid || kind != want_kind || value != want_value) {
        DSD_FPRINTF(stderr, "%s: got valid=%d kind=%u value=%u want valid=%d kind=%u value=%u\n", tag, valid,
                    (unsigned)kind, (unsigned)value, want_valid, (unsigned)want_kind, (unsigned)want_value);
        return 1;
    }
    return 0;
}

/* An IDAS (Type-D) carrier's SCCH writes its area bit where the RAN goes, and the terminal labels it "IDAS - Area". It
 * is no RAN, so the carrier has no access code, and a site ID message writes nothing there; a RAN a site information
 * message carries afterwards is one again (issue #575). */
static int
test_type_d_scch_values_are_not_access_codes(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t message[32];
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    state->nxdn_last_ran = (unsigned int)-1;
    /* The SCCH writes the area only once the transmission is confirmed (issue #398). */
    state->nxdn_confirmed = 1;

    int rc = 0;
    DSD_MEMSET(message, 0, sizeof(message));
    message[2] = 1U;                          /* area bit */
    write_bits_u64(message, 13U, 2046U, 11U); /* Idle Repeater Message */
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_string("type-d-area-category", state->nxdn_location_category, "Type-D");
    rc |= expect_int("type-d-area-written", (int)state->nxdn_last_ran, 1);
    rc |= expect_nxdn_access_code("type-d-area-no-access-code", state, 0, 0U);

    /* A site ID message carries its site type and code, neither of which goes where the RAN goes. */
    state->nxdn_confirm_scch_streak = 2U;
    DSD_MEMSET(message, 0, sizeof(message));
    message[2] = 1U;                          /* area bit */
    write_bits_u64(message, 3U, 2U, 2U);      /* site type: Middle */
    write_bits_u64(message, 5U, 17U, 8U);     /* site code */
    write_bits_u64(message, 13U, 2041U, 11U); /* Site ID Message */
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("type-d-site-id-keeps-area", (int)state->nxdn_last_ran, 1);
    rc |= expect_nxdn_access_code("type-d-site-id-no-access-code", state, 0, 0U);

    /* A site information message's site code is the RAN (Table 6.3-4). */
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x19U);
    write_bits_u64(bits, 8U, (1U << 12U) | 0x234U, 24U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("type-d-then-site-info-ran", (int)state->nxdn_last_ran, 0x34);
    rc |= expect_nxdn_access_code("type-d-then-site-info-access-code", state, 1, 0x34U);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_arib_tx_release_uses_shifted_fields_and_clears_call(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));

    write_arib_vcall_fields(bits, 0xE8U, 0xABU, 0x40U, 4U, 0U, 0x2222U, 0x3333U, 0U, 0x05U);
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x8888U,
        .policy_target_id = 0x8888U,
        .ota_source_id = 0x7777U,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof(state->generic_talker_alias[0]), "%s", "stale");

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("arib-release-cc-option", state->NxdnElementsContent.CCOption, 0x40);
    rc |= expect_int("arib-release-call-type", state->NxdnElementsContent.CallType, 4);
    rc |= expect_int("arib-release-src", state->NxdnElementsContent.SourceUnitID, 0x2222);
    rc |= expect_int("arib-release-dst", state->NxdnElementsContent.DestinationID, 0x3333);
    rc |= expect_int("arib-release-key", state->NxdnElementsContent.KeyID, 0x05);
    dsd_call_snapshot call;
    rc |= expect_int("arib-release-canonical", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("arib-release-ended", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("arib-release-alias", state->generic_talker_alias[0][0], '\0');
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_assignment_group_grant_anchors_tunes_and_loads_scrambler(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    const uint16_t channel = 0x12AU;
    const long int grant_freq = 855512500L;
    const long int control_freq = 851012500L;
    const uint16_t source = 0x0123U;
    const uint16_t target = 0x0456U;
    const unsigned long long scrambler_key = 12345ULL;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    reset_assignment_capture();

    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->use_rigctl = 1;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->M = 1;
    state->rkey_array[target] = scrambler_key;
    g_current_rigctl_freq = control_freq;
    g_mapped_channel = channel;
    g_mapped_channel_freq = grant_freq;

    write_assignment_fields(bits, 0x04U, 0x80U, 1U, 0U, source, target, channel, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));

    int rc = 0;
    rc |= expect_int("assignment-group-quiet-calls", g_channel_to_frequency_quiet_calls, 1);
    rc |= expect_int("assignment-group-quiet-channel", g_channel_to_frequency_quiet_channel, channel);
    rc |= expect_int("assignment-group-channel", g_channel_to_frequency_channel, channel);
    rc |= expect_int("assignment-group-tune-calls", g_tune_freq_calls, 1);
    rc |= expect_int("assignment-group-tune-freq", (int)g_tune_freq_freq, (int)grant_freq);
    rc |= expect_int("assignment-group-tune-sps", g_tune_freq_ted_sps, 0);
    rc |= expect_int("assignment-group-cc-freq", (int)state->p25_cc_freq, (int)control_freq);
    rc |= expect_int("assignment-group-trunk-cc-freq", (int)state->trunk_cc_freq, (int)control_freq);
    rc |= expect_int("assignment-group-grant-channel", state->nxdn_grant_chan, channel);
    rc |= expect_int("assignment-group-grant-freq", (int)state->nxdn_grant_freq, (int)grant_freq);
    dsd_call_snapshot call;
    rc |= expect_int("assignment-group-no-voice-call", dsd_call_state_get(state, 0U, &call), 0);
    dsd_recent_activity_snapshot recent;
    rc |= expect_int("assignment-group-activity-snapshot", dsd_recent_activity_copy_snapshot(state, &recent), 1);
    rc |= expect_int("assignment-group-activity-kind", recent.entries[0].observation.kind, DSD_CALL_KIND_GROUP_VOICE);
    rc |= expect_int("assignment-group-activity-emergency", recent.entries[0].observation.emergency, 1);
    rc |= expect_int("assignment-group-activity-channel", recent.entries[0].observation.channel, channel);
    rc |= expect_u64("assignment-group-key", (uint64_t)state->R, (uint64_t)scrambler_key);
    rc |= expect_u64("assignment-group-mi", (uint64_t)state->nxdn_payload_mi, (uint64_t)scrambler_key);
    rc |= expect_int("assignment-group-m-cipher", state->nxdn_cipher_type, 1);
    rc |= expect_int("assignment-group-sync-reset", state->lastsynctype, DSD_SYNC_NONE);
    rc |= expect_int("assignment-group-sacch-reset", all_sacch_segments_are(1U, state), 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_assignment_data_gate_and_duplicate_release(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t data_bits[96];
    uint8_t dup_bits[96];
    const uint16_t data_channel = 0x0088U;
    const uint16_t voice_channel = 0x0055U;
    const long int data_freq = 856112500L;
    const long int voice_freq = 857112500L;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(data_bits, 0, sizeof(data_bits));
    DSD_MEMSET(dup_bits, 0, sizeof(dup_bits));
    reset_assignment_capture();

    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_data_calls = 0;
    state->p25_cc_freq = 851012500L;
    state->trunk_cc_freq = 851012500L;
    g_mapped_channel = data_channel;
    g_mapped_channel_freq = data_freq;

    write_assignment_fields(data_bits, 0x0DU, 0x00U, 1U, 3U, 0x0201U, 0x0302U, data_channel, 0U);
    NXDN_Elements_Content_decode(opts, state, data_bits, sizeof(data_bits));

    int rc = 0;
    rc |= expect_int("assignment-data-grant-channel", state->nxdn_grant_chan, data_channel);
    rc |= expect_int("assignment-data-grant-freq", (int)state->nxdn_grant_freq, (int)data_freq);
    rc |= expect_int("assignment-data-no-tune", g_tune_freq_calls, 0);

    reset_assignment_capture();
    opts->trunk_tune_data_calls = 1;
    opts->trunk_is_tuned = 1;
    opts->trunk_hangtime = 0;
    state->last_vc_sync_time = 0;
    state->lastsynctype = DSD_SYNC_NXDN_NEG;
    g_mapped_channel = voice_channel;
    g_mapped_channel_freq = voice_freq;

    write_assignment_fields(dup_bits, 0x05U, 0x00U, 1U, 2U, 0x0401U, 0x0502U, voice_channel, 0U);
    NXDN_Elements_Content_decode(opts, state, dup_bits, sizeof(dup_bits));

    rc |= expect_int("assignment-dup-channel", state->nxdn_grant_chan, voice_channel);
    rc |= expect_int("assignment-dup-tune-calls", g_tune_freq_calls, 1);
    rc |= expect_int("assignment-dup-tune-freq", (int)g_tune_freq_freq, (int)voice_freq);
    rc |= expect_int("assignment-dup-sync-reset", state->lastsynctype, DSD_SYNC_NONE);
    dsd_recent_activity_snapshot recent;
    rc |= expect_int("assignment-dup-activity-snapshot", dsd_recent_activity_copy_snapshot(state, &recent), 1);
    rc |= expect_int("assignment-dup-activity-kind", recent.entries[0].observation.kind, DSD_CALL_KIND_GROUP_VOICE);
    rc |= expect_int("assignment-dup-activity-target", (int)recent.entries[0].observation.ota_target_id, 0x0502);
    rc |= expect_int("assignment-dup-activity-channel", recent.entries[0].observation.channel, voice_channel);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #575: a VCALL carries no channel or frequency of its own, so the call it publishes may name only the voice
 * channel the receiver followed. The grant a trunking receiver tuned is that channel; a grant it did not follow is not,
 * and neither is a trunk_vc_freq some other grant left behind for display. */
static int
test_vcall_names_only_the_followed_voice_channel(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    const uint16_t channel = 0x12AU;
    const long int grant_freq = 855512500L;
    const uint16_t other_channel = 0x0055U;
    const long int other_freq = 857112500L;
    const long int display_freq = 852012500L;
    const uint16_t source = 0x0123U;
    const uint16_t target = 0x0456U;
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    dsd_call_snapshot call;

    /* Followed: the receiver tuned the grant, so the VCALL heard there names its channel and frequency. */
    reset_assignment_capture();
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_hangtime = 5;
    state->p25_cc_freq = 851012500L;
    state->trunk_cc_freq = 851012500L;
    g_mapped_channel = channel;
    g_mapped_channel_freq = grant_freq;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_assignment_fields(bits, 0x04U, 0x00U, 1U, 0U, source, target, channel, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("followed-tuned", opts->trunk_is_tuned, 1);
    rc |= expect_int("followed-tune-freq", (int)g_tune_freq_freq, (int)grant_freq);

    state->nxdn_confirmed = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x00U, 1U, 0U, source, target, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("followed-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("followed-call-frequency", (uint64_t)call.frequency_hz, (uint64_t)grant_freq);
    rc |= expect_int("followed-call-channel", (int)call.channel, channel);

    /* Still on that channel, a duplicate assignment for another call is decoded and not followed. The grant globals
     * now name the other channel; the next VCALL of this call must not take it. */
    state->last_vc_sync_time = dsd_decode_time();
    g_mapped_channel = other_channel;
    g_mapped_channel_freq = other_freq;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_assignment_fields(bits, 0x05U, 0x00U, 1U, 0U, 0x0201U, 0x0302U, other_channel, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("duplicate-not-followed", g_tune_freq_calls, 1);
    rc |= expect_int("duplicate-grant-channel", state->nxdn_grant_chan, other_channel);
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x00U, 1U, 0U, source, target, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("duplicate-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("duplicate-call-frequency", (uint64_t)call.frequency_hz, (uint64_t)grant_freq);
    rc |= expect_int("duplicate-call-channel", (int)call.channel, channel);
    dsd_state_ext_free_all(state);

    /* Not followed: with trunking off a grant is decoded and the receiver stays put. trunk_vc_freq holds what a DMR
     * grant decoded with trunking off on an earlier scan row wrote there for display (noCarrier() keeps it until the
     * control channel has been gone ten seconds). The VCALL names neither. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    reset_assignment_capture();
    opts->trunk_enable = 0;
    opts->trunk_tune_group_calls = 1;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = display_freq;
    g_mapped_channel = channel;
    g_mapped_channel_freq = grant_freq;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_assignment_fields(bits, 0x04U, 0x00U, 1U, 0U, source, target, channel, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("unfollowed-no-tune", g_tune_freq_calls, 0);
    rc |= expect_int("unfollowed-grant-channel", state->nxdn_grant_chan, channel);

    state->nxdn_confirmed = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_fields(bits, 0x01U, 0x00U, 1U, 0U, 0x0777U, 0x0888U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("unfollowed-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("unfollowed-call-target", call.ota_target_id, 0x0888U);
    rc |= expect_u64("unfollowed-call-frequency", (uint64_t)call.frequency_hz, 0U);
    rc |= expect_int("unfollowed-call-channel", (int)call.channel, 0);
    rc |= expect_int("unfollowed-display-kept", (int)state->trunk_vc_freq[0], (int)display_freq);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Decode `nbits` elements from a heap block of exactly that size, so a read past the end is a heap overflow the
 * sanitizers report, not a quiet read of the caller's spare stack. */
static void
decode_exact(dsd_opts* opts, dsd_state* state, const uint8_t* bits, size_t nbits) {
    uint8_t* exact = (uint8_t*)malloc(nbits);
    if (exact == NULL) {
        return;
    }
    DSD_MEMCPY(exact, bits, nbits);
    NXDN_Elements_Content_decode(opts, state, exact, nbits);
    free(exact);
}

static void
reset_location_sentinels(dsd_state* state) {
    state->nxdn_last_ran = (unsigned int)-1;
    state->nxdn_last_ran_stand_in = 0U;
    state->nxdn_location_site_code = 0U;
    state->nxdn_location_sys_code = 0U;
    DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", " ");
    state->nxdn_idas_system_id = 0U;
    state->nxdn_idas_site_code = 0U;
}

static int
expect_location_untouched(const char* tag, const dsd_state* state) {
    int rc = 0;
    char label[96];
    DSD_SNPRINTF(label, sizeof(label), "%s-ran", tag);
    rc |= expect_int(label, (int)state->nxdn_last_ran, -1);
    DSD_SNPRINTF(label, sizeof(label), "%s-site", tag);
    rc |= expect_int(label, state->nxdn_location_site_code, 0);
    DSD_SNPRINTF(label, sizeof(label), "%s-sys", tag);
    rc |= expect_int(label, (int)state->nxdn_location_sys_code, 0);
    DSD_SNPRINTF(label, sizeof(label), "%s-category", tag);
    rc |= expect_string(label, state->nxdn_location_category, " ");
    return rc;
}

/* A non-superframe SACCH hands the element decoder 26 elements (nxdn_handle_sacch()), and its 6-bit CRC passes noise
 * one time in 64. Every message type that buffer can name must be bounded by the length it was given: SRV_INFO reads
 * 72 elements (80 on a Type-D channel), a VCALL 64, an assignment 72 (80 in its DFA form), a Type-C VCALL_IV 72, the
 * ARIB VCALL and alias 72, and a standard alias 72. */
static int
test_short_buffers_never_read_past_their_length(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    state->nxdn_confirmed = 1;

    /* SRV_INFO, Type-C: a Global location of system 1, site 0x234. */
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x19U);
    write_bits_u64(bits, 8U, (1U << 12U) | 0x234U, 24U);
    reset_location_sentinels(state);
    decode_exact(opts, state, bits, 26U);
    rc |= expect_location_untouched("srv-info-26", state);
    decode_exact(opts, state, bits, 71U);
    rc |= expect_location_untouched("srv-info-71", state);
    decode_exact(opts, state, bits, 72U);
    rc |= expect_int("srv-info-72-site", state->nxdn_location_site_code, 0x234);
    rc |= expect_int("srv-info-72-ran", (int)state->nxdn_last_ran, 0x34);

    /* SRV_INFO, Type-D: System ID 5, site code 9. */
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x19U);
    write_bits_u64(bits, 13U, 5U, 19U);
    write_bits_u64(bits, 32U, 9U, 8U);
    reset_location_sentinels(state);
    state->nxdn_frame_channel = NXDN_FRAME_CHANNEL_TYPE_D;
    decode_exact(opts, state, bits, 26U);
    decode_exact(opts, state, bits, 79U);
    rc |= expect_int("type-d-srv-info-79-site", state->nxdn_idas_site_code, 0);
    rc |= expect_int("type-d-srv-info-79-system", (int)state->nxdn_idas_system_id, 0);
    decode_exact(opts, state, bits, 80U);
    rc |= expect_int("type-d-srv-info-80-site", state->nxdn_idas_site_code, 9);
    rc |= expect_int("type-d-srv-info-80-system", (int)state->nxdn_idas_system_id, 5);
    state->nxdn_frame_channel = NXDN_FRAME_CHANNEL_NONE;

    /* The voice-call family: VCALL, TX_REL_EX, TX_REL, DISC, read 64 elements. */
    static const uint8_t vcall_types[] = {0x01U, 0x07U, 0x08U, 0x11U};
    for (size_t i = 0U; i < sizeof(vcall_types); i++) {
        char tag[64];
        DSD_MEMSET(bits, 0, sizeof(bits));
        write_vcall_fields(bits, vcall_types[i], 0x00U, 1U, 0U, 0x0123U, 0x0456U, 0U, 0U);
        state->NxdnElementsContent.SourceUnitID = 0xBEEFU;
        decode_exact(opts, state, bits, 26U);
        DSD_SNPRINTF(tag, sizeof(tag), "vcall-%02X-26", vcall_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0xBEEF);
        decode_exact(opts, state, bits, 63U);
        DSD_SNPRINTF(tag, sizeof(tag), "vcall-%02X-63", vcall_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0xBEEF);
        decode_exact(opts, state, bits, 64U);
        DSD_SNPRINTF(tag, sizeof(tag), "vcall-%02X-64", vcall_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0x0123);
        dsd_state_ext_free_all(state);
    }

    /* Assignments read 72 elements, and 80 for the DFA's OFN. */
    static const uint8_t assignment_types[] = {0x04U, 0x05U, 0x0DU, 0x0EU};
    for (size_t i = 0U; i < sizeof(assignment_types); i++) {
        char tag[64];
        DSD_MEMSET(bits, 0, sizeof(bits));
        write_assignment_fields(bits, assignment_types[i], 0x00U, 1U, 0U, 0x0123U, 0x0456U, 0x12AU, 0x1234U);
        state->nxdn_rcn = 0U;
        state->NxdnElementsContent.SourceUnitID = 0xBEEFU;
        decode_exact(opts, state, bits, 26U);
        DSD_SNPRINTF(tag, sizeof(tag), "assignment-%02X-26", assignment_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0xBEEF);
        decode_exact(opts, state, bits, 71U);
        DSD_SNPRINTF(tag, sizeof(tag), "assignment-%02X-71", assignment_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0xBEEF);
        state->nxdn_rcn = 1U;
        decode_exact(opts, state, bits, 79U);
        DSD_SNPRINTF(tag, sizeof(tag), "assignment-dfa-%02X-79", assignment_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0xBEEF);
        decode_exact(opts, state, bits, 80U);
        DSD_SNPRINTF(tag, sizeof(tag), "assignment-dfa-%02X-80", assignment_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0x0123);
        state->nxdn_rcn = 0U;
        state->NxdnElementsContent.SourceUnitID = 0xBEEFU;
        decode_exact(opts, state, bits, 72U);
        DSD_SNPRINTF(tag, sizeof(tag), "assignment-%02X-72", assignment_types[i]);
        rc |= expect_int(tag, state->NxdnElementsContent.SourceUnitID, 0x0123);
        dsd_state_ext_free_all(state);
    }

    /* VCALL_IV: 64 IV bits after the type on Type-C, 22 on Type-D. */
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_vcall_iv_fields(bits, 0x0102030405060708ULL);
    state->nxdn_payload_mi = 0x55ULL;
    decode_exact(opts, state, bits, 26U);
    rc |= expect_u64("vcall-iv-26", state->nxdn_payload_mi, 0x55ULL);
    decode_exact(opts, state, bits, 71U);
    rc |= expect_u64("vcall-iv-71", state->nxdn_payload_mi, 0x55ULL);
    decode_exact(opts, state, bits, 72U);
    rc |= expect_u64("vcall-iv-72", state->nxdn_payload_mi, 0x0102030405060708ULL);

    /* The ARIB VCALL carries its fields 8 elements later, and the ARIB alias six characters from element 24. */
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_extended_message_type(bits, 0xE1U);
    write_bits_u64(bits, 32U, 0x0321U, 16U);
    state->NxdnElementsContent.SourceUnitID = 0xBEEFU;
    decode_exact(opts, state, bits, 26U);
    rc |= expect_int("arib-vcall-26", state->NxdnElementsContent.SourceUnitID, 0xBEEF);
    decode_exact(opts, state, bits, 71U);
    rc |= expect_int("arib-vcall-71", state->NxdnElementsContent.SourceUnitID, 0xBEEF);
    decode_exact(opts, state, bits, 72U);
    rc |= expect_int("arib-vcall-72", state->NxdnElementsContent.SourceUnitID, 0x0321);
    dsd_state_ext_free_all(state);

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_extended_message_type(bits, 0xE7U);
    g_alias_arib_calls = 0;
    decode_exact(opts, state, bits, 26U);
    decode_exact(opts, state, bits, 71U);
    rc |= expect_int("arib-alias-short", g_alias_arib_calls, 0);
    decode_exact(opts, state, bits, 72U);
    rc |= expect_int("arib-alias-72", g_alias_arib_calls, 1);

    /* A standard alias reads four characters from element 40. */
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x3FU);
    write_standard_alias_marker(bits);
    g_alias_prop_calls = 0;
    decode_exact(opts, state, bits, 26U);
    decode_exact(opts, state, bits, 40U);
    decode_exact(opts, state, bits, 71U);
    rc |= expect_int("standard-alias-short", g_alias_prop_calls, 0);
    decode_exact(opts, state, bits, 72U);
    rc |= expect_int("standard-alias-72", g_alias_prop_calls, 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A Type-D (IDAS) SRV_INFO is a traffic channel's message with its own layout (NXDN TS 1-E §6.4.3.1, Fig 6.4-39):
 * 5 spare bits, a 19-bit System ID, an 8-bit Site Code, then the service and restriction information. It is no Type-C
 * location ID, no RAN, and says nothing of where the control channel is. */
static int
test_type_d_srv_info_reads_system_id_and_site_code(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    reset_assignment_capture();
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x19U);
    write_bits_u64(bits, 8U, 0x1FU, 5U);       /* spare, set to show it is not read */
    write_bits_u64(bits, 13U, 0x5A5A5U, 19U);  /* System ID: integrator 0xB, system code 0x25A5 */
    write_bits_u64(bits, 32U, 200U, 8U);       /* Site Code */
    write_bits_u64(bits, 40U, 0xF800U, 16U);   /* SIF1-5 */
    write_bits_u64(bits, 56U, 0x000001U, 24U); /* ISO */

    opts->trunk_enable = 1;
    opts->use_rigctl = 1;
    state->p25_cc_freq = 851012500L;
    state->trunk_cc_freq = 851012500L;
    g_current_rigctl_freq = 855262500L;
    reset_location_sentinels(state);
    DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", "Type-D");
    state->nxdn_frame_channel = NXDN_FRAME_CHANNEL_TYPE_D;

    int rc = 0;
    /* Unconfirmed: decoded, not kept. */
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("type-d-srv-info-unconfirmed-system", (int)state->nxdn_idas_system_id, 0);
    rc |= expect_int("type-d-srv-info-unconfirmed-site", state->nxdn_idas_site_code, 0);
    rc |= expect_int("type-d-srv-info-unconfirmed-no-identity", (int)state->rx_id.valid, 0);

    state->nxdn_confirmed = 1;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("type-d-srv-info-system", (int)state->nxdn_idas_system_id, 0x5A5A5);
    rc |= expect_int("type-d-srv-info-site", state->nxdn_idas_site_code, 200);
    /* The received identity: the Type-D system and site, and no control channel. */
    rc |= expect_int("type-d-srv-info-identity-parts", (int)state->rx_id.valid, (int)DSD_RXID_NXDN_TYPED_SYSTEM);
    rc |= expect_int("type-d-srv-info-identity-system", (int)state->rx_id.nxdn_typed_sys, 0x5A5A5);
    rc |= expect_int("type-d-srv-info-identity-site", state->rx_id.nxdn_typed_site, 200);
    rc |= expect_int("type-d-srv-info-no-ran", (int)state->nxdn_last_ran, -1);
    rc |= expect_int("type-d-srv-info-no-location-site", state->nxdn_location_site_code, 0);
    rc |= expect_int("type-d-srv-info-no-location-sys", (int)state->nxdn_location_sys_code, 0);
    rc |= expect_string("type-d-srv-info-category", state->nxdn_location_category, "Type-D");
    rc |= expect_int("type-d-srv-info-cc-kept", (int)state->p25_cc_freq, (int)851012500L);
    rc |= expect_int("type-d-srv-info-trunk-cc-kept", (int)state->trunk_cc_freq, (int)851012500L);
    rc |= expect_int("type-d-srv-info-no-cc-sync", state->last_cc_sync_time_m > 0.0 ? 1 : 0, 0);

    /* A reserved site code (Table 6.6-3) is no site. */
    write_bits_u64(bits, 32U, 251U, 8U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("type-d-srv-info-reserved-site-kept", state->nxdn_idas_site_code, 200);
    rc |= expect_int("type-d-srv-info-reserved-site-identity-kept", state->rx_id.nxdn_typed_site, 200);

    /* The retained "Type-D" category does not make a control channel's SRV_INFO a Type-D one. */
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x19U);
    write_bits_u64(bits, 8U, (1U << 12U) | 0x234U, 24U);
    state->nxdn_frame_channel = NXDN_FRAME_CHANNEL_CONTROL;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("type-c-srv-info-after-type-d-site", state->nxdn_location_site_code, 0x234);
    rc |= expect_int("type-c-srv-info-after-type-d-idas-kept", state->nxdn_idas_site_code, 200);

    g_current_rigctl_freq = 0;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A Type-C SRV_INFO also reaches a traffic channel's SACCH. It names the site, but only a control channel's says the
 * control channel is here. */
static int
test_traffic_channel_srv_info_does_not_anchor_control(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x19U);
    write_bits_u64(bits, 8U, (1U << 12U) | 0x234U, 24U);
    opts->trunk_enable = 1;
    opts->use_rigctl = 1;
    state->nxdn_confirmed = 1;
    state->p25_cc_freq = 851012500L;
    state->trunk_cc_freq = 851012500L;
    g_current_rigctl_freq = 855262500L;
    reset_location_sentinels(state);

    int rc = 0;
    static const uint8_t channels[] = {NXDN_FRAME_CHANNEL_TRAFFIC, NXDN_FRAME_CHANNEL_NONE};
    for (size_t i = 0U; i < sizeof(channels); i++) {
        state->nxdn_frame_channel = channels[i];
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
        rc |= expect_int("traffic-srv-info-site", state->nxdn_location_site_code, 0x234);
        rc |= expect_int("traffic-srv-info-ran", (int)state->nxdn_last_ran, 0x34);
        rc |= expect_int("traffic-srv-info-cc-kept", (int)state->p25_cc_freq, (int)851012500L);
        rc |= expect_int("traffic-srv-info-trunk-cc-kept", (int)state->trunk_cc_freq, (int)851012500L);
        rc |= expect_int("traffic-srv-info-no-cc-sync", state->last_cc_sync_time_m > 0.0 ? 1 : 0, 0);
    }

    g_current_rigctl_freq = 0;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A CCH_INFO, SITE_INFO or ADJ_SITE_INFO head a non-superframe SACCH hands over behind its 6-bit CRC, on a transmission
 * nothing has confirmed yet, stamps no control channel sync and anchors no control channel: the sync clock waits for
 * the transmission's confirmation (issue #398). */
static int
test_unconfirmed_site_broadcast_stamps_no_control_sync(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[26];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    opts->trunk_enable = 1;
    opts->use_rigctl = 1;
    g_current_rigctl_freq = 855262500L;
    static const uint8_t k_types[] = {0x18U, 0x1AU, 0x1BU};
    int rc = 0;
    for (size_t i = 0; i < sizeof(k_types) / sizeof(k_types[0]); i++) {
        DSD_MEMSET(bits, 0, sizeof(bits));
        set_message_type(bits, k_types[i]);
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    }
    rc |= expect_int("unconfirmed-site-broadcast-no-cc-sync", state->last_cc_sync_time_m > 0.0 ? 1 : 0, 0);
    rc |= expect_int("unconfirmed-site-broadcast-no-cc-anchor", (int)state->p25_cc_freq, 0);

    state->nxdn_confirmed = 1;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("confirmed-site-broadcast-cc-sync", state->last_cc_sync_time_m > 0.0 ? 1 : 0, 1);
    rc |= expect_int("confirmed-site-broadcast-cc-anchor", (int)state->p25_cc_freq, (int)855262500L);
    free(state);
    free(opts);
    return rc;
}

/* The Type-D ADJ_SITE_INFO (NXDN TS 1-E §6.4.3.2, Fig 6.4-40) is a traffic channel's message too: on an RTCH2 it is
 * read in its own layout, and neither refreshes the control-channel sync nor places the control channel at the tuner. */
static int
test_type_d_adj_site_does_not_anchor_control(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t bits[96];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_message_type(bits, 0x1BU);
    bits[15] = 1U;                            /* index: sites 3 and 4 */
    write_bits_u64(bits, 16U, 0x10U, 5U);     /* isolated */
    write_bits_u64(bits, 21U, 0x5A5A5U, 19U); /* System ID */
    write_bits_u64(bits, 40U, 17U, 8U);       /* Site Code */
    opts->trunk_enable = 1;
    opts->use_rigctl = 1;
    state->nxdn_confirmed = 1;
    state->nxdn_frame_channel = NXDN_FRAME_CHANNEL_TYPE_D;
    g_current_rigctl_freq = 855262500L;

    dsd_test_capture_stderr cap;
    char output[512];
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_nxdn_adj_site_d") != 0) {
        DSD_FPRINTF(stderr, "capture stderr begin failed\n");
        free(state);
        free(opts);
        return 1;
    }
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    if (dsd_test_capture_stderr_end(&cap) != 0 || read_capture_file(cap.path, output, sizeof output) != 0) {
        DSD_FPRINTF(stderr, "capture stderr read failed\n");
        (void)remove(cap.path);
        free(state);
        free(opts);
        return 1;
    }
    (void)remove(cap.path);

    int rc = 0;
    rc |=
        expect_contains("type-d-adj-site-print", output, "Adjacent Site 3 - System ID [5A5A5] Site Code 17 - Isolated");
    rc |= expect_int("type-d-adj-site-no-cc", (int)state->p25_cc_freq, 0);
    rc |= expect_int("type-d-adj-site-no-trunk-cc", (int)state->trunk_cc_freq, 0);
    rc |= expect_int("type-d-adj-site-no-cc-sync", state->last_cc_sync_time_m > 0.0 ? 1 : 0, 0);

    g_current_rigctl_freq = 0;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static void
write_scch_site_id(uint8_t* message, uint8_t structure, uint8_t area, uint8_t site_type, uint8_t site_code) {
    DSD_MEMSET(message, 0, 32U);
    write_bits_u64(message, 0U, structure, 2U);
    message[2] = area;
    write_bits_u64(message, 3U, site_type, 2U);
    write_bits_u64(message, 5U, site_code, 8U);
    write_bits_u64(message, 13U, 2041U, 11U);
}

/* The IDAS SCCH site ID message (NXDN TS 1-E §6.5.3.1 Fig 6.5-8): Structure(2) Area(1) Site Type(2) Site Code(8)
 * ID=2041(11) Spare(1). It names the site code alone: no system, no RAN. NXDN TS 2-E Table 5.1-50's site 1 is type 11b,
 * code 1. */
static int
test_type_d_site_id_message(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t message[32];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    reset_location_sentinels(state);
    state->nxdn_confirmed = 1;
    state->nxdn_confirm_scch_streak = 2U;

    dsd_test_capture_stderr cap;
    char output[512];
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_nxdn_site_id") != 0) {
        DSD_FPRINTF(stderr, "capture stderr begin failed\n");
        free(state);
        free(opts);
        return 1;
    }
    write_scch_site_id(message, 0U, 1U, 3U, 1U);
    NXDN_decode_scch(opts, state, message, 1U);
    if (dsd_test_capture_stderr_end(&cap) != 0 || read_capture_file(cap.path, output, sizeof output) != 0) {
        DSD_FPRINTF(stderr, "capture stderr read failed\n");
        (void)remove(cap.path);
        free(state);
        free(opts);
        return 1;
    }
    (void)remove(cap.path);
    rc |= expect_contains("site-id-print-area", output, "Area: 1; ");
    rc |= expect_contains("site-id-print-type", output, "Site Type: 3 Narrow; ");
    rc |= expect_contains("site-id-print-code", output, "Site Code: 1; ");
    rc |= expect_int("site-id-code", state->nxdn_idas_site_code, 1);
    rc |= expect_int("site-id-area", (int)state->nxdn_last_ran, 1);
    /* The received identity: the area and the site, its type and code, never an access code. */
    rc |= expect_int("site-id-identity-parts", (int)state->rx_id.valid,
                     (int)(DSD_RXID_NXDN_IDAS_AREA | DSD_RXID_NXDN_IDAS_SITE));
    rc |= expect_int("site-id-identity-area", state->rx_id.nxdn_idas_area, 1);
    rc |= expect_int("site-id-identity-type", state->rx_id.nxdn_idas_site_type, 3);
    rc |= expect_int("site-id-identity-code", state->rx_id.nxdn_idas_site_code, 1);
    rc |= expect_int("site-id-area-stand-in", state->nxdn_last_ran_stand_in, 1);
    rc |= expect_int("site-id-no-location-site", state->nxdn_location_site_code, 0);
    rc |= expect_int("site-id-no-location-sys", (int)state->nxdn_location_sys_code, 0);
    rc |= expect_int("site-id-no-system", (int)state->nxdn_idas_system_id, 0);
    rc |= expect_string("site-id-category", state->nxdn_location_category, "Type-D");

    /* A code above 31 needs all eight bits. */
    write_scch_site_id(message, 0U, 0U, 1U, 200U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("site-id-code-200", state->nxdn_idas_site_code, 200);
    rc |= expect_int("site-id-area-0", (int)state->nxdn_last_ran, 0);
    rc |= expect_int("site-id-identity-code-200", state->rx_id.nxdn_idas_site_code, 200);
    rc |= expect_int("site-id-identity-area-0", state->rx_id.nxdn_idas_area, 0);

    /* Reserved codes (0, 251-255) name no site. */
    write_scch_site_id(message, 0U, 0U, 1U, 251U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("site-id-reserved-251", state->nxdn_idas_site_code, 200);
    write_scch_site_id(message, 0U, 0U, 1U, 0U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("site-id-reserved-0", state->nxdn_idas_site_code, 200);
    /* Nor does the reserved Site Type 00 (§6.6.4 Table 6.6-2), whatever its code: the received identity refuses the
       pair, and the site code kept refuses it too. */
    write_scch_site_id(message, 0U, 0U, 0U, 55U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("site-id-reserved-type", state->nxdn_idas_site_code, 200);
    rc |= expect_int("site-id-reserved-type-identity", state->rx_id.nxdn_idas_site_code, 200);

    /* One SCCH's 7-bit CRC has not confirmed the run: decoded, not kept. */
    state->nxdn_confirm_scch_streak = 1U;
    write_scch_site_id(message, 0U, 0U, 1U, 7U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("site-id-unconfirmed-scch", state->nxdn_idas_site_code, 200);
    rc |= expect_int("site-id-unconfirmed-scch-identity", state->rx_id.nxdn_idas_site_code, 200);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* An outbound INFO2 has the INFO4 format (NXDN TS 1-E §6.5.3.3; TS 2-E Tables 5.1-2..5.1-4, "OSM INFO4 / INFO2"): a
 * site ID, free, idle or halt repeater message there names no unit, so near voice sync it must not become the call's
 * target. A busy repeater message's destination still is the call's target. */
static int
test_osm_info2_special_messages_are_not_targets(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    uint8_t message[32];
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    int rc = 0;
    reset_assignment_capture();
    reset_location_sentinels(state);
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    state->p25_cc_freq = 851012500L;
    state->trunk_cc_freq = 851012500L;
    state->nxdn_confirmed = 1;
    state->nxdn_confirm_scch_streak = 2U;
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x0456U,
        .policy_target_id = 0x0456U,
        .ota_source_id = 0x0123U,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    state->last_vc_sync_time = dsd_decode_time();

    dsd_call_snapshot call;
    /* Site ID, structure 10b (INFO2), outbound. */
    write_scch_site_id(message, 2U, 0U, 3U, 7U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("osm-info2-site-id-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("osm-info2-site-id-target", call.ota_target_id, 0x0456U);
    rc |= expect_u64("osm-info2-site-id-source", call.ota_source_id, 0x0123U);
    rc |= expect_int("osm-info2-site-id-code", state->nxdn_idas_site_code, 7);
    rc |= expect_int("osm-info2-site-id-no-tune", g_tune_freq_calls, 0);
    rc |= expect_int("osm-info2-site-id-not-tuned", opts->trunk_is_tuned, 0);

    static const uint16_t special_ids[] = {2044U, 2045U, 2046U};
    for (size_t i = 0U; i < sizeof(special_ids) / sizeof(special_ids[0]); i++) {
        DSD_MEMSET(message, 0, sizeof(message));
        write_bits_u64(message, 0U, 2U, 2U);
        write_bits_u64(message, 3U, 3U, 5U);
        write_bits_u64(message, 8U, 4U, 5U);
        write_bits_u64(message, 13U, special_ids[i], 11U);
        NXDN_decode_scch(opts, state, message, 1U);
        rc |= expect_int("osm-info2-special-call", dsd_call_state_get(state, 0U, &call), 1);
        rc |= expect_u64("osm-info2-special-target", call.ota_target_id, 0x0456U);
    }
    rc |= expect_int("osm-info2-special-no-tune", g_tune_freq_calls, 0);

    /* A busy repeater message names a call's destination: the call heard here only when its go-to repeater is the
     * receiver's. Repeater 5 has no frequency mapped, so it cannot be placed and the call keeps its target. */
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_u64(message, 0U, 2U, 2U);
    write_bits_u64(message, 3U, 5U, 5U);
    write_bits_u64(message, 13U, 0x0321U, 11U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("osm-info2-busy-unmapped-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("osm-info2-busy-unmapped-target", call.ota_target_id, 0x0456U);

    /* Repeater 5 mapped, and the receiver there (a rigctl peer on an audio input reports it). */
    g_mapped_channel = 5U;
    g_mapped_channel_freq = 852512500L;
    opts->use_rigctl = 1;
    g_current_rigctl_freq = 852512500L;
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("osm-info2-busy-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("osm-info2-busy-target", call.ota_target_id, 0x0321U);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
expect_not_contains(const char* tag, const char* got, const char* unwanted) {
    if (strstr(got, unwanted) != NULL) {
        DSD_FPRINTF(stderr, "%s: expected output without '%s', got '%s'\n", tag, unwanted, got);
        return 1;
    }
    return 0;
}

/* An SCCH's 25 layer-3 bits from a "before coding" value of NXDN TS 2-B §5.1.2: 7 hex digits, the upper 25 bits
 * valid, Octet 0 bit 7 first. */
static void
scch_from_ts2b(uint8_t* message, uint32_t before_coding) {
    DSD_MEMSET(message, 0, 32);
    for (size_t i = 0U; i < 25U; i++) {
        message[i] = (uint8_t)((before_coding >> (27U - i)) & 1U);
    }
}

/* An SCCH of a confirmed transmission, with a live Type-D call (source 0x123, target 0x456) and voice heard now. */
static int
type_d_scch_live_call(dsd_opts** opts_out, dsd_state** state_out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    reset_assignment_capture();
    state->nxdn_confirmed = 1;
    state->nxdn_confirm_scch_streak = 2U;
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x0456U,
        .policy_target_id = 0x0456U,
        .ota_source_id = 0x0123U,
    };
    dsd_call_snapshot call;
    if (dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) <= 0
        || dsd_call_state_get(state, 0U, &call) <= 0) {
        DSD_FPRINTF(stderr, "type-d-scch-live-call: the call could not be made\n");
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
        return 1;
    }
    state->last_vc_sync_time = dsd_decode_time();
    *opts_out = opts;
    *state_out = state;
    return 0;
}

static void
type_d_scch_free(dsd_opts* opts, dsd_state* state) {
    if (state != NULL) {
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
}

static int decode_on_repeater_5(const uint8_t* message, uint8_t direction, int recent_voice,
                                dsd_call_snapshot* call_out, int* tunes_out, dsd_state** state_out,
                                dsd_opts** opts_out);
static void write_scch_identity(uint8_t* message, uint8_t structure, uint8_t rep1, uint8_t prefix, uint16_t id,
                                uint8_t bit24);

/*
 * The ID field of an INFO2, INFO3 and INFO4 (NXDN TS 1-E §6.5.2-6.5.3, Figs 6.5-1, 6.5-2, 6.5-4, 6.5-9) is always a
 * unit or group ID, and 31 is a Standard ID (Tables 6.6-5 and 6.6-6: 1-2000). A source 31 is the call's source, as the
 * TS 2-B §5.1.2 test vector's source 0x3E7 is.
 */
static int
test_type_d_scch_unit_id_31_is_a_unit(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    dsd_call_snapshot call;
    int rc = 0;

    /* ISM INFO3 pattern 2: Repeater in Use 1, Home Repeater 1, Source Unit ID 0x3E7. */
    scch_from_ts2b(message, 0x410BE70U);
    NXDN_decode_scch(opts, state, message, 0U);
    rc |= expect_int("scch-id-ts2b-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("scch-id-ts2b-source", call.ota_source_id, 0x3E7U);

    /* The same message from source 31. */
    scch_from_ts2b(message, 0x41081F0U);
    dsd_test_capture_stderr cap;
    char out[2048];
    if (dsd_test_capture_stderr_begin(&cap, "nxdn_scch_id31") != 0) {
        type_d_scch_free(opts, state);
        return 1;
    }
    NXDN_decode_scch(opts, state, message, 0U);
    (void)dsd_test_capture_stderr_end(&cap);
    (void)dsd_test_capture_stderr_read(&cap, out, sizeof(out));
    rc |= expect_int("scch-id-31-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("scch-id-31-source", call.ota_source_id, 31U);
    rc |= expect_contains("scch-id-31-printed", out, "SRC: 31");
    rc |= expect_not_contains("scch-id-31-no-iv", out, "IV");

    /* OSM INFO2 naming destination 31 (Go to Repeater 1, Home Repeater 1): a target message. */
    scch_from_ts2b(message, 0x81081F0U);
    if (dsd_test_capture_stderr_begin(&cap, "nxdn_scch_id31") != 0) {
        type_d_scch_free(opts, state);
        return 1;
    }
    NXDN_decode_scch(opts, state, message, 1U);
    (void)dsd_test_capture_stderr_end(&cap);
    (void)dsd_test_capture_stderr_read(&cap, out, sizeof(out));
    rc |= expect_contains("scch-id-31-target-printed", out, "TGT: 31");
    rc |= expect_not_contains("scch-id-31-target-no-iv", out, "IV");
    type_d_scch_free(opts, state);

    /* With the receiver on the message's repeater (5), the target update takes ID 31 as the call's target. */
    int tunes = 0;
    write_scch_identity(message, 2U, 5U, 1U, 31U, 0U);
    if (decode_on_repeater_5(message, 1U, 1, &call, &tunes, &state, &opts) != 0) {
        return 1;
    }
    rc |= expect_u64("scch-id-31-matched-target", call.ota_target_id, 31U);
    rc |= expect_u64("scch-id-31-matched-policy-target", call.policy_target_id, 31U);
    type_d_scch_free(opts, state);
    /* A busy INFO4 naming destination 31 on repeater 5, no voice heard lately: followed there, its activity noted. */
    write_scch_identity(message, 0U, 5U, 1U, 31U, 0U);
    if (decode_on_repeater_5(message, 1U, 0, &call, &tunes, &state, &opts) != 0) {
        return 1;
    }
    rc |= expect_int("scch-id-31-busy-tune", tunes, 1);
    rc |= expect_int("scch-id-31-busy-activity", recent_activity_entries(state), 1);
    type_d_scch_free(opts, state);
    return rc;
}

/*
 * The one cipher Type-D defines is Scramble (NXDN TS 1-E Table 6.6-31; TS 1-F §16): its 15-stage register is loaded
 * from the key at each superframe's first SCCH and runs on across the four frames (TS 1-F §16.4.2). No SCCH message
 * carries cipher state (TS 1-E §6.5), so none may rewrite the decoder's working register or IV (`nxdn_payload_mi`): not an
 * INFO2 naming destination 31, not an INFO1 with its Spare bit set. The call's crypto keeps the IV it had.
 */
static int
test_type_d_scch_never_rewrites_cipher_state(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    dsd_call_snapshot call;
    int rc = 0;
    state->nxdn_cipher_type = 1U;
    state->nxdn_payload_mi = 0x1234U; // the scrambler register partway through the superframe

    scch_from_ts2b(message, 0x81081F0U); // OSM INFO2, destination 31
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_u64("scch-cipher-state-info2-id31", state->nxdn_payload_mi, 0x1234U);

    /* OSM INFO1 (TS 2-B: Free Repeater 1 = 2, Free Repeater 2 = 3), Key ID 0x2D and the Spare bit set. */
    scch_from_ts2b(message, 0xC218000U);
    write_bits_u64(message, 18U, 0x2DU, 6U);
    message[24] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_u64("scch-cipher-state-info1-spare", state->nxdn_payload_mi, 0x1234U);
    rc |= expect_int("scch-cipher-state-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("scch-cipher-state-call-mi", call.mi, 0U);
    rc |= expect_int("scch-cipher-state-cipher", state->nxdn_cipher_type, 1);

    type_d_scch_free(opts, state);
    return rc;
}

/* An SCCH of @p structure, repeater field @p rep1, prefix field @p prefix, ID @p id and bit 24 @p bit24. */
static void
write_scch_identity(uint8_t* message, uint8_t structure, uint8_t rep1, uint8_t prefix, uint16_t id, uint8_t bit24) {
    DSD_MEMSET(message, 0, 32U);
    write_bits_u64(message, 0U, structure, 2U);
    write_bits_u64(message, 3U, rep1, 5U);
    write_bits_u64(message, 8U, prefix, 5U);
    write_bits_u64(message, 13U, id, 11U);
    message[24] = bit24;
}

/* The live call's target and source after an SCCH, each from a fresh live call with the receiver on repeater 5. */
static int
decode_on_repeater_5(const uint8_t* message, uint8_t direction, int recent_voice, dsd_call_snapshot* call_out,
                     int* tunes_out, dsd_state** state_out, dsd_opts** opts_out) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    DSD_MEMSET(call_out, 0, sizeof(*call_out));
    *tunes_out = 0;
    *state_out = NULL;
    *opts_out = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    opts->use_rigctl = 1;
    state->p25_cc_freq = 851012500L;
    state->trunk_cc_freq = 851012500L;
    g_mapped_channel = 5U;
    g_mapped_channel_freq = 852512500L;
    g_current_rigctl_freq = recent_voice ? 852512500L : 851012500L;
    if (!recent_voice) {
        state->last_vc_sync_time = 0;
    }
    NXDN_decode_scch(opts, state, message, direction);
    *tunes_out = g_tune_freq_calls;
    (void)dsd_call_state_get(state, 0U, call_out);
    g_mapped_channel = 0U;
    g_mapped_channel_freq = 0L;
    g_current_rigctl_freq = 0;
    *state_out = state;
    *opts_out = opts;
    return 0;
}

/*
 * Home Repeater / Prefix 31 is reserved (NXDN TS 1-E Table 6.6-4), and a reserved value makes the field's content not
 * valid (Table 9.1-1). A unit ID is unique only within its home repeater or prefix (§6.6.7), so an INFO2, INFO3 or busy
 * INFO4 with prefix 31 names no unit: printed, its ID only through the key redaction (some decoders read IV bits
 * there), and acting on nothing -- no source, target, recent activity or tune. Each check has a control with prefix 3
 * that does act, with the receiver on the message's repeater.
 */
static int
test_type_d_scch_reserved_prefix_names_no_unit(void) {
    uint8_t message[32];
    dsd_call_snapshot call;
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    char out[2048];
    dsd_test_capture_stderr cap;
    int tunes = 0;
    int rc = 0;

    for (uint8_t prefix = 3U; prefix <= 31U; prefix = (uint8_t)(prefix + 28U)) {
        const int reserved = prefix == 31U;
        /* OSM INFO3: source 1234. */
        write_scch_identity(message, 1U, 2U, prefix, 1234U, 0U);
        if (dsd_test_capture_stderr_begin(&cap, "nxdn_scch_prefix31") != 0) {
            return 1;
        }
        const int failed = decode_on_repeater_5(message, 1U, 1, &call, &tunes, &state, &opts);
        (void)dsd_test_capture_stderr_end(&cap);
        if (failed) {
            return 1;
        }
        (void)dsd_test_capture_stderr_read(&cap, out, sizeof(out));
        rc |= expect_u64(reserved ? "scch-prefix31-info3-source" : "scch-prefix3-info3-source", call.ota_source_id,
                         reserved ? 0x0123U : 1234U);
        if (reserved) {
            rc |= expect_contains("scch-prefix31-info3-redacted", out, "[redacted]");
            rc |= expect_not_contains("scch-prefix31-info3-id-hidden", out, "1234");
        }
        type_d_scch_free(opts, state);

        /* OSM INFO2 for repeater 5, the receiver's: destination 1234, a private call. */
        write_scch_identity(message, 2U, 5U, prefix, 1234U, 1U);
        if (decode_on_repeater_5(message, 1U, 1, &call, &tunes, &state, &opts) != 0) {
            return 1;
        }
        rc |= expect_u64(reserved ? "scch-prefix31-info2-target" : "scch-prefix3-info2-target", call.ota_target_id,
                         reserved ? 0x0456U : 1234U);
        type_d_scch_free(opts, state);

        /* Busy INFO4 for repeater 5 with no voice in the last second: followed, unless the prefix is reserved. */
        write_scch_identity(message, 0U, 5U, prefix, 1234U, 0U);
        if (decode_on_repeater_5(message, 1U, 0, &call, &tunes, &state, &opts) != 0) {
            return 1;
        }
        rc |= expect_int(reserved ? "scch-prefix31-busy-no-tune" : "scch-prefix3-busy-tunes", tunes, reserved ? 0 : 1);
        rc |= expect_int(reserved ? "scch-prefix31-busy-no-activity" : "scch-prefix3-busy-activity",
                         recent_activity_entries(state), reserved ? 0 : 1);
        type_d_scch_free(opts, state);
    }
    return rc;
}

/*
 * A message with the reserved prefix changes nothing past its own frame (NXDN TS 1-E Table 9.1-1): not the area the
 * received identity and the terminal keep, not the control channel sync clock, and it expires no recent activity. Nor
 * does it leave the carrier's Type-D layout evidence (nxdn_scch_prepare_type_d(), issue #903): a frame reads its own
 * layout from its classification (dsd_state::nxdn_frame_type_d), never from content TS 1-E does not define. The control
 * with prefix 3 leaves it.
 */
static int
test_type_d_scch_reserved_prefix_keeps_no_state(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    int rc = 0;
    const uint64_t start_ns = 1000000000000ULL;
    dsd_decode_clock_use_test(start_ns);
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x0777U,
        .policy_target_id = 0x0777U,
        .channel = 9U,
    };
    (void)dsd_recent_activity_publish(state, 9U, &observation, "Active", 0U);
    dsd_rxid_note_nxdn_idas_area(state, 0U);
    state->nxdn_last_ran = 0;
    state->last_cc_sync_time = 5;
    state->nxdn_location_category[0] = '\0';
    dsd_decode_clock_use_test(start_ns + ((uint64_t)DSD_RECENT_ACTIVITY_TTL_MS + 5000ULL) * 1000000ULL);

    /* Area 1, prefix 31: an INFO3, then a busy INFO4. */
    write_scch_identity(message, 1U, 2U, 31U, 1234U, 0U);
    message[2] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);
    write_scch_identity(message, 0U, 6U, 31U, 1234U, 0U);
    message[2] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_string("scch-prefix31-no-layout", state->nxdn_location_category, "");
    rc |= expect_int("scch-prefix31-area-kept", (int)state->nxdn_last_ran, 0);
    rc |= expect_int("scch-prefix31-rxid-area", state->rx_id.nxdn_idas_area, 0);
    rc |= expect_int("scch-prefix31-cc-sync", (int)state->last_cc_sync_time, 5);
    rc |= expect_int("scch-prefix31-activity-kept", recent_activity_entries(state), 1);

    /* The control: the same INFO3 with prefix 3 takes the area and runs the expiry. */
    write_scch_identity(message, 1U, 2U, 3U, 1234U, 0U);
    message[2] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);
    write_scch_identity(message, 0U, 6U, 3U, 1234U, 0U);
    message[2] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("scch-prefix3-area", (int)state->nxdn_last_ran, 1);
    rc |= expect_int("scch-prefix3-rxid-area", state->rx_id.nxdn_idas_area, 1);
    rc |= expect_int("scch-prefix3-activity-expired", recent_activity_entries(state), 1);
    rc |= expect_string("scch-prefix3-layout", state->nxdn_location_category, "Type-D");

    dsd_decode_clock_use_test(start_ns);
    type_d_scch_free(opts, state);
    return rc;
}

/*
 * The idle, halt, free repeater and site ID messages are outbound INFO4 (and INFO2) layouts only (NXDN TS 1-E §6.5.3.1
 * Figs 6.5-5..6.5-8). An inbound INFO4 (Fig 6.5-1) carrying ID 2041 or 2046 is a destination message: its repeater and
 * prefix bits are no site code, and it clears no recent activity. An outbound site ID whose site code ends in five 1
 * bits (bits 8-12 = 31) is still a site ID, not a reserved prefix.
 */
static int
test_type_d_scch_status_messages_are_outbound(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    int rc = 0;
    state->nxdn_idas_site_code = 200U;
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 0x0777U,
        .policy_target_id = 0x0777U,
        .channel = 16U,
    };
    (void)dsd_recent_activity_publish(state, 16U, &observation, "Active", 0U);

    /* Inbound INFO4: Repeater in Use 16, prefix 31, ID 2041 -- read as a site ID, site code 0x1F (31). */
    write_scch_identity(message, 0U, 16U, 31U, 2041U, 0U);
    NXDN_decode_scch(opts, state, message, 0U);
    rc |= expect_int("scch-inbound-2041-no-site", state->nxdn_idas_site_code, 200);
    /* Inbound INFO4: Repeater in Use 16, prefix 3, ID 2046 -- not an idle message, and no group 3-2046 either (a status
       ID names no destination, TS 1-E Tables 6.6-5, 6.6-6): the original entry itself survives. */
    write_scch_identity(message, 0U, 16U, 3U, 2046U, 0U);
    NXDN_decode_scch(opts, state, message, 0U);
    rc |= expect_int("scch-inbound-2046-one-entry", recent_activity_entries(state), 1);
    dsd_recent_activity_snapshot recent;
    int original = 0;
    if (dsd_recent_activity_copy_snapshot(state, &recent) == 1) {
        for (size_t i = 0; i < DSD_RECENT_ACTIVITY_COUNT; i++) {
            original += recent.entries[i].updated_m_ms != 0U && recent.entries[i].observation.ota_target_id == 0x0777U;
        }
    }
    rc |= expect_int("scch-inbound-2046-keeps-the-entry", original, 1);

    /* Outbound site ID, site type 01, site code 63 (bits 8-12 all 1). */
    write_scch_site_id(message, 0U, 0U, 1U, 63U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("scch-outbound-site-code-63", state->nxdn_idas_site_code, 63);

    type_d_scch_free(opts, state);
    return rc;
}

/*
 * An INFO2 has INFO4's format (NXDN TS 1-E §6.5.2.3, §6.5.3.3): its G/U bit classifies the destination it names, which
 * the live call takes when the message's repeater is the receiver's -- unit 31 included (a Standard ID).
 */
static int
test_type_d_scch_info2_classifies_its_target(void) {
    uint8_t message[32];
    dsd_call_snapshot call;
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    int tunes = 0;
    int rc = 0;
    for (uint8_t gu = 0U; gu <= 1U; gu++) {
        write_scch_identity(message, 2U, 5U, 1U, 31U, gu);
        if (decode_on_repeater_5(message, 1U, 1, &call, &tunes, &state, &opts) != 0) {
            return 1;
        }
        rc |= expect_u64(gu ? "scch-info2-private-target" : "scch-info2-group-target", call.ota_target_id, 31U);
        rc |= expect_int(gu ? "scch-info2-private-kind" : "scch-info2-group-kind", call.kind,
                         gu ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE);
        type_d_scch_free(opts, state);
    }
    return rc;
}

/* An outbound INFO1 call option: Free Repeater 1 = 2, Free Repeater 2 = 3 (TS 2-B), cipher @p cipher, key @p key_id. */
static void
write_scch_call_option(uint8_t* message, uint8_t cipher, uint8_t key_id) {
    scch_from_ts2b(message, 0xC218000U);
    write_bits_u64(message, 16U, cipher, 2U);
    write_bits_u64(message, 18U, key_id, 6U);
}

/*
 * A call option publishes its cipher and key, never the decoder's working register as the call's MI: on a scrambled
 * call that register is loaded from the key (NXDN TS 1-F §16.4.2), and the MI reaches event history and the API feed.
 * The MI the call takes is one the air carried, a VCALL_IV's, which a later call option keeps (and leaves in the
 * register). test_nxdn_history_mi_only_from_received_iv() covers a register the scrambler ran on.
 */
static int
test_type_d_scch_publishes_no_register_mi(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    dsd_call_snapshot call;
    int rc = 0;
    state->R = 0x5A5AU; // the scrambler key
    state->nxdn_payload_mi = state->R;
    write_scch_call_option(message, 1U, 3U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("scch-mi-scramble-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("scch-mi-scramble-algid", call.algid, 1);
    rc |= expect_int("scch-mi-scramble-key-id", call.kid, 3);
    rc |= expect_u64("scch-mi-scramble-no-register", call.mi, 0U);
    type_d_scch_free(opts, state);

    /* A Type-C VCALL_IV's 64-bit IV is the call's MI; an SCCH call option afterwards keeps it. */
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t iv_bits[96];
    DSD_MEMSET(iv_bits, 0, sizeof(iv_bits));
    write_vcall_iv_fields(iv_bits, 0x1122334455667788ULL);
    NXDN_Elements_Content_decode(opts, state, iv_bits, sizeof(iv_bits));
    rc |= expect_int("scch-mi-iv-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("scch-mi-iv-received", call.mi, 0x1122334455667788ULL);
    write_scch_call_option(message, 1U, 3U);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("scch-mi-iv-kept-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("scch-mi-iv-kept", call.mi, 0x1122334455667788ULL);
    rc |= expect_u64("scch-mi-iv-register-untouched", state->nxdn_payload_mi, 0x1122334455667788ULL);
    type_d_scch_free(opts, state);
    return rc;
}

/*
 * Cipher Types 10 and 11 are reserved on Type-D (NXDN TS 1-E Table 6.6-31), shown as DES and AES. A call option naming
 * one is kept as any other: the call decryptable with a key loaded, pending without.
 * Its MI is only an IV received over the air: none while the working register holds the key a followed assignment
 * loaded, the VCALL_IV's once one comes, which also arms the keystream (nxdn_session.iv_waits).
 */
static int
test_type_d_scch_reserved_cipher_mi_is_received(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t message[32];
    dsd_call_snapshot call;
    int rc = 0;

    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    state->R = 0x0123456789ABCDEFULL;
    state->nxdn_payload_mi = state->R; /* a key an assignment loaded (nxdn_vcall_assgn_load_scrambler_key()) */
    for (int repeat = 0; repeat < 3; repeat++) {
        write_scch_call_option(message, 2U, 0x2AU);
        NXDN_decode_scch(opts, state, message, 1U);
    }
    rc |= expect_int("scch-des-cipher", state->nxdn_cipher_type, 2);
    rc |= expect_int("scch-des-key-id", state->nxdn_key, 0x2A);
    rc |= expect_int("scch-des-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("scch-des-algid", call.algid, 2);
    rc |= expect_u64("scch-des-no-mi-from-the-key", call.mi, 0U);
    /* The IV comes: the keystream is armed for DES, and that IV is the call's MI. */
    uint8_t iv_bits[96];
    DSD_MEMSET(iv_bits, 0, sizeof(iv_bits));
    write_vcall_iv_fields(iv_bits, 0x1122334455667788ULL);
    state->nxdn_location_category[0] = '\0'; /* the 64-bit form */
    NXDN_Elements_Content_decode(opts, state, iv_bits, sizeof(iv_bits));
    rc |= expect_int("scch-des-iv-armed", state->nxdn_session.iv_waits, 1);
    rc |= expect_int("scch-des-iv-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_u64("scch-des-iv-mi", call.mi, 0x1122334455667788ULL);
    type_d_scch_free(opts, state);

    /* No key: the call is encrypted and pending. */
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    write_scch_call_option(message, 3U, 0x2AU);
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("scch-aes-no-key-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("scch-aes-no-key-crypto", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("scch-aes-no-key-algid", call.algid, 3);
    type_d_scch_free(opts, state);
    return rc;
}

/*
 * A receiver ignores a Spare bit (NXDN TS 1-E Table 9.1-1), so an INFO1 with it set is the frame's SCCH like any: its
 * area is taken. Only its Call Option, Cipher Type and Key ID are not (D2: some decoders read IV parts there).
 */
static int
test_type_d_scch_spare_info1_takes_no_call_option(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    int rc = 0;
    dsd_rxid_note_nxdn_idas_area(state, 0U);
    state->nxdn_last_ran = 0;
    state->last_cc_sync_time = 5;
    write_scch_call_option(message, 1U, 0x2DU);
    message[2] = 1U;  /* area 1 */
    message[24] = 1U; /* Spare */
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("scch-spare-area-taken", (int)state->nxdn_last_ran, 1);
    rc |= expect_int("scch-spare-rxid-area-taken", state->rx_id.nxdn_idas_area, 1);
    rc |= expect_int("scch-spare-key-not-taken", (int)state->nxdn_key, 0);
    rc |= expect_int("scch-spare-cipher-not-taken", (int)state->nxdn_cipher_type, 0);
    /* The control: the same call option without the Spare bit takes its key too. */
    message[24] = 0U;
    NXDN_decode_scch(opts, state, message, 1U);
    rc |= expect_int("scch-call-option-key", (int)state->nxdn_key, 0x2D);
    type_d_scch_free(opts, state);
    return rc;
}

/* A live group call to 0x456 on the receiver's repeater 5, its destination prefix 1 named by a busy message. */
static int
type_d_call_on_repeater_5(dsd_opts** opts_out, dsd_state** state_out) {
    if (type_d_scch_live_call(opts_out, state_out) != 0) {
        return 1;
    }
    dsd_opts* opts = *opts_out;
    dsd_state* state = *state_out;
    opts->use_rigctl = 1;
    g_mapped_channel = 5U;
    g_mapped_channel_freq = 852512500L;
    g_current_rigctl_freq = 852512500L;
    uint8_t message[32];
    write_scch_identity(message, 0U, 5U, 1U, 0x0456U, 0U); /* busy: prefix 1, the call's own target */
    NXDN_decode_scch(opts, state, message, 1U);
    return 0;
}

static void
type_d_call_on_repeater_5_free(dsd_opts* opts, dsd_state* state) {
    g_mapped_channel = 0U;
    g_mapped_channel_freq = 0L;
    g_current_rigctl_freq = 0;
    type_d_scch_free(opts, state);
}

/* An SCCH refused as not valid says which field is at fault, never blaming a valid one: an outbound INFO3 from source 31
   whose Free Repeater 1 is the reserved 31 (Table 6.6-8), and a site ID message naming site 17 under the reserved Site
   Type 00 (Table 6.6-2). */
static int
test_type_d_scch_diagnostics_name_the_field(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    dsd_test_capture_stderr cap;
    char out[2048];
    int rc = 0;
    write_scch_identity(message, 1U, 31U, 3U, 31U, 0U);
    if (dsd_test_capture_stderr_begin(&cap, "nxdn_scch_field") != 0) {
        type_d_scch_free(opts, state);
        return 1;
    }
    NXDN_decode_scch(opts, state, message, 1U);
    write_scch_site_id(message, 0U, 0U, 0U, 17U);
    NXDN_decode_scch(opts, state, message, 1U);
    write_scch_identity(message, 0U, 4U, 31U, 2044U, 0U); /* free repeater message: Free Repeater 2 is 31 */
    NXDN_decode_scch(opts, state, message, 1U);
    write_scch_call_option(message, 1U,
                           0x2DU); /* an INFO1 with its Spare bit set and Free Repeater 2 the reserved 31 */
    write_bits_u64(message, 8U, 31U, 5U);
    message[24] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);
    (void)dsd_test_capture_stderr_end(&cap);
    (void)dsd_test_capture_stderr_read(&cap, out, sizeof(out));
    rc |= expect_contains("scch-field-free-repeater", out, "Not valid: Free Repeater 1 reserved (ID 31)");
    rc |= expect_not_contains("scch-field-no-id-blamed", out, "ID 31 (not valid");
    rc |= expect_contains("scch-field-site-type", out, "Site Code: 17; (not valid: Site Type reserved)");
    rc |= expect_contains("scch-field-free-repeater-2", out,
                          "Free Repeater 2: 31; (not valid: Free Repeater 2 reserved)");
    rc |= expect_contains("scch-field-spare-info1", out,
                          "(call option not taken); Fields: [redacted]; (not valid: Free "
                          "Repeater 2 reserved)");
    type_d_scch_free(opts, state);
    return rc;
}

/* An INFO3's sender is one unit (TS 1-E §6.6.7.2): one naming the Idle Repeater code (2046) or a reserved ID (2001-2040,
   Table 6.6-5) names no talker, so the live call's source stands. */
static int
test_type_d_info3_sender_must_be_a_unit(void) {
    static const uint16_t k_ids[] = {2046U, 2001U, 2047U};
    int rc = 0;
    for (size_t i = 0; i < sizeof(k_ids) / sizeof(k_ids[0]); i++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (type_d_scch_live_call(&opts, &state) != 0) {
            return 1;
        }
        uint8_t message[32];
        dsd_call_snapshot call;
        write_scch_identity(message, 1U, 2U, 3U, k_ids[i], 0U);
        NXDN_decode_scch(opts, state, message, 1U);
        rc |= expect_int("info3-sender-call", dsd_call_state_get(state, 0U, &call), 1);
        rc |= expect_u64("info3-sender-not-a-unit-keeps-the-source", call.ota_source_id, 0x0123U);
        type_d_scch_free(opts, state);
    }
    return rc;
}

/*
 * ID 0 is the Null ID (NXDN TS 1-E Tables 6.6-5, 6.6-6): an INFO2 or a busy INFO4 naming it on the receiver's repeater
 * names no destination, so its G/U bit classifies nothing -- the live group call keeps its target and class.
 */
static int
test_type_d_null_id_names_no_destination(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    int rc = 0;
    dsd_call_snapshot call;
    uint8_t message[32];
    for (int info2 = 0; info2 < 2; info2++) {
        if (type_d_call_on_repeater_5(&opts, &state) != 0) {
            return 1;
        }
        write_scch_identity(message, info2 ? 2U : 0U, 5U, 1U, 0U, 1U);
        NXDN_decode_scch(opts, state, message, 1U);
        const char* tag = info2 ? "info2-null-id" : "info4-null-id";
        rc |= expect_int(tag, dsd_call_state_get(state, 0U, &call), 1);
        rc |= expect_u64(tag, call.ota_target_id, 0x0456U);
        rc |= expect_int(tag, call.kind, DSD_CALL_KIND_GROUP_VOICE);
        type_d_call_on_repeater_5_free(opts, state);
    }
    /* Nor does a busy INFO4 naming it note any recent activity; one naming a unit does (the control). */
    for (int named = 0; named < 2; named++) {
        if (type_d_scch_live_call(&opts, &state) != 0) {
            return 1;
        }
        write_scch_identity(message, 0U, 5U, 1U, named ? 0x0456U : 0U, 1U);
        NXDN_decode_scch(opts, state, message, 1U);
        rc |= expect_int(named ? "info4-unit-activity" : "info4-null-id-no-activity", recent_activity_entries(state),
                         named ? 1 : 0);
        type_d_scch_free(opts, state);
    }
    return rc;
}

/* An INFO2 with Repeater in Use / Go to Repeater 31 ends the sending, as an INFO4 does (TS 2-E Table 5.1-5: structure
 * 00b or 10b), whatever repeater the receiver is on. */
static int
test_type_d_info2_eot_ends_the_call(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    int rc = 0;
    dsd_call_snapshot call;
    uint8_t message[32];
    if (type_d_call_on_repeater_5(&opts, &state) != 0) {
        return 1;
    }
    write_scch_identity(message, 2U, 31U, 1U, 0x0456U, 0U);
    state->nxdn_frame_ends_voice = 0U;
    NXDN_decode_scch(opts, state, message, 1U);
    /* The SCCH has a 7-bit CRC and shares its place with a SACCH: it ends the call, not the voice. */
    rc |= expect_int("info2-eot-leaves-the-voice", state->nxdn_frame_ends_voice, 0);
    rc |= expect_int("info2-eot-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("info2-eot-ended", call.phase, DSD_CALL_PHASE_ENDED);
    type_d_call_on_repeater_5_free(opts, state);
    return rc;
}

/* An inbound INFO1's Pass Character is fixed at 31 (TS 1-E Fig 6.5-3; TS 2-E Table 5.1-12): one with another value is
 * not that message, and its cipher and key are not taken. */
static int
test_type_d_inbound_info1_needs_its_pass_character(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    int rc = 0;
    uint8_t message[32];
    for (int pass = 0; pass < 2; pass++) {
        if (type_d_scch_live_call(&opts, &state) != 0) {
            return 1;
        }
        scch_from_ts2b(message, 0xC1F8000U); /* ISM INFO1: Repeater in Use 1, Pass Character 31 */
        if (pass == 0) {
            write_bits_u64(message, 8U, 3U, 5U);
        }
        write_bits_u64(message, 16U, 1U, 2U);
        write_bits_u64(message, 18U, 0x2AU, 6U);
        NXDN_decode_scch(opts, state, message, 0U);
        rc |= expect_int(pass == 0 ? "inbound-info1-pass-3-key" : "inbound-info1-pass-31-key", state->nxdn_key,
                         pass == 0 ? 0 : 0x2A);
        type_d_scch_free(opts, state);
    }
    return rc;
}

/*
 * INFO1 (NXDN TS 1-E Figs 6.5-3 and 6.5-10): the inbound one carries the Pass Character (31) where the outbound one
 * carries Free Repeater 2, and its 3-bit Call Option is Emergency, T-Type and Priority (§6.6.20 Fig 6.6-7; TS 2-E
 * Tables 5.1-12 and 5.1-14: 010b a multi trunked system's call, 110b its emergency call), not a Voice Call Option. An
 * INFO1 with its Spare bit set is not defined; what it carries is printed only through the key redaction, and never the
 * decoder's working cipher state.
 */
static int
test_type_d_scch_info1_fields_print(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (type_d_scch_live_call(&opts, &state) != 0) {
        return 1;
    }
    uint8_t message[32];
    char out[4096];
    dsd_test_capture_stderr cap;
    int rc = 0;
    if (dsd_test_capture_stderr_begin(&cap, "nxdn_scch_info1") != 0) {
        type_d_scch_free(opts, state);
        return 1;
    }
    scch_from_ts2b(message, 0xC1F8000U); // ISM INFO1 (TS 2-B): Repeater in Use 1, Pass Character 31
    NXDN_decode_scch(opts, state, message, 0U);
    (void)dsd_test_capture_stderr_end(&cap);
    (void)dsd_test_capture_stderr_read(&cap, out, sizeof(out));
    rc |= expect_contains("scch-info1-ism-pass", out, "Pass Character: 31");
    rc |= expect_contains("scch-info1-ism-single", out, "Single Trunked System");
    rc |= expect_not_contains("scch-info1-ism-no-duplex", out, "Duplex");

    if (dsd_test_capture_stderr_begin(&cap, "nxdn_scch_info1") != 0) {
        type_d_scch_free(opts, state);
        return 1;
    }
    scch_from_ts2b(message, 0xC218000U);  // OSM INFO1 (TS 2-B): Free Repeater 1 = 2, Free Repeater 2 = 3
    write_bits_u64(message, 13U, 6U, 3U); // 110b: emergency call, multi trunked system
    NXDN_decode_scch(opts, state, message, 1U);
    (void)dsd_test_capture_stderr_end(&cap);
    (void)dsd_test_capture_stderr_read(&cap, out, sizeof(out));
    rc |= expect_contains("scch-info1-osm-free2", out, "Free Repeater 2: 3");
    rc |= expect_contains("scch-info1-osm-multi", out, "Multi Trunked System");
    rc |= expect_contains("scch-info1-osm-emergency", out, "Emergency");
    rc |= expect_not_contains("scch-info1-osm-no-duplex", out, "Duplex");

    /* Spare bit set, with a scrambled call's register freshly loaded from the key. */
    state->nxdn_cipher_type = 1U;
    state->R = 0x5A5AU;
    state->nxdn_payload_mi = state->R;
    if (dsd_test_capture_stderr_begin(&cap, "nxdn_scch_info1") != 0) {
        type_d_scch_free(opts, state);
        return 1;
    }
    scch_from_ts2b(message, 0xC218000U);
    write_bits_u64(message, 18U, 0x2DU, 6U);
    message[24] = 1U;
    NXDN_decode_scch(opts, state, message, 1U);
    (void)dsd_test_capture_stderr_end(&cap);
    (void)dsd_test_capture_stderr_read(&cap, out, sizeof(out));
    rc |= expect_contains("scch-info1-spare-redacted", out, "[redacted]");
    rc |= expect_not_contains("scch-info1-spare-no-key-state", out, "5A");
    rc |= expect_not_contains("scch-info1-spare-no-fragment", out, "0ED");

    type_d_scch_free(opts, state);
    return rc;
}

/* A Type-D VCALL's diagnostics name each party under its own prefix (TS 1-E §6.4.1.1 Fig 6.4-1), so a call to 03-0005
 * and one to 07-0005 print differently. */
static int
test_type_d_vcall_summary_names_prefixes(void) {
    static const uint16_t destinations[] = {0x1805U, 0x3805U};
    char outputs[2][4096];
    int rc = 0;
    for (size_t i = 0U; i < 2U; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        dsd_test_capture_stderr cap;
        uint8_t bits[64];
        if (!opts || !state) {
            free(state);
            free(opts);
            return 1;
        }
        DSD_MEMSET(bits, 0, sizeof(bits));
        DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", "Type-D");
        write_vcall_fields(bits, 0x01U, 0x00U, 1U, 0U, 0x1864U, destinations[i], 0U, 0U);
        if (dsd_test_capture_stderr_begin(&cap, "dsdneo_nxdn_vcall_typed") != 0) {
            free(state);
            free(opts);
            return 1;
        }
        NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
        if (dsd_test_capture_stderr_end(&cap) != 0 || read_capture_file(cap.path, outputs[i], sizeof outputs[i]) != 0) {
            (void)remove(cap.path);
            free(state);
            free(opts);
            return 1;
        }
        (void)remove(cap.path);
        rc |= expect_contains("type-d-vcall-src", outputs[i], "Src=03-0100 ");
        rc |= expect_contains("type-d-vcall-dst", outputs[i], i == 0U ? "Dst/TG=03-0005 " : "Dst/TG=07-0005 ");
        dsd_state_ext_free_all(state);
        free(state->event_history_s);
        free(state);
        free(opts);
    }
    rc |= (strcmp(outputs[0], outputs[1]) == 0) ? 1 : 0;
    return rc;
}

int
main(void) {
    int rc = 0;

    dsd_decode_clock_use_test(1000000000000ULL);
    dsd_trunk_tuning_hooks hooks = {0};
    hooks.tune_to_cc_request = test_tune_to_cc_request;
    hooks.tune_to_freq_request = test_tune_to_freq_request;
    dsd_trunk_tuning_hooks_set(hooks);
    rc |= test_decode_guards_and_unknown_dispatch();
    rc |= test_sacch_full_decode_crc_gate_and_reset();
    rc |= test_disc_trunk_return_clears_call_state();
    rc |= test_idle_keeps_active_call();
    rc |= test_release_ends_call_with_terminator_reason();
    rc |= test_sdcall_header_short_is_ignored();
    rc |= test_sdcall_iv_short_type_c_is_ignored();
    rc |= test_sdcall_iv_type_d_min_length_is_accepted();
    rc |= test_type_d_vcall_summary_names_prefixes();
    rc |= test_prop_form_alias_requires_marker();
    rc |= test_short_dcall_data_is_rejected(0x39U, "sdcall-data-short");
    rc |= test_short_dcall_data_is_rejected(0x0BU, "dcall-data-short");
    rc |= test_dst_id_info_complete_event();
    rc |= test_srv_info_anchors_control_channel_from_rigctl();
    rc |= test_cch_dfa_maps_secondary_channels_and_seeds_control_frequency();
    rc |= test_cch_dfa_control_channel_adoption_pinning();
    rc |= test_cch_dfa_first_cch_info_of_another_site();
    rc |= test_cch_dfa_foreign_cc_on_followed_channel();
    rc |= test_cch_channel_notation_adopts_nothing();
    rc |= test_data_call_headers_report_conventional_scan_activity();
    rc |= test_adj_site_skips_disabled_entries_for_channel_and_dfa_versions();
    rc |= test_sdcall_des_data_decrypts_and_resets();
    rc |= test_dcall_aes_data_decrypts_with_manual_key_and_iv();
    rc |= test_sdcall_des_imported_zero_key();
    rc |= test_dcall_nmea_length_excludes_crc32();
    rc |= test_data_call_block_count_and_pad();
    rc |= test_data_call_short_user_data();
    rc |= test_arib_vcall_uses_shifted_fields();
    rc |= test_vcall_des_keyloader_and_iv_signal();
    rc |= test_vcall_scrambler_keyloader_uses_active_nxdn48_profile();
    rc |= test_vcall_aes_keyloader_and_iv_signal();
    rc |= test_vcall_aes_key_flag_drives_crypto_state();
    rc |= test_vcall_imported_zero_keys_are_present();
    rc |= test_vcall_reports_the_key_its_cipher_selected();
    rc |= test_type_d_vcall_destination_key_uses_low_id();
    rc |= test_vcall_type_010_changes_no_cipher();
    rc |= test_type_d_split_needs_positive_evidence();
    rc |= test_type_d_data_headers_keep_prefix_text();
    rc |= test_vcall_aes_fallback_needs_a_full_key();
    rc |= test_vcall_iv_keeps_the_vcall_key_choice();
    rc |= test_type_d_scch_publishes_call_option_crypto();
    rc |= test_named_key_is_the_calls_key_id();
    rc |= test_unconfirmed_type_d_scch_acts_on_nothing();
    rc |= test_type_d_scch_never_touches_another_protocols_call();
    rc |= test_type_d_scch_values_are_not_access_codes();
    rc |= test_arib_tx_release_uses_shifted_fields_and_clears_call();
    rc |= test_assignment_group_grant_anchors_tunes_and_loads_scrambler();
    rc |= test_assignment_data_gate_and_duplicate_release();
    rc |= test_vcall_names_only_the_followed_voice_channel();
    rc |= test_short_buffers_never_read_past_their_length();
    rc |= test_type_d_srv_info_reads_system_id_and_site_code();
    rc |= test_traffic_channel_srv_info_does_not_anchor_control();
    rc |= test_type_d_site_id_message();
    rc |= test_type_d_adj_site_does_not_anchor_control();
    rc |= test_unconfirmed_site_broadcast_stamps_no_control_sync();
    rc |= test_osm_info2_special_messages_are_not_targets();
    rc |= test_type_d_scch_unit_id_31_is_a_unit();
    rc |= test_type_d_scch_never_rewrites_cipher_state();
    rc |= test_type_d_scch_reserved_prefix_names_no_unit();
    rc |= test_type_d_scch_reserved_prefix_keeps_no_state();
    rc |= test_type_d_scch_status_messages_are_outbound();
    rc |= test_type_d_scch_info2_classifies_its_target();
    rc |= test_type_d_scch_publishes_no_register_mi();
    rc |= test_type_d_scch_reserved_cipher_mi_is_received();
    rc |= test_type_d_scch_spare_info1_takes_no_call_option();
    rc |= test_type_d_null_id_names_no_destination();
    rc |= test_type_d_info3_sender_must_be_a_unit();
    rc |= test_type_d_scch_diagnostics_name_the_field();
    rc |= test_type_d_info2_eot_ends_the_call();
    rc |= test_type_d_inbound_info1_needs_its_pass_character();
    rc |= test_type_d_scch_info1_fields_print();
    dsd_decode_clock_use_system();

    if (rc == 0) {
        printf("NXDN_ELEMENT_BOUNDS: OK\n");
    }
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
