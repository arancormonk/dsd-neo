// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

// Smoke test: relaxed header acceptance for SAP=4 (IP-based) with CRC fail

#include <assert.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/fec/rs_12_9.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_abs_params.h"
#include "dmr_ars.h"
#include "dmr_pdu_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

// Forward under test
extern void dmr_dheader(dsd_opts* opts, dsd_state* state, uint8_t dheader[], uint8_t dheader_bits[],
                        uint32_t CRCCorrect, uint32_t IrrecoverableErrors);
extern void dmr_block_assembler(dsd_opts* opts, dsd_state* state, uint8_t block_bytes[], uint8_t block_len,
                                uint8_t databurst, uint8_t type);
extern void dmr_reset_blocks(dsd_opts* opts, dsd_state* state);

static unsigned int g_decode_ip_calls;
static uint16_t g_decode_ip_last_len;
static uint8_t g_decode_ip_first_byte;
static uint8_t g_decode_ip_has_header;
static dmr_ip_bound_header g_decode_ip_header;
static unsigned int g_sd_pdu_calls;
static uint16_t g_sd_pdu_last_len;
static uint8_t g_sd_pdu_first_byte;
static uint8_t g_sd_pdu_crc_valid;
static unsigned int g_udp_comp_calls;
static uint16_t g_udp_comp_last_len;
static uint8_t g_udp_comp_first_byte;
static unsigned int g_datacall_calls;
static int g_datacall_last_protocol;
static uint32_t g_datacall_last_src;
static uint32_t g_datacall_last_dst;
static uint8_t g_datacall_last_slot;
static dsd_event_category g_datacall_last_category;
static char g_datacall_last_text[256];
static char g_datacall_last_gps[256];
static unsigned int g_lip_calls;
static unsigned int g_nmea_calls;
static uint32_t g_nmea_last_src;
static int g_nmea_last_type;
/* The addressing the last report decoder was handed (issue #800: the UDT header's source, destination, I/G bit). */
static dsd_gps_address g_nmea_last_addr;
static dsd_gps_address g_lip_last_addr;
/* The I/G bit build_udt_header() writes (1: the destination is a talkgroup). */
static uint8_t g_udt_header_ig;
static unsigned int g_utf8_calls;
static uint16_t g_utf8_last_len;
static uint8_t g_utf8_first_byte;

static int
read_file_to_buffer(const char* path, char* out, size_t out_size) {
    if (path == NULL || out == NULL || out_size == 0U) {
        return -1;
    }
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return -1;
    }
    size_t n = fread(out, 1U, out_size - 1U, f);
    int bad = ferror(f);
    int close_rc = fclose(f);
    if (bad || close_rc != 0) {
        return -1;
    }
    out[n] = '\0';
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
expect_lacks(const char* tag, const char* got, const char* unwanted) {
    if (strstr(got, unwanted) != NULL) {
        DSD_FPRINTF(stderr, "%s: expected output to lack '%s', got '%s'\n", tag, unwanted, got);
        return 1;
    }
    return 0;
}

// Provide local stubs to avoid pulling full core/audio deps during link
void
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

int
dsd_event_emit_data_notice_classified(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                      const dsd_call_observation* observation, dsd_event_category category,
                                      const char* notice) {
    (void)opts;
    (void)state;
    g_datacall_calls++;
    g_datacall_last_protocol = observation->protocol;
    g_datacall_last_src = observation->ota_source_id;
    g_datacall_last_dst = observation->ota_target_id;
    g_datacall_last_slot = slot;
    g_datacall_last_category = category;
    DSD_SNPRINTF(g_datacall_last_text, sizeof(g_datacall_last_text), "%s", notice ? notice : "");
    // The consuming notice takes the staged GPS (a position report the UDT carried stages it).
    DSD_SNPRINTF(g_datacall_last_gps, sizeof(g_datacall_last_gps), "%s", dsd_event_staged_gps(state, slot));
    return 0;
}

int
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    return dsd_event_emit_data_notice_classified(opts, state, slot, observation, DSD_EVENT_CATEGORY_DATA, notice);
}

int
dsd_event_emit_data_notice_with_gps(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                    const dsd_call_observation* observation, const char* notice, const char* gps) {
    (void)dsd_event_emit_data_notice(opts, state, slot, observation, notice);
    DSD_SNPRINTF(g_datacall_last_gps, sizeof(g_datacall_last_gps), "%s", gps ? gps : "");
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
lip_pdu_decoder(const dsd_opts* opts, dsd_state* state, const uint8_t* bits, size_t bit_count,
                const dsd_gps_address* src) {
    (void)bit_count;
    (void)opts;
    (void)bits;
    g_lip_calls++;
    if (src != NULL) {
        g_lip_last_addr = *src;
    }
    DSD_SNPRINTF(state->dmr_embedded_gps[state->currentslot], sizeof(state->dmr_embedded_gps[state->currentslot]), "%s",
                 "LIP: 41.500000, -87.250000");
    // An admitted report is staged for the UDT's own notice.
    dsd_event_stage_gps(state, (uint8_t)state->currentslot, state->dmr_embedded_gps[state->currentslot]);
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_iec_61162_1(const dsd_opts* opts, dsd_state* state, const uint8_t* input, size_t bit_count,
                 const dsd_gps_address* addr, int type) {
    (void)bit_count;
    (void)opts;
    (void)input;
    g_nmea_calls++;
    g_nmea_last_src = addr ? addr->source_id : 0U;
    if (addr != NULL) {
        g_nmea_last_addr = *addr;
    }
    g_nmea_last_type = type;
    DSD_SNPRINTF(state->dmr_embedded_gps[state->currentslot], sizeof(state->dmr_embedded_gps[state->currentslot]), "%s",
                 "GPS: (41.500000, -87.250000)");
    dsd_event_stage_gps(state, (uint8_t)state->currentslot, state->dmr_embedded_gps[state->currentslot]);
}

// FEC RS(12,9) stubs used by dmr_utils.c
void
rs_12_9_calc_syndrome(const rs_12_9_codeword_t* codeword, rs_12_9_poly_t* syndrome) {
    (void)codeword;
    (void)syndrome;
}

uint8_t
rs_12_9_check_syndrome(const rs_12_9_poly_t* syndrome) {
    (void)syndrome;
    return 0;
}

rs_12_9_correct_errors_result_t
rs_12_9_correct_errors(rs_12_9_codeword_t* codeword, const rs_12_9_poly_t* syndrome, uint8_t* errors_found) {
    (void)codeword;
    (void)syndrome;
    if (errors_found) {
        *errors_found = 0;
    }
    return RS_12_9_CORRECT_ERRORS_RESULT_NO_ERRORS_FOUND;
}

// Crypto and PDU helpers (stubs)
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
LFSR128d(dsd_state* state) {
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
rc4_block_output(int drop, int keylen, int meslen, const uint8_t* key, uint8_t* output_blocks) {
    (void)drop;
    (void)keylen;
    (void)meslen;
    (void)key;
    (void)output_blocks;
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

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
aes_ecb_decrypt_blocks(const uint8_t* input, const uint8_t* key, uint8_t* output, dsd_aes_key_size key_size,
                       int nblocks) {
    (void)input;
    (void)key;
    (void)output;
    (void)key_size;
    (void)nblocks;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
des_ofb_keystream_output(unsigned long long int mi, unsigned long long int key_ulli, uint8_t* output, int nblocks) {
    (void)mi;
    (void)key_ulli;
    (void)output;
    (void)nblocks;
}

int
dmr_decode_ip_pdu(dsd_opts* opts, dsd_state* state, uint16_t len, uint8_t* input, const dmr_ip_bound_header* header) {
    (void)opts;
    (void)state;
    g_decode_ip_calls++;
    g_decode_ip_last_len = len;
    g_decode_ip_first_byte = input ? input[0] : 0U;
    g_decode_ip_has_header = (uint8_t)(header != NULL);
    if (header != NULL) {
        g_decode_ip_header = *header;
    }
    return 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sd_pdu_process(dsd_opts* opts, dsd_state* state, uint16_t len, const uint8_t* dmr_pdu, uint8_t packet_crc_valid) {
    (void)opts;
    (void)state;
    g_sd_pdu_calls++;
    g_sd_pdu_last_len = len;
    g_sd_pdu_first_byte = dmr_pdu ? dmr_pdu[0] : 0U;
    g_sd_pdu_crc_valid = packet_crc_valid;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_udp_comp_pdu(dsd_opts* opts, dsd_state* state, uint16_t len, const uint8_t* DMR_PDU) {
    (void)opts;
    (void)state;
    g_udp_comp_calls++;
    g_udp_comp_last_len = len;
    g_udp_comp_first_byte = DMR_PDU ? DMR_PDU[0] : 0U;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_lrrp(dsd_opts* opts, dsd_state* state, uint16_t len, uint32_t source, uint32_t dest, uint8_t* DMR_PDU,
         uint8_t pdu_crc_ok) {
    (void)opts;
    (void)state;
    (void)len;
    (void)source;
    (void)dest;
    (void)DMR_PDU;
    (void)pdu_crc_ok;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_lrrp_checked(const dsd_opts* opts, dsd_state* state, uint16_t len, uint32_t source, uint32_t dest,
                 const uint8_t* DMR_PDU, const dmr_lrrp_checks* checks, dsd_position_fix* admitted_fix) {
    (void)opts;
    (void)state;
    (void)len;
    (void)source;
    (void)dest;
    (void)DMR_PDU;
    (void)checks;
    (void)admitted_fix;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_cspdu_ex(dsd_opts* opts, dsd_state* state, uint8_t* bits, uint8_t* bytes, uint32_t CRCCorrect,
             uint32_t IrrecoverableErrors, const dmr_cspdu_shape* shape) {
    (void)opts;
    (void)state;
    (void)bits;
    (void)bytes;
    (void)CRCCorrect;
    (void)IrrecoverableErrors;
    (void)shape;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
utf8_to_text(dsd_state* state, uint8_t wr, uint16_t len, uint8_t* input) {
    (void)state;
    (void)wr;
    g_utf8_calls++;
    g_utf8_last_len = len;
    g_utf8_first_byte = input ? input[0] : 0U;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_locn(dsd_opts* opts, dsd_state* state, uint16_t len, uint8_t* DMR_PDU) {
    (void)opts;
    (void)len;
    (void)DMR_PDU;
    // As the real decoder leaves the slot text after a report it did not admit (issue #800).
    DSD_SNPRINTF(state->dmr_lrrp_gps[state->currentslot & 1], sizeof state->dmr_lrrp_gps[0], "%s",
                 "NMEA / LOCN; Source: 1 Position suppressed (CRC ERR);");
    return 0;
}

static void
set_bits(uint8_t* bits, int start, uint32_t value, int nbits) {
    for (int i = 0; i < nbits; i++) {
        int bit = (int)((value >> (nbits - 1 - i)) & 1U);
        bits[start + i] = (uint8_t)bit;
    }
}

static void
set_byte_bits(uint8_t* bytes, size_t start, uint32_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        size_t bit_index = start + i;
        size_t byte_index = bit_index / 8U;
        uint8_t mask = (uint8_t)(1U << (7U - (bit_index % 8U)));
        if (((value >> (nbits - 1U - i)) & 1U) != 0U) {
            bytes[byte_index] |= mask;
        } else {
            bytes[byte_index] &= (uint8_t)~mask;
        }
    }
}

static void
pack_bits_to_bytes(const uint8_t* bits, uint8_t* bytes, size_t nbits) {
    DSD_MEMSET(bytes, 0, (nbits + 7U) / 8U);
    for (size_t i = 0; i < nbits; i++) {
        if (bits[i] != 0U) {
            bytes[i / 8U] |= (uint8_t)(1U << (7U - (i % 8U)));
        }
    }
}

static void
append_type2_crc16(uint8_t* block, size_t block_len) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    for (size_t i = 0; i < block_len; i++) {
        for (size_t bit = 0; bit < 8U; bit++) {
            bits[(i * 8U) + bit] = (uint8_t)((block[i] >> (7U - bit)) & 1U);
        }
    }
    uint32_t crc = dsd_crc_ccitt16_bits(bits, (block_len * 8U) - 16U);
    block[block_len - 2U] = (uint8_t)((crc >> 8U) & 0xFFU);
    block[block_len - 1U] = (uint8_t)(crc & 0xFFU);
}

static void
build_udt_header(uint8_t dheader[12], uint8_t bits[196], uint8_t udt_format, uint32_t target, uint32_t source) {
    DSD_MEMSET(dheader, 0, 12);
    DSD_MEMSET(bits, 0, 196);
    set_bits(bits, 0, g_udt_header_ig, 1); // I/G
    set_bits(bits, 4, 0U, 4);              // DPF=0 UDT
    set_bits(bits, 8, 0U, 4);              // SAP=0 UDT
    set_bits(bits, 12, udt_format, 4);
    set_bits(bits, 16, target & 0x00FFFFFFU, 24);
    set_bits(bits, 40, source & 0x00FFFFFFU, 24);
    set_bits(bits, 70, 0U, 2); // encoded UAB 0 -> one appended block
    pack_bits_to_bytes(bits, dheader, 96);
}

static void
build_udt_iso7_block(uint8_t block[12], const char* text) {
    DSD_MEMSET(block, 0, 12);
    for (size_t i = 0; i < 11U && text[i] != '\0'; i++) {
        set_byte_bits(block, i * 7U, (uint8_t)text[i] & 0x7FU, 7U);
    }
    append_type2_crc16(block, 12);
}

static void
build_udt_iso8_block(uint8_t block[12], const char* text) {
    DSD_MEMSET(block, 0, 12);
    for (size_t i = 0; i < 10U && text[i] != '\0'; i++) {
        set_byte_bits(block, i * 8U, (uint8_t)text[i], 8U);
    }
    append_type2_crc16(block, 12);
}

static void
build_udt_bcd_block(uint8_t block[12], const uint8_t* digits, size_t count) {
    DSD_MEMSET(block, 0, 12);
    for (size_t i = 0; i < count && i < 20U; i++) {
        set_byte_bits(block, i * 4U, digits[i] & 0x0FU, 4U);
    }
    append_type2_crc16(block, 12);
}

static void
build_udt_utf16_block(uint8_t block[12], const uint16_t* chars, size_t count) {
    DSD_MEMSET(block, 0, 12);
    for (size_t i = 0; i < count && i < 5U; i++) {
        set_byte_bits(block, i * 16U, chars[i], 16U);
    }
    append_type2_crc16(block, 12);
}

static void
build_udt_mixed_utf16_block(uint8_t block[12], uint32_t address, const uint16_t* chars, size_t count) {
    DSD_MEMSET(block, 0, 12);
    set_byte_bits(block, 8U, address & 0x00FFFFFFU, 24U);
    for (size_t i = 0; i < count && i < 3U; i++) {
        set_byte_bits(block, 32U + (i * 16U), chars[i], 16U);
    }
    append_type2_crc16(block, 12);
}

static void
build_udt_ip4_block(uint8_t block[12], uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    DSD_MEMSET(block, 0, 12);
    set_byte_bits(block, 0U, a, 8U);
    set_byte_bits(block, 8U, b, 8U);
    set_byte_bits(block, 16U, c, 8U);
    set_byte_bits(block, 24U, d, 8U);
    append_type2_crc16(block, 12);
}

static void
build_udt_flag_block(uint8_t block[12], uint8_t encrypted) {
    DSD_MEMSET(block, 0, 12);
    set_byte_bits(block, 0U, encrypted & 1U, 1U);
    append_type2_crc16(block, 12);
}

static void
build_udt_binary_block(uint8_t block[12], const uint8_t* bytes, size_t count) {
    DSD_MEMSET(block, 0, 12);
    size_t copy = count < 10U ? count : 10U;
    if (copy > 0U) {
        DSD_MEMCPY(block, bytes, copy);
    }
    append_type2_crc16(block, 12);
}

static void
build_udt_appended_addressing_block(uint8_t block[12], uint8_t res, uint8_t ok, uint32_t address) {
    DSD_MEMSET(block, 0, 12);
    set_byte_bits(block, 0U, res & 0x7FU, 7U);
    set_byte_bits(block, 7U, ok & 1U, 1U);
    set_byte_bits(block, 8U, address & 0x00FFFFFFU, 24U);
    append_type2_crc16(block, 12);
}

static void
pack_type1_crc_bits(const uint8_t* bytes, size_t count, uint8_t* bits) {
    for (size_t i = 0, j = 0; i < count; i += 2, j += 16) {
        if ((i + 1U) < count) {
            bits[j + 0U] = (bytes[i + 1U] >> 7) & 0x01;
            bits[j + 1U] = (bytes[i + 1U] >> 6) & 0x01;
            bits[j + 2U] = (bytes[i + 1U] >> 5) & 0x01;
            bits[j + 3U] = (bytes[i + 1U] >> 4) & 0x01;
            bits[j + 4U] = (bytes[i + 1U] >> 3) & 0x01;
            bits[j + 5U] = (bytes[i + 1U] >> 2) & 0x01;
            bits[j + 6U] = (bytes[i + 1U] >> 1) & 0x01;
            bits[j + 7U] = (bytes[i + 1U] >> 0) & 0x01;
        }

        bits[j + 8U] = (bytes[i] >> 7) & 0x01;
        bits[j + 9U] = (bytes[i] >> 6) & 0x01;
        bits[j + 10U] = (bytes[i] >> 5) & 0x01;
        bits[j + 11U] = (bytes[i] >> 4) & 0x01;
        bits[j + 12U] = (bytes[i] >> 3) & 0x01;
        bits[j + 13U] = (bytes[i] >> 2) & 0x01;
        bits[j + 14U] = (bytes[i] >> 1) & 0x01;
        bits[j + 15U] = (bytes[i] >> 0) & 0x01;
    }
}

static void
append_type1_crc32(uint8_t* bytes, size_t count) {
    assert(count >= 8U);
    uint8_t bits[8 * 24 * 129];
    DSD_MEMSET(bits, 0, sizeof(bits));
    pack_type1_crc_bits(bytes, count, bits);
    uint32_t crc = ComputeCrc32Bit(bits, (uint32_t)((count * 8U) - 32U));
    bytes[count - 4U] = (uint8_t)((crc >> 24U) & 0xFFU);
    bytes[count - 3U] = (uint8_t)((crc >> 16U) & 0xFFU);
    bytes[count - 2U] = (uint8_t)((crc >> 8U) & 0xFFU);
    bytes[count - 1U] = (uint8_t)(crc & 0xFFU);
}

static void
reset_datacall_spy(void) {
    g_decode_ip_calls = 0;
    g_decode_ip_last_len = 0;
    g_decode_ip_first_byte = 0;
    g_sd_pdu_calls = 0;
    g_sd_pdu_last_len = 0;
    g_sd_pdu_first_byte = 0;
    g_sd_pdu_crc_valid = 0;
    g_udp_comp_calls = 0;
    g_udp_comp_last_len = 0;
    g_udp_comp_first_byte = 0;
    g_datacall_calls = 0;
    g_datacall_last_protocol = DSD_SYNC_NONE;
    g_datacall_last_src = 0;
    g_datacall_last_dst = 0;
    g_datacall_last_slot = 0;
    g_datacall_last_category = DSD_EVENT_CATEGORY_UNKNOWN;
    DSD_MEMSET(g_datacall_last_text, 0, sizeof(g_datacall_last_text));
    DSD_MEMSET(g_datacall_last_gps, 0, sizeof(g_datacall_last_gps));
    g_lip_calls = 0;
    g_nmea_calls = 0;
    g_nmea_last_src = 0;
    g_nmea_last_type = 0;
    DSD_MEMSET(&g_nmea_last_addr, 0, sizeof(g_nmea_last_addr));
    DSD_MEMSET(&g_lip_last_addr, 0, sizeof(g_lip_last_addr));
    g_utf8_calls = 0;
    g_utf8_last_len = 0;
    g_utf8_first_byte = 0;
}

static void
test_reset_blocks_restores_integer_defaults(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.data_block_counter[0] = 42;
    state.data_block_counter[1] = 43;
    state.data_header_blocks[0] = 44;
    state.data_header_blocks[1] = 45;
    state.data_header_format[0] = 2;
    state.data_header_format[1] = 3;
    state.data_header_dd_format[0] = 0x16U;
    state.data_header_dd_format[1] = 0x18U;
    state.data_header_bit_padding[0] = 7U;
    state.data_header_bit_padding[1] = 15U;
    state.data_dbsn_have[0] = 1;
    state.data_dbsn_expected[0] = 9;
    state.data_retry[1] = 1;
    state.data_fragment[0] = 1;
    state.data_header_fsn[1] = 9;

    dmr_reset_blocks(&opts, &state);

    assert(state.data_block_counter[0] == 1);
    assert(state.data_block_counter[1] == 1);
    assert(state.data_header_blocks[0] == 1);
    assert(state.data_header_blocks[1] == 1);
    assert(state.data_header_format[0] == 7);
    assert(state.data_header_format[1] == 7);
    assert(state.data_header_dd_format[0] == 0U);
    assert(state.data_header_dd_format[1] == 0U);
    assert(state.data_header_bit_padding[0] == 0U);
    assert(state.data_header_bit_padding[1] == 0U);
    assert(state.data_dbsn_have[0] == 0);
    assert(state.data_dbsn_expected[0] == 0);
    assert(state.data_retry[1] == 0);
    assert(state.data_fragment[0] == 0);
    assert(state.data_header_fsn[1] == 0);
}

static void
test_udt_iso7_single_block_dispatches_text_event(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t dheader[12];
    uint8_t bits[196];
    uint8_t block[12];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    state.event_history_s = history;
    state.currentslot = 0;
    opts.aggressive_framesync = 1;
    build_udt_header(dheader, bits, 0x03U, 0x000111U, 0x000222U);
    build_udt_iso7_block(block, "HELLO");
    reset_datacall_spy();

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_header_format[0] == 0);
    assert(state.data_header_blocks[0] == 1);
    assert(state.data_header_valid[0] == 1);
    assert(state.data_block_counter[0] == 1);
    state.data_block_crc_valid[0][0] = 1;

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07U, 3U);

    assert(g_datacall_calls == 1U);
    assert(g_datacall_last_src == 0x000222U);
    assert(g_datacall_last_dst == 0x000111U);
    assert(g_datacall_last_slot == 0U);
    assert(strstr(g_datacall_last_text, "ISO7 Text") != NULL);
    assert(strstr(dsd_event_staged_text(&state, 0), "HELLO") != NULL);
    assert(state.data_header_dd_format[0] == 0U);
    assert(state.data_header_bit_padding[0] == 0U);
    assert(state.data_header_valid[0] == 0);
    assert(state.data_header_format[0] == 7);
}

static void
run_udt_single_block_on_slot(uint8_t format, const uint8_t block[12], uint8_t slot, dsd_state* state_out) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t dheader[12];
    uint8_t bits[196];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    state.event_history_s = history;
    state.currentslot = slot & 1U;
    opts.aggressive_framesync = 1;
    build_udt_header(dheader, bits, format, 0x000111U, 0x000222U);
    reset_datacall_spy();

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_header_valid[state.currentslot] == 1);
    assert(state.data_block_counter[state.currentslot] == 1);
    state.data_block_crc_valid[state.currentslot][0] = 1;

    uint8_t mutable_block[12];
    DSD_MEMCPY(mutable_block, block, sizeof(mutable_block));
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, mutable_block, (uint8_t)sizeof(mutable_block), 0x07U, 3U);

    if (state_out != NULL) {
        DSD_MEMCPY(state_out, &state, sizeof(*state_out));
    }
}

static void
run_udt_single_block(uint8_t format, const uint8_t block[12], dsd_state* state_out) {
    run_udt_single_block_on_slot(format, block, 0U, state_out);
}

static void
test_udt_text_and_dispatch_formats(void) {
    uint8_t block[12];
    uint8_t bcd[] = {1, 2, 10, 11, 15, 12};
    uint16_t utf16_chars[] = {'O', 'K', 0x263A};
    uint16_t mixed_chars[] = {'G', 'O'};
    static dsd_state state_copy;

    build_udt_iso8_block(block, "WORLD");
    run_udt_single_block(0x04U, block, &state_copy);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "ISO8 Text") != NULL);
    assert(strstr(dsd_event_staged_text(&state_copy, 0), "WORLD") != NULL);

    build_udt_bcd_block(block, bcd, sizeof(bcd));
    run_udt_single_block(0x02U, block, &state_copy);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "Dialer Digits") != NULL);
    assert(strstr(dsd_event_staged_text(&state_copy, 0), "12*# ") != NULL);

    build_udt_utf16_block(block, utf16_chars, sizeof(utf16_chars) / sizeof(utf16_chars[0]));
    run_udt_single_block(0x07U, block, &state_copy);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "UTF16 Text") != NULL);
    assert(strstr(dsd_event_staged_text(&state_copy, 0), "OK") != NULL);

    build_udt_mixed_utf16_block(block, 0x00ABCDEFU, mixed_chars, sizeof(mixed_chars) / sizeof(mixed_chars[0]));
    run_udt_single_block(0x0AU, block, &state_copy);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "Mixed Add/Text") != NULL);
    assert(strstr(dsd_event_staged_text(&state_copy, 0), "Address: 11259375;GO") != NULL);

    build_udt_ip4_block(block, 192U, 168U, 1U, 55U);
    run_udt_single_block(0x06U, block, &state_copy);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "IP4") != NULL);

    build_udt_flag_block(block, 0U);
    run_udt_single_block(0x05U, block, NULL);
    assert(g_nmea_calls == 1U);
    assert(g_nmea_last_src == 0x000222U);
    assert(g_nmea_last_type == 1);
    assert(strstr(g_datacall_last_text, "NMEA") != NULL);
    assert(strstr(g_datacall_last_gps, "41.500000") != NULL);

    build_udt_flag_block(block, 0U);
    run_udt_single_block(0x0BU, block, NULL);
    assert(g_lip_calls == 1U);
    assert(strstr(g_datacall_last_text, "LIP") != NULL);
    assert(strstr(g_datacall_last_gps, "41.500000") != NULL);
}

/* A position report a UDT carries is addressed by the UDT header that its CRC covers: source, destination and I/G. */
static void
test_udt_reports_carry_header_destination(void) {
    uint8_t block[12];
    for (uint8_t ig = 0U; ig < 2U; ig++) {
        g_udt_header_ig = ig;
        build_udt_flag_block(block, 0U);
        run_udt_single_block(0x05U, block, NULL);
        assert(g_nmea_calls == 1U);
        assert(g_nmea_last_addr.source_id == 0x000222U && g_nmea_last_addr.target_id == 0x000111U
               && g_nmea_last_addr.target_group == ig);
        build_udt_flag_block(block, 0U);
        run_udt_single_block(0x0BU, block, NULL);
        assert(g_lip_calls == 1U);
        assert(g_lip_last_addr.source_id == 0x000222U && g_lip_last_addr.target_id == 0x000111U
               && g_lip_last_addr.target_group == ig);
    }
    g_udt_header_ig = 0U;
}

static void
test_udt_binary_addressing_reserved_and_slot1_paths(void) {
    uint8_t block[12];
    static dsd_state state_copy;
    const uint8_t binary_payload[] = {'B', 'I', 'N', 0x00};

    build_udt_binary_block(block, binary_payload, sizeof(binary_payload));
    run_udt_single_block(0x00U, block, NULL);
    assert(g_datacall_calls == 1U);
    assert(g_utf8_calls == 1U);
    assert(g_utf8_last_len == 10U);
    assert(g_utf8_first_byte == 'B');
    assert(strstr(g_datacall_last_text, "Binary Data") != NULL);

    build_udt_appended_addressing_block(block, 3U, 1U, 0x00C0FFEEU);
    run_udt_single_block(0x01U, block, NULL);
    assert(g_datacall_calls == 1U);
    assert(g_utf8_calls == 0U);
    assert(g_nmea_calls == 0U);
    assert(g_lip_calls == 0U);
    assert(strstr(g_datacall_last_text, "Appended Addressing") != NULL);

    build_udt_flag_block(block, 1U);
    run_udt_single_block(0x05U, block, NULL);
    assert(g_datacall_calls == 1U);
    assert(g_nmea_calls == 0U);
    assert(strstr(g_datacall_last_text, "NMEA") != NULL);

    build_udt_flag_block(block, 0U);
    run_udt_single_block(0x08U, block, NULL);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "MFID Specific") != NULL);

    build_udt_flag_block(block, 0U);
    run_udt_single_block(0x0CU, block, NULL);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "Reserved") != NULL);

    build_udt_iso8_block(block, "SLOT1");
    run_udt_single_block_on_slot(0x04U, block, 1U, &state_copy);
    assert(g_datacall_calls == 1U);
    assert(g_datacall_last_slot == 1U);
    assert(strstr(dsd_event_staged_text(&state_copy, 1), "SLOT1") != NULL);
}

static void
test_crc_valid_type1_pdu_dispatches_in_strict_mode(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.aggressive_framesync = 1;
    opts.dmr_crc_relaxed_default = 0;
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_header_blocks[0] = 1;
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = 4;
    state.data_block_counter[0] = 1;

    uint8_t block[12] = {0x45, 0x00, 0x00, 0x14, 0x12, 0x34, 0x00, 0x00, 0, 0, 0, 0};
    append_type1_crc32(block, sizeof(block));

    state.dmr_lrrp_source[0] = 0x00ABCDU;

    g_decode_ip_calls = 0;
    g_decode_ip_last_len = 0;
    g_decode_ip_first_byte = 0;
    g_decode_ip_has_header = 0;

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);

    assert(g_decode_ip_calls == 1U);
    // One 12-octet block less its CRC32 (TS 102 361-1 9.3.22); counting it as two blocks gave 20.
    assert(g_decode_ip_last_len == 8U);
    assert(g_decode_ip_first_byte == 0x45U);
    // The header the packet was assembled under goes down with it, to corroborate the IPv4 source (D5).
    assert(g_decode_ip_has_header == 1U);
    assert(g_decode_ip_header.source == 0x00ABCDU && g_decode_ip_header.checked == 1U);
}

static void
run_type1_pdu_for_sap(uint8_t sap, const uint8_t block[12]) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));

    opts.aggressive_framesync = 1;
    state.event_history_s = history;
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_header_blocks[0] = 1;
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = sap;
    // An MNIS payload is one an admitted Motorola MNIS header (DPF 15, SAP 1) opened: SAP 1 stands for that here.
    state.data_p_head[0] = (uint8_t)(sap == 1U);
    state.data_block_counter[0] = 1;
    reset_datacall_spy();

    uint8_t mutable_block[12];
    DSD_MEMCPY(mutable_block, block, sizeof(mutable_block));
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, mutable_block, (uint8_t)sizeof(mutable_block), 0x07, 1);
}

static void
test_type1_mnis_classifies_decoded_service(void) {
    static const struct {
        uint8_t mnis_type;
        dsd_event_category category;
    } cases[] = {
        {0x01U, DSD_EVENT_CATEGORY_DATA},
        {0x11U, DSD_EVENT_CATEGORY_DATA},
        {0x33U, DSD_EVENT_CATEGORY_CONTROL},
        {0x88U, DSD_EVENT_CATEGORY_CONTROL},
    };

    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t block[12] = {0};
        block[1] = 0x10U;
        block[4] = cases[i].mnis_type;
        append_type1_crc32(block, sizeof(block));
        run_type1_pdu_for_sap(1U, block);
        assert(g_datacall_calls == 1U);
        assert(g_datacall_last_category == cases[i].category);
    }
}

// Drives a two-block MNIS PDU through the assembler with stderr captured. The first block is
// seeded directly so the second one completes the PDU; aggressive_framesync stays off so the
// captured trailer does not gate the payload path.
static int
run_type1_mnis_pdu_captured(const uint8_t pdu[24], uint8_t poc, const char* cap_tag, char* output, size_t output_sz) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    dsd_test_capture_stderr cap;
    uint8_t block[12];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));

    opts.aggressive_framesync = 0;
    state.event_history_s = history;
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_header_blocks[0] = 2;
    state.data_block_counter[0] = 2;
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = 1;
    // Behind its admitted Motorola MNIS header (DPF 15, SAP 1), as every MNIS payload is decoded.
    state.data_p_head[0] = 1;
    state.data_block_poc[0] = poc;

    DSD_MEMCPY(state.dmr_pdu_sf[0], pdu, 12);
    state.data_byte_ctr[0] = 12;
    DSD_MEMCPY(block, pdu + 12, sizeof(block));

    reset_datacall_spy();

    if (dsd_test_capture_stderr_begin(&cap, cap_tag) != 0) {
        return 1;
    }
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);
    if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, output, output_sz) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    (void)remove(cap.path);
    return 0;
}

// Off-air MNIS ARS device registration (issue #337), device identifier replaced with "1234".
// The ARS record is length prefixed: 00 09 covers F0 20 04 "1234" 00 00, and the bytes after it
// belong to the block trailer. The old fixed 15-byte window ran into that trailer and printed
// the whole thing as a "UTF8 Text" line that looked like a corrupted text message.
static int
test_type1_mnis_ars_registration_prints_device_id(void) {
    static const uint8_t pdu[24] = {0x1F, 0x10, 0x02, 0x01, 0x33, 0x84, 0xD4, 0x00, 0x09, 0xF0, 0x20, 0x04,
                                    0x31, 0x32, 0x33, 0x34, 0x00, 0x00, 0x5E, 0x6C, 0xA7, 0x5C, 0x00, 0x00};
    char output[2048];
    int rc = 0;

    if (run_type1_mnis_pdu_captured(pdu, 0U, "dmr_mnis_ars_reg", output, sizeof(output)) != 0) {
        return 1;
    }

    rc |= expect_contains("ars-device-id", output, "ARS Reg: 1234; Initial;");
    // The decoded identifier has to reach the emitted notice too, not just the live slot pane:
    // the history row is what survives past the next PDU.
    rc |= expect_contains("ars-device-id-notice", g_datacall_last_text, "ARS Reg: 1234; Initial;");
    if (g_utf8_calls != 0U) {
        DSD_FPRINTF(stderr, "ars-device-id: ARS registration still rendered as text (%u utf8 calls, len %u)\n",
                    g_utf8_calls, g_utf8_last_len);
        rc = 1;
    }
    return rc;
}

// An ARS record that does not match a known PDU shape still gets the raw text dump, but bounded
// by the record length instead of the old fixed 15-byte window.
static int
test_type1_mnis_ars_fallback_dump_is_bounded(void) {
    static const uint8_t pdu[24] = {0x1F, 0x10, 0x02, 0x01, 0x33, 0x84, 0xD4, 0x00, 0x05, 0x33, 0x41, 0x42,
                                    0x43, 0x44, 0x00, 0x00, 0x5E, 0x6C, 0xA7, 0x5C, 0x00, 0x00, 0x00, 0x00};
    char output[2048];
    int rc = 0;

    if (run_type1_mnis_pdu_captured(pdu, 0U, "dmr_mnis_ars_fallback", output, sizeof(output)) != 0) {
        return 1;
    }

    if (g_utf8_calls != 1U || g_utf8_last_len != 5U || g_utf8_first_byte != 0x33U) {
        DSD_FPRINTF(stderr,
                    "ars-fallback-bound: expected one 5-byte dump of the record, got %u calls len %u first %02X\n",
                    g_utf8_calls, g_utf8_last_len, g_utf8_first_byte);
        rc = 1;
    }
    return rc;
}

// The other ARS PDU types are label-only or carry the same length-value identifier fields as a
// device registration. Each must print its own label instead of a "UTF8 Text" dump.
static int
run_ars_message_captured(const uint8_t* msg, uint16_t len, const char* cap_tag, char* output, size_t output_sz,
                         char* gps, size_t gps_sz) {
    static dsd_state state;
    dsd_test_capture_stderr cap;

    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    reset_datacall_spy();

    if (dsd_test_capture_stderr_begin(&cap, cap_tag) != 0) {
        return 1;
    }
    dmr_ars_print_message(&state, msg, len);
    if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, output, output_sz) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    (void)remove(cap.path);
    // Hand back the slot string too: appending the summary there is the only persistent effect
    // this function has, and it is what the UI renders and what the IP path emits as the notice.
    DSD_SNPRINTF(gps, gps_sz, "%s", state.dmr_lrrp_gps[0]);
    return 0;
}

// The helper resets the spy on every message, so the "no text dump" check has to be made per
// message; asserting once at the end would only ever cover the last one.
static int
expect_no_text_dump(const char* tag) {
    if (g_utf8_calls != 0U) {
        DSD_FPRINTF(stderr, "%s: known ARS type still fell back to a text dump (%u calls, len %u)\n", tag, g_utf8_calls,
                    g_utf8_last_len);
        return 1;
    }
    return 0;
}

// Asserts one ARS record renders `expect` on stderr, appends the same text to the slot string,
// and does not fall back to the raw text dump.
static int
expect_ars_label(const uint8_t* msg, uint16_t len, const char* tag, const char* expect) {
    char output[512];
    char gps[512];
    int rc = 0;

    if (run_ars_message_captured(msg, len, tag, output, sizeof(output), gps, sizeof(gps)) != 0) {
        return 1;
    }
    rc |= expect_contains(tag, output, expect);
    rc |= expect_contains(tag, gps, expect);
    rc |= expect_no_text_dump(tag);
    return rc;
}

// Like expect_ars_label, but also asserts that neither registration Event word was printed: the
// label is only defined for a device registration whose second header says 01 or 10, and must
// not be guessed at anywhere else.
static int
expect_ars_label_no_event(const uint8_t* msg, uint16_t len, const char* tag, const char* expect) {
    char output[512];
    char gps[512];
    int rc = 0;

    if (run_ars_message_captured(msg, len, tag, output, sizeof(output), gps, sizeof(gps)) != 0) {
        return 1;
    }
    rc |= expect_contains(tag, output, expect);
    rc |= expect_contains(tag, gps, expect);
    rc |= expect_lacks(tag, output, "Initial;");
    rc |= expect_lacks(tag, output, "Refresh;");
    rc |= expect_lacks(tag, gps, "Initial;");
    rc |= expect_lacks(tag, gps, "Refresh;");
    rc |= expect_no_text_dump(tag);
    return rc;
}

static int
test_ars_message_type_labels(void) {
    // Header octets carry Pri|Cntl on every real ARS message; these values are the ones seen in
    // MOTOTRBO captures (dereg 0x31, query 0x74, query/registration ack 0x3F or 0xBF).
    static const uint8_t dereg[] = {0x00, 0x01, 0x31};
    static const uint8_t query[] = {0x00, 0x01, 0x74};
    static const uint8_t user_dereg[] = {0x00, 0x01, 0x76};
    // 0xBF: Ext set, Ack clear, so a successful registration; 0x02 is two 30 minute refresh units.
    static const uint8_t ack_ok[] = {0x00, 0x02, 0xBF, 0x02};
    // 0xFF: Ext set with Ack set, so the same PDU type refusing the registration. Reason 0x00 is
    // "device not authorized"; it must not render like the success above.
    static const uint8_t ack_fail[] = {0x00, 0x02, 0xFF, 0x00};
    // A bare acknowledgement with no extension header: the spec pins the refresh timer to zero.
    static const uint8_t ack_bare[] = {0x00, 0x01, 0x3F};
    // 0x07 is the user registration acknowledgement; 0x01 is "user validation failed".
    static const uint8_t user_ack_fail[] = {0x00, 0x02, 0xC7, 0x01};
    // 0x000B: hdr F5, ext 20, device id 04 "1234", user id 02 "jp", password 00 is 11 octets. The
    // prefix has to match or the record is silently clamped and the fixture stops being well formed.
    static const uint8_t user_reg[] = {0x00, 0x0B, 0xF5, 0x20, 0x04, 0x31, 0x32, 0x33, 0x34, 0x02, 0x6A, 0x70, 0x00};
    // Device registration as a radio sends it: 0xF0 with Event 0x20 (initial), device id only.
    static const uint8_t dev_reg[] = {0x00, 0x09, 0xF0, 0x20, 0x04, 0x31, 0x32, 0x33, 0x34, 0x00, 0x00};
    // The same registration sent when the refresh timer expires: Event 0x40 (refresh).
    static const uint8_t dev_reg_refresh[] = {0x00, 0x09, 0xF0, 0x40, 0x04, 0x31, 0x32, 0x33, 0x34, 0x00, 0x00};
    // The spec's own worked examples for device "11": Figure 2-2 (SU Powers On) and Figure 2-3
    // (ARS Registration Refresh) differ only in the Event bits.
    static const uint8_t spec_power_on[] = {0x00, 0x07, 0xF0, 0x20, 0x02, 0x31, 0x31, 0x00, 0x00};
    static const uint8_t spec_refresh[] = {0x00, 0x07, 0xF0, 0x40, 0x02, 0x31, 0x31, 0x00, 0x00};
    // Ext clear, so no second header: the encoding defaults to UTF-8 and there is no Event.
    static const uint8_t dev_reg_no_ext[] = {0x00, 0x08, 0x70, 0x04, 0x31, 0x32, 0x33, 0x34, 0x00, 0x00};
    // Event values 00 and 11 are not defined (spec 3.4.1 lists only 01 and 10).
    static const uint8_t dev_reg_event_00[] = {0x00, 0x09, 0xF0, 0x00, 0x04, 0x31, 0x32, 0x33, 0x34, 0x00, 0x00};
    static const uint8_t dev_reg_event_11[] = {0x00, 0x09, 0xF0, 0x60, 0x04, 0x31, 0x32, 0x33, 0x34, 0x00, 0x00};
    static const uint8_t empty[] = {0x00, 0x00};
    char output[512];
    char gps[512];
    int rc = 0;

    rc |= expect_ars_label(dereg, (uint16_t)sizeof(dereg), "ars-dereg", "ARS Dereg;");
    rc |= expect_ars_label(query, (uint16_t)sizeof(query), "ars-query", "ARS Query;");
    rc |= expect_ars_label(user_dereg, (uint16_t)sizeof(user_dereg), "ars-user-dereg", "ARS User Dereg;");
    rc |= expect_ars_label(ack_ok, (uint16_t)sizeof(ack_ok), "ars-ack-ok", "ARS Ack: OK; refresh 60 min;");
    rc |= expect_ars_label(ack_fail, (uint16_t)sizeof(ack_fail), "ars-ack-fail",
                           "ARS Ack: FAIL - device not authorized;");
    rc |= expect_ars_label(ack_bare, (uint16_t)sizeof(ack_bare), "ars-ack-bare", "ARS Ack: OK; refresh off;");
    rc |= expect_ars_label(user_ack_fail, (uint16_t)sizeof(user_ack_fail), "ars-user-ack-fail",
                           "ARS User Ack: FAIL - user validation failed;");
    // A first registration and a periodic refresh tell a watcher different things (a radio joining
    // versus housekeeping), so the Event bits of the second header are spelled out (issue #452).
    rc |= expect_ars_label(dev_reg, (uint16_t)sizeof(dev_reg), "ars-dev-reg", "ARS Reg: 1234; Initial;");
    rc |= expect_ars_label(dev_reg_refresh, (uint16_t)sizeof(dev_reg_refresh), "ars-dev-reg-refresh",
                           "ARS Reg: 1234; Refresh;");
    rc |=
        expect_ars_label(spec_power_on, (uint16_t)sizeof(spec_power_on), "ars-spec-power-on", "ARS Reg: 11; Initial;");
    rc |= expect_ars_label(spec_refresh, (uint16_t)sizeof(spec_refresh), "ars-spec-refresh", "ARS Reg: 11; Refresh;");
    rc |= expect_ars_label_no_event(dev_reg_no_ext, (uint16_t)sizeof(dev_reg_no_ext), "ars-dev-reg-no-ext",
                                    "ARS Reg: 1234;");
    rc |= expect_ars_label_no_event(dev_reg_event_00, (uint16_t)sizeof(dev_reg_event_00), "ars-dev-reg-event-00",
                                    "ARS Reg: 1234;");
    rc |= expect_ars_label_no_event(dev_reg_event_11, (uint16_t)sizeof(dev_reg_event_11), "ars-dev-reg-event-11",
                                    "ARS Reg: 1234;");
    // A user registration is about the user that signed in, so the user identifier leads and the
    // device it signed in from follows. Reporting the device under a "User Reg" label loses the
    // only identity the message exists to carry. Its second header carries the same 0x20 as the
    // device registration above, but there the Event bits are "don't care" (spec 3.4.7), so no
    // Initial/Refresh word may be printed.
    rc |=
        expect_ars_label_no_event(user_reg, (uint16_t)sizeof(user_reg), "ars-user-reg", "ARS User Reg: jp; DEV: 1234;");

    if (run_ars_message_captured(empty, (uint16_t)sizeof(empty), "ars_empty", output, sizeof(output), gps, sizeof(gps))
        != 0) {
        return 1;
    }
    if (output[0] != '\0' || gps[0] != '\0' || g_utf8_calls != 0U) {
        DSD_FPRINTF(stderr, "ars-empty: truncated message still printed something: '%s'\n", output);
        rc = 1;
    }
    return rc;
}

// A short PDU used to wrap `byte_count - poc - 4 - 7` in uint16_t to ~65k, clamp to 150, and hand
// the payload handlers a length far past the received bytes. Whatever length the MNIS branch
// settles on, it can never exceed the octets that actually arrived after the +7 payload offset.
static int
test_type1_mnis_short_pdu_length_underflow_guard(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t block[12] = {0x1F, 0x10, 0x02, 0x01, 0x01, 0x84, 0xD4, 0x00, 0x00, 0x00, 0x00, 0x00};
    dsd_test_capture_stderr cap;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));

    opts.aggressive_framesync = 0;
    // A failed packet's report text prints only with -Z (issue #800, fail closed); this test measures it.
    opts.payload = 1;
    state.event_history_s = history;
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_header_blocks[0] = 1;
    state.data_block_counter[0] = 1;
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = 1;
    state.data_block_poc[0] = 4; // 12 received bytes < poc + CRC32 + MNIS header
    // Real MNIS always arrives behind a Motorola proprietary header, so keep data_p_head set: it
    // is the state every MNIS PDU decodes under.
    state.data_p_head[0] = 1;

    reset_datacall_spy();

    if (dsd_test_capture_stderr_begin(&cap, "dmr_mnis_short_pdu") != 0) {
        return 1;
    }
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);
    if (dsd_test_capture_stderr_end(&cap) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    static char printed[8192];
    if (dsd_test_capture_stderr_read(&cap, printed, sizeof(printed)) != 0) {
        return 1;
    }

    // 12 octets arrived and the payload starts at +7, so 5 is the most that can ever be readable. The LOCN report's
    // text prints under its own label (issue #800, D10), one character per octet handed over.
    const size_t max_readable = sizeof(block) - 7U;
    const char* text = strstr(printed, "\n LOCN Text: ");
    const size_t shown = text != NULL ? strcspn(text + strlen("\n LOCN Text: "), "\n\x1b") : 0U;
    if (text == NULL || shown > max_readable) {
        DSD_FPRINTF(stderr, "mnis-short-pdu: payload handler got len %zu, more than the %zu octets received\n", shown,
                    max_readable);
        rc = 1;
    }
    return rc;
}

// The LOCN branch used to subtract the CRC32 bit-reordering walk's `offset` - 12 whenever a
// proprietary header is present, which is every real MNIS PDU - from a length that already
// counted only the payload octets, silently truncating the tail of every location report. The
// dmr_locn() call beside it always passed the same pointer with the unadjusted length.
static int
test_type1_mnis_locn_length_is_not_offset_adjusted(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const uint8_t pdu[24] = {0x1F, 0x10, 0x02, 0x01, 0x01, 0x84, 0xD4, 0x41, 0x42, 0x43, 0x44, 0x45,
                                    0x46, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x5E, 0x6C, 0xA7, 0x5C};
    uint8_t block[12];
    dsd_test_capture_stderr cap;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));

    opts.aggressive_framesync = 0;
    // The report text of a packet whose checks failed prints only with -Z (issue #800, fail closed); this test reads
    // that text to measure the length handed over.
    opts.payload = 1;
    state.event_history_s = history;
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_header_blocks[0] = 2;
    state.data_block_counter[0] = 2;
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = 1;
    state.data_block_poc[0] = 0;
    state.data_p_head[0] = 1;

    DSD_MEMCPY(state.dmr_pdu_sf[0], pdu, 12);
    state.data_byte_ctr[0] = 12;
    DSD_MEMCPY(block, pdu + 12, sizeof(block));

    reset_datacall_spy();

    if (dsd_test_capture_stderr_begin(&cap, "dmr_mnis_locn_len") != 0) {
        return 1;
    }
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);
    if (dsd_test_capture_stderr_end(&cap) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    static char printed[8192];
    if (dsd_test_capture_stderr_read(&cap, printed, sizeof(printed)) != 0) {
        return 1;
    }

    // 24 octets assembled, the payload starts at +7, the CRC32 trailer is 4 and there are no pad
    // octets. The admitted MNIS header's opcode 0x02 selects Motorola's compressed span, which leaves the octet just
    // before the CRC32 out (dmr_block_type1_checked_len()), so 12 octets are readable. The old code handed over 1. The
    // report's text prints under its own label (issue #800, D10), never as a "UTF8 Text" dump.
    const char* text = strstr(printed, "\n LOCN Text: ");
    if (text == NULL || strncmp(text + strlen("\n LOCN Text: "), "ABCDEFGHIJKL", 12U) != 0
        || text[strlen("\n LOCN Text: ") + 12U] == 'M') {
        DSD_FPRINTF(stderr, "mnis-locn-len: expected the 12 octet report text from the +7 payload offset\n");
        rc = 1;
    }
    if (g_utf8_calls != 0U) {
        DSD_FPRINTF(stderr, "mnis-locn-len: the report text went out as %u UTF8 Text dump(s)\n", g_utf8_calls);
        rc = 1;
    }
    // dmr_locn() stages an admitted position itself; the slot text is never staged as the notice's GPS (issue #800).
    if (dsd_event_staged_gps(&state, 0)[0] != '\0') {
        DSD_FPRINTF(stderr, "mnis-locn-len: LOCN text staged as GPS: %s\n", dsd_event_staged_gps(&state, 0));
        rc = 1;
    }
    return rc;
}

// The MNIS notice used to label the two radio IDs backwards - "MNIS TGT:" was fed the source and
// "SRC:" the target - while the observation attached to the same event had them the right way
// round, so the rendered text and the machine readable IDs disagreed about who registered.
static int
test_type1_mnis_notice_labels_match_observation(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const uint8_t pdu[24] = {0x1F, 0x10, 0x02, 0x01, 0x88, 0x84, 0xD4, 0x00, 0x00, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5E, 0x6C, 0xA7, 0x5C};
    uint8_t block[12];
    dsd_test_capture_stderr cap;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));

    opts.aggressive_framesync = 0;
    state.event_history_s = history;
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_header_blocks[0] = 2;
    state.data_block_counter[0] = 2;
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = 1;
    state.data_p_head[0] = 1;
    state.dmr_lrrp_source[0] = 1234567;
    state.dmr_lrrp_target[0] = 7654321;

    DSD_MEMCPY(state.dmr_pdu_sf[0], pdu, 12);
    state.data_byte_ctr[0] = 12;
    DSD_MEMCPY(block, pdu + 12, sizeof(block));

    reset_datacall_spy();

    if (dsd_test_capture_stderr_begin(&cap, "dmr_mnis_labels") != 0) {
        return 1;
    }
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);
    if (dsd_test_capture_stderr_end(&cap) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    (void)remove(cap.path);

    rc |= expect_contains("mnis-labels", g_datacall_last_text, "MNIS TGT: 7654321; SRC: 1234567;");
    if (g_datacall_last_src != 1234567U || g_datacall_last_dst != 7654321U) {
        DSD_FPRINTF(stderr, "mnis-labels: observation carried src %u dst %u\n", (unsigned)g_datacall_last_src,
                    (unsigned)g_datacall_last_dst);
        rc = 1;
    }
    return rc;
}

// Octets 5-6 of the MNIS proprietary header used to print as "???:". The field is the IPv4
// Identification of the compressed UDP/IPv4 datagram (issue #342: a per-host counter shared by
// LRRP and ARS) - the one IP header field DMR compressed-IP transport carries verbatim - so the
// header dump has to name it instead of shrugging.
static int
test_type1_mnis_header_prints_ip_id(void) {
    // LRRP-type MNIS PDU with IP ID 0x8526, a value from the issue #342 capture range.
    static const uint8_t pdu[24] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0x85, 0x26, 0x00, 0x00, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5E, 0x6C, 0xA7, 0x5C};
    char output[2048];
    int rc = 0;

    if (run_type1_mnis_pdu_captured(pdu, 0U, "dmr_mnis_ip_id", output, sizeof(output)) != 0) {
        return 1;
    }

    rc |= expect_contains("mnis-ip-id", output, "IP ID: 8526");
    if (strstr(output, "???") != NULL) {
        DSD_FPRINTF(stderr, "mnis-ip-id: header dump still prints the unknown-field placeholder\n");
        rc = 1;
    }
    return rc;
}

// The IP ID reaches the stderr header dump but dies there: the emitted notice - what the history
// rows and the -J event log keep - carried only the service summary, so per-radio loss analysis
// (issue #342) had to scrape stderr. Every MNIS notice must carry the ID, including LRRP, whose
// decoder overwrites the slot summary string the other services append to - the ID has to be
// attached at emission time, not stored in that string.
static int
test_type1_mnis_notice_carries_ip_id(void) {
    // The ARS registration PDU from issue #337 (IP ID octets 5-6 = 0x84D4) and an LRRP-type PDU
    // with IP ID 0x8526 from the issue #342 capture range.
    static const uint8_t ars_pdu[24] = {0x1F, 0x10, 0x02, 0x01, 0x33, 0x84, 0xD4, 0x00, 0x09, 0xF0, 0x20, 0x04,
                                        0x31, 0x32, 0x33, 0x34, 0x00, 0x00, 0x5E, 0x6C, 0xA7, 0x5C, 0x00, 0x00};
    static const uint8_t lrrp_pdu[24] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0x85, 0x26, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5E, 0x6C, 0xA7, 0x5C};
    char output[2048];
    int rc = 0;

    if (run_type1_mnis_pdu_captured(ars_pdu, 0U, "dmr_mnis_notice_ipid_ars", output, sizeof(output)) != 0) {
        return 1;
    }
    rc |= expect_contains("mnis-notice-ip-id-ars", g_datacall_last_text, "IP ID: 84D4;");

    if (run_type1_mnis_pdu_captured(lrrp_pdu, 0U, "dmr_mnis_notice_ipid_lrrp", output, sizeof(output)) != 0) {
        return 1;
    }
    rc |= expect_contains("mnis-notice-ip-id-lrrp", g_datacall_last_text, "IP ID: 8526;");
    return rc;
}

static void
test_crc_valid_type1_pdu_dispatches_short_data_and_udp_saps(void) {
    uint8_t block[12] = {0x83, 0x10, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0, 0, 0, 0};
    append_type1_crc32(block, sizeof(block));

    run_type1_pdu_for_sap(10U, block);
    assert(g_sd_pdu_calls == 1U);
    // One 12-octet block less its CRC32 (TS 102 361-1 9.3.22); counting it as two blocks gave 20.
    assert(g_sd_pdu_last_len == 8U);
    assert(g_sd_pdu_first_byte == 0x83U);
    assert(g_sd_pdu_crc_valid == 1U);
    assert(g_decode_ip_calls == 0U);
    assert(g_udp_comp_calls == 0U);

    // TS 102 361-1 table 9.31 makes SAP 2 TCP/IP header compression, for which TS 102 361-3
    // defines no compressed header (clause 7.2 is UDP/IPv4 only), so it must not reach the UDP
    // decoder; it gets an explicit "not decoded" notice instead (#450).
    run_type1_pdu_for_sap(2U, block);
    assert(g_udp_comp_calls == 0U);
    assert(g_decode_ip_calls == 0U);
    assert(g_sd_pdu_calls == 0U);
    assert(g_datacall_calls == 1U);
    assert(strstr(g_datacall_last_text, "SAP 2") != NULL);

    run_type1_pdu_for_sap(3U, block);
    assert(g_udp_comp_calls == 1U);
    // One 12-octet block less its CRC32 (TS 102 361-1 9.3.22); counting it as two blocks gave 20.
    assert(g_udp_comp_last_len == 8U);
    assert(g_udp_comp_first_byte == 0x83U);
    assert(g_decode_ip_calls == 0U);
    assert(g_sd_pdu_calls == 0U);
}

static void
test_type1_encrypted_notice_reports_missing_key(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t block[12] = {0x45, 0x00, 0x00, 0x14, 0x12, 0x34, 0x00, 0x00, 0, 0, 0, 0};

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    append_type1_crc32(block, sizeof(block));
    opts.aggressive_framesync = 1;
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_header_blocks[0] = 1;
    state.data_header_format[0] = 2;
    state.data_header_sap[0] = 4;
    state.data_block_counter[0] = 1;
    state.dmr_lrrp_source[0] = 0x1234U;
    state.dmr_lrrp_target[0] = 0x5678U;
    state.dmr_so = 0x100;
    state.payload_algid = 4;
    state.payload_keyid = 0x42;
    reset_datacall_spy();

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);

    assert(g_decode_ip_calls == 0U);
    assert(g_datacall_calls == 1U);
    assert(g_datacall_last_src == 0x1234U);
    assert(g_datacall_last_dst == 0x5678U);
    assert(strstr(g_datacall_last_text, "ENC PDU") != NULL);
    assert(strstr(state.dmr_lrrp_gps[0], "ENC PDU") != NULL);
}

/* An MBC whose aggregate length is out of bounds is rejected, and the rejection ends its assembly: the header no longer
   arms the slot, so no later continuation is taken for it. */
static void
test_type2_rejects_out_of_bounds_aggregate_length(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t block[12] = {0x80, 0x01, 0x02, 0x03};

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.data_header_valid[0] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[0]);
    state.data_block_counter[0] = 9;
    state.data_block_crc_valid[0][0] = 1;

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0, 2);

    assert(state.data_block_counter[0] == 1);
    assert(state.data_block_crc_valid[0][0] == 0);
    assert(state.data_header_valid[0] == 0);
}

static int
test_data_header_prints_fsn_and_final_flag(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];
    char output[2048];
    dsd_test_capture_stderr cap;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    state.currentslot = 0;
    opts.aggressive_framesync = 1;

    if (dsd_test_capture_stderr_begin(&cap, "dmr_header_fsn_final") != 0) {
        return 1;
    }

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 2U, 4); // DPF=2, unconfirmed delivery
    set_bits(bits, 8, 4U, 4); // SAP=4, IP based
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    set_bits(bits, 64, 1U, 1);  // final-fragment flag
    set_bits(bits, 65, 3U, 7);  // blocks to follow
    set_bits(bits, 76, 9U, 4);  // fragment sequence number
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 3U, 4); // DPF=3, confirmed delivery
    set_bits(bits, 8, 4U, 4); // SAP=4, IP based
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    set_bits(bits, 64, 1U, 1);  // final-fragment flag
    set_bits(bits, 65, 4U, 7);  // blocks to follow
    set_bits(bits, 72, 1U, 1);  // send-sequence flag
    set_bits(bits, 73, 5U, 3);  // send-sequence number
    set_bits(bits, 76, 10U, 4); // fragment sequence number
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);

    if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, output, sizeof(output)) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    (void)remove(cap.path);

    rc |= expect_contains("unconfirmed-fsn-final", output, "FINAL 1 (FINAL) - BLOCKS 03 - PAD 00 - FSN 9");
    rc |= expect_contains("confirmed-fsn-final", output, "FINAL 1 (FINAL) - BLOCKS 04 - PAD 00 - S 1 - NS 5 - FSN 10");
    return rc;
}

// ETSI TS 102 361-1 table 9.31: SAP 1001 is "Proprietary Packet data". The header line
// used to label it "EXTD HDR", which names nothing in the table.
static int
test_data_header_labels_proprietary_packet_data_sap(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];
    char output[2048];
    dsd_test_capture_stderr cap;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    state.currentslot = 0;
    opts.aggressive_framesync = 1;

    if (dsd_test_capture_stderr_begin(&cap, "dmr_header_sap9_label") != 0) {
        return 1;
    }

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 2U, 4); // DPF=2, unconfirmed delivery
    set_bits(bits, 8, 9U, 4); // SAP=9, proprietary packet data
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    set_bits(bits, 65, 1U, 7);  // blocks to follow
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);

    if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, output, sizeof(output)) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    (void)remove(cap.path);

    rc |= expect_contains("sap9-label", output, "SAP 09 [Proprietary Packet data]");
    return rc;
}

/* Issue #657: a data transmission is no Kirisun or Hytera Enhanced voice call. Its header clears the slot's vendor
 * late-entry mode, and so does a proprietary extension header that arrives without the standard header (missed),
 * which keeps the data crypto it decodes; the other slot's mode stays. */
// DMR_LE_VENDOR_* in <dsd-neo/protocol/dmr/dmr.h>, which this file's stubs keep it from including.
enum { LE_VENDOR_NONE = 0, LE_VENDOR_KIRISUN_ENC = 1, LE_VENDOR_HYTERA_ENH = 3 };

static int
expect_mode(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
test_data_headers_clear_the_vendor_late_entry_mode(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.aggressive_framesync = 1;
    state.currentslot = 1;
    state.dmr_le_vendor[0] = LE_VENDOR_KIRISUN_ENC;
    state.dmr_le_vendor[1] = LE_VENDOR_HYTERA_ENH;
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 0, 0U, 4);     // proprietary SAP 0
    set_bits(bits, 4, 15U, 4);    // DPF=15, proprietary extension
    set_bits(bits, 8, 0x10U, 8);  // Motorola MFID
    set_bits(bits, 17, 1U, 3);    // ALG 1
    set_bits(bits, 20, 1U, 4);    // encrypted
    set_bits(bits, 24, 0x5AU, 8); // KEY ID
    state.symbol_clock += 288U;   // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    rc |= expect_mode("proprietary header clears the slot's vendor mode", state.dmr_le_vendor[1], LE_VENDOR_NONE);
    rc |= expect_mode("proprietary header keeps the other slot's mode", state.dmr_le_vendor[0], LE_VENDOR_KIRISUN_ENC);
    rc |= expect_mode("proprietary header keeps its data key id", state.payload_keyidR, 0x5A);

    state.currentslot = 0;
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 2U, 4); // DPF=2, unconfirmed delivery
    set_bits(bits, 8, 4U, 4); // SAP=4, IP
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    set_bits(bits, 65, 1U, 7);
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    rc |= expect_mode("data header clears the slot's vendor mode", state.dmr_le_vendor[0], LE_VENDOR_NONE);
    return rc;
}

static int g_scan_activity_calls;
static uint32_t g_scan_activity_target;
static uint32_t g_scan_activity_source;
static int g_scan_activity_is_private;
static int g_scan_activity_encrypted;
static int g_scan_activity_data_call;

static void
capture_scan_dmr_conventional_activity(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source,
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
    hooks.dmr_conventional_activity = capture_scan_dmr_conventional_activity;
    dsd_trunk_scan_hooks_set(&hooks);
}

/*
 * A conventional DMR scan target holds its park on decoded activity. Data traffic counts: the
 * data header is the DMR counterpart of the voice LC that dmr_flco() already reports, and it is
 * the only part of a data burst carrying a call identity.
 */
static int
run_dmr_data_header_scan_activity_case(const char* tag, uint8_t dpf, uint8_t gi, uint32_t source, uint32_t target,
                                       uint32_t crc_correct, int relaxed, int expect_calls, int expect_private) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));
    opts.aggressive_framesync = relaxed ? 0 : 1;
    reset_scan_activity_capture();

    set_bits(bits, 0, gi, 1);
    set_bits(bits, 4, dpf, 4);
    set_bits(bits, 8, 4U, 4); // SAP=4, IP based
    set_bits(bits, 16, target, 24);
    set_bits(bits, 40, source, 24);
    set_bits(bits, 65, 2U, 7); // blocks to follow

    // An earlier transmission's summary on the slot, which a header naming no party must not leave standing.
    DSD_SNPRINTF(state.dmr_lrrp_gps[0], sizeof state.dmr_lrrp_gps[0], "%s", "LRRP SRC: 7; (11.25, 45.0)");
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, crc_correct, /*IrrecoverableErrors=*/0);

    int rc = 0;
    if (g_scan_activity_calls != expect_calls) {
        DSD_FPRINTF(stderr, "%s: scan activity calls got %d want %d\n", tag, g_scan_activity_calls, expect_calls);
        rc = 1;
    }
    if (expect_calls > 0) {
        if (g_scan_activity_target != target || g_scan_activity_source != source) {
            DSD_FPRINTF(stderr, "%s: identity got tgt=%u src=%u want tgt=%u src=%u\n", tag, g_scan_activity_target,
                        g_scan_activity_source, target, source);
            rc = 1;
        }
        if (g_scan_activity_is_private != expect_private || g_scan_activity_encrypted != 0
            || g_scan_activity_data_call != 1) {
            DSD_FPRINTF(stderr, "%s: flags got private=%d enc=%d data=%d want private=%d enc=0 data=1\n", tag,
                        g_scan_activity_is_private, g_scan_activity_encrypted, g_scan_activity_data_call,
                        expect_private);
            rc = 1;
        }
    }

    // A reserved format stores no data identity either, so a proprietary header after it inherits none.
    if (dpf >= 4U && dpf <= 12U
        && (state.dmr_lrrp_source[0] != 0U || state.dmr_lrrp_target[0] != 0U || state.dmr_data_target_is_group[0] != 0U
            || state.dmr_data_checked_group[0] != 0U || state.dmr_lrrp_gps[0][0] != '\0')) {
        DSD_FPRINTF(stderr, "%s: reserved format stored src=%llu tgt=%llu group=%u checked=%u '%s'\n", tag,
                    state.dmr_lrrp_source[0], state.dmr_lrrp_target[0], state.dmr_data_target_is_group[0],
                    state.dmr_data_checked_group[0], state.dmr_lrrp_gps[0]);
        rc = 1;
    }

    dsd_trunk_scan_hooks_set(NULL);
    return rc;
}

static int
test_data_header_reports_conventional_scan_activity(void) {
    int rc = 0;

    /* Unconfirmed group data call. */
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-group", 2U, 1U, 0x000456U, 0x000123U, 1U, 0, 1, 0);
    /* Confirmed individual data call. */
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-private", 3U, 0U, 0x000456U, 0x000123U, 1U, 0, 1, 1);
    /* Unified Data Transport carries identity too. */
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-udt", 0U, 1U, 0x000456U, 0x000123U, 1U, 0, 1, 0);
    /* A response header is an ACK for an earlier PDU, not fresh activity. */
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-response", 1U, 1U, 0x000456U, 0x000123U, 1U, 0, 0, 0);
    /* A proprietary header deliberately keeps the previous transmission's identity. */
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-proprietary", 15U, 1U, 0x000456U, 0x000123U, 1U, 0, 0, 0);
    /* Relaxed CRC still prints the header, but an unverified identity must not park the scan. */
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-relaxed-crc", 2U, 1U, 0x000456U, 0x000123U, 0U, 1, 0, 0);
    /* A reserved format (DPF 4-12) is no format any reader interprets: its checked header names no party. */
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-reserved-4", 4U, 1U, 0x000456U, 0x000123U, 1U, 0, 0, 0);
    rc |= run_dmr_data_header_scan_activity_case("dmr-dheader-reserved-12", 12U, 0U, 0x000456U, 0x000123U, 1U, 0, 0, 0);

    return rc;
}

static void
test_irrecoverable_header_resets_data_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));
    state.currentslot = 1;
    state.data_header_valid[1] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[1]);
    state.data_p_head[1] = 1;
    state.data_conf_data[1] = 1;
    state.data_block_counter[1] = 9;
    state.data_header_blocks[1] = 9;
    state.data_header_format[1] = 2;
    state.data_header_dd_format[1] = 0x16U;
    state.data_header_bit_padding[1] = 23U;
    DSD_SNPRINTF(state.dmr_lrrp_gps[1], sizeof(state.dmr_lrrp_gps[1]), "%s", "stale gps");

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/0, /*IrrecoverableErrors=*/1);

    assert(state.data_header_valid[1] == 0);
    assert(state.data_p_head[1] == 0);
    assert(state.data_conf_data[1] == 0);
    assert(state.data_block_counter[1] == 1);
    assert(state.data_header_blocks[1] == 1);
    assert(state.data_header_format[1] == 7);
    assert(state.data_header_dd_format[1] == 0U);
    assert(state.data_header_bit_padding[1] == 0U);
    assert(strcmp(state.dmr_lrrp_gps[1], "") == 0);
}

static size_t
count_substring(const char* haystack, const char* needle) {
    size_t count = 0;
    size_t needle_len = strlen(needle);
    if (needle_len == 0U) {
        return 0U;
    }
    while ((haystack = strstr(haystack, needle)) != NULL) {
        count++;
        haystack += needle_len;
    }
    return count;
}

static int
check_response_header_event(uint8_t r_class, uint8_t r_type, uint8_t status, const char* outcome) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];
    char output[2048];
    char expected[256];
    dsd_test_capture_stderr cap;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));
    reset_datacall_spy();
    state.currentslot = 1;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts.aggressive_framesync = 1;
    set_bits(bits, 4, 1U, 4); // DPF=1, response packet
    set_bits(bits, 8, 4U, 4); // SAP=4, IP based
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    set_bits(bits, 72, r_class, 2);
    set_bits(bits, 74, r_type, 3);
    set_bits(bits, 77, status, 3);
    DSD_SNPRINTF(state.dmr_lrrp_gps[1], sizeof(state.dmr_lrrp_gps[1]), "%s", "stale gps");
    DSD_SNPRINTF(expected, sizeof(expected), "DATA RESP SAP: 04 [IP Based]; TGT: 291; SRC: 1110; %s; STATUS: %u",
                 outcome, (unsigned)status);

    if (dsd_test_capture_stderr_begin(&cap, "dmr_header_response_event") != 0) {
        return 1;
    }
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, output, sizeof(output)) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    (void)remove(cap.path);

    assert(state.data_header_format[1] == 1);
    // Blocks To Follow is 0 here, so nothing is coming and the assembler stays disarmed.
    assert(state.data_header_valid[1] == 0);
    assert(state.data_header_sap[1] == 4);
    assert(strcmp(state.dmr_lrrp_gps[1], "") == 0);
    assert(g_datacall_calls == 1U);
    assert(g_datacall_last_protocol == DSD_SYNC_DMR_BS_DATA_POS);
    assert(g_datacall_last_slot == 1U);
    assert(g_datacall_last_src == 0x000456U);
    assert(g_datacall_last_dst == 0x000123U);
    assert(g_datacall_last_category == DSD_EVENT_CATEGORY_CONTROL);
    assert(strcmp(g_datacall_last_text, expected) == 0);
    assert(count_substring(output, expected) == 1U);
    return 0;
}

static int
test_response_headers_emit_control_events(void) {
    static const struct {
        uint8_t r_class;
        uint8_t r_type;
        uint8_t status;
        const char* outcome;
    } cases[] = {
        {0U, 1U, 0U, "ACK - Success"},         {1U, 0U, 1U, "NACK - Illegal Format"},
        {1U, 1U, 2U, "NACK - Packet CRC ERR"}, {1U, 2U, 3U, "NACK - Memory Full"},
        {1U, 3U, 4U, "NACK - FSN Out of Seq"}, {1U, 4U, 5U, "NACK - Undeliverable"},
        {1U, 5U, 6U, "NACK - PKT Out of Seq"}, {1U, 6U, 7U, "NACK - Invalid User"},
        {2U, 0U, 3U, "SACK - Retry"},          {3U, 7U, 6U, "UNKNOWN - Class 3 Type 7"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc |= check_response_header_event(cases[i].r_class, cases[i].r_type, cases[i].status, cases[i].outcome);
    }
    return rc;
}

static void
set_response_header_bits(uint8_t bits[196]) {
    DSD_MEMSET(bits, 0, 196U);
    set_bits(bits, 4, 1U, 4); // DPF=1, response packet
    set_bits(bits, 8, 4U, 4); // SAP=4, IP based
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    set_bits(bits, 72, 0U, 2); // ACK class
    set_bits(bits, 74, 1U, 3); // ACK success
    set_bits(bits, 77, 5U, 3);
}

static void
test_response_header_event_acceptance_gates(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    set_response_header_bits(bits);
    state.currentslot = 0;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts.aggressive_framesync = 1;

    reset_datacall_spy();
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/0, /*IrrecoverableErrors=*/0);
    assert(g_datacall_calls == 0U);

    reset_datacall_spy();
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/1);
    assert(g_datacall_calls == 0U);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts.aggressive_framesync = 0;
    reset_datacall_spy();
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/0, /*IrrecoverableErrors=*/0);
    assert(g_datacall_calls == 1U);
    assert(g_datacall_last_category == DSD_EVENT_CATEGORY_CONTROL);
    assert(strcmp(state.dmr_lrrp_gps[0], "") == 0);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts.aggressive_framesync = 1;
    opts.dmr_crc_relaxed_default = 1;
    reset_datacall_spy();
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/0, /*IrrecoverableErrors=*/0);
    assert(g_datacall_calls == 1U);
    assert(g_datacall_last_category == DSD_EVENT_CATEGORY_CONTROL);
    assert(strcmp(state.dmr_lrrp_gps[0], "") == 0);
}

static void
set_sack_response_header_bits(uint8_t bits[196], uint8_t sap, uint8_t blocks_to_follow) {
    DSD_MEMSET(bits, 0, 196U);
    set_bits(bits, 4, 1U, 4); // DPF=1, response packet
    set_bits(bits, 8, sap, 4);
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    set_bits(bits, 65, blocks_to_follow, 7);
    set_bits(bits, 72, 2U, 2); // SACK class
    set_bits(bits, 74, 0U, 3);
    set_bits(bits, 77, 3U, 3);
}

// A response packet (dpf 1) is followed by C_RDATA retry flags (TS 102 361-1 clause 8.2.2.3,
// table 9.14), not by a payload of the header's SAP. The assembler dispatched those blocks by
// SAP anyway, so a SACK under SAP 3 was read as a compressed UDP/IPv4 header (#450).
static int
run_sack_response_with_data_block(uint8_t sap, const uint8_t flags[8], const char* cap_tag, char* output,
                                  size_t output_sz, dsd_state* state_out) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    dsd_test_capture_stderr cap;
    uint8_t dheader[12];
    uint8_t bits[196];
    uint8_t block[12];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(block, 0, sizeof(block));
    opts.aggressive_framesync = 1;
    state.event_history_s = history;
    state.currentslot = 0;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    set_sack_response_header_bits(bits, sap, 1U);
    reset_datacall_spy();
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    if (state.data_header_format[0] != 1U || state.data_header_sap[0] != sap || state.data_header_blocks[0] != 1U
        || state.data_header_valid[0] != 1U) {
        DSD_FPRINTF(stderr, "%s: header state fmt %u sap %u blocks %u valid %u\n", cap_tag,
                    (unsigned)state.data_header_format[0], (unsigned)state.data_header_sap[0],
                    (unsigned)state.data_header_blocks[0], (unsigned)state.data_header_valid[0]);
        return 1;
    }
    reset_datacall_spy();
    DSD_MEMCPY(block, flags, 8U);
    append_type1_crc32(block, sizeof(block));
    if (dsd_test_capture_stderr_begin(&cap, cap_tag) != 0) {
        return 1;
    }
    // C_RDATA is rate 1/2 coded data (TS 102 361-3 5.4.1.3, table 5.6): a block of any other data type (or a
    // placeholder 0) is not the response's and ends it.
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);
    if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, output, output_sz) != 0) {
        (void)remove(cap.path);
        return 1;
    }
    (void)remove(cap.path);
    if (state_out != NULL) {
        DSD_MEMCPY(state_out, &state, sizeof(*state_out));
    }
    return 0;
}

static int
test_response_packet_data_is_not_dispatched_by_sap(void) {
    // Figure 8.17: octet n carries flags 8n+7 .. 8n, MSB first. A cleared flag asks for a retry.
    static const uint8_t flags[8] = {0xFBU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU};
    static const uint8_t saps[] = {3U, 4U, 10U};
    static dsd_state state_copy;
    char output[2048];
    int rc = 0;
    for (size_t i = 0; i < sizeof(saps) / sizeof(saps[0]); i++) {
        char tag[48];
        DSD_SNPRINTF(tag, sizeof(tag), "dmr_sack_rdata_sap%u", (unsigned)saps[i]);
        if (run_sack_response_with_data_block(saps[i], flags, tag, output, sizeof(output), &state_copy) != 0) {
            return 1;
        }
        if (g_udp_comp_calls != 0U || g_decode_ip_calls != 0U || g_sd_pdu_calls != 0U) {
            DSD_FPRINTF(stderr, "%s: C_RDATA reached a SAP decoder (udp %u ip %u sd %u)\n", tag, g_udp_comp_calls,
                        g_decode_ip_calls, g_sd_pdu_calls);
            rc = 1;
        }
        rc |= expect_contains(tag, output, "Retry DBSN: 2;");
        if (g_datacall_calls != 1U || g_datacall_last_category != DSD_EVENT_CATEGORY_CONTROL) {
            DSD_FPRINTF(stderr, "%s: expected one control notice, got %u (category %d)\n", tag, g_datacall_calls,
                        (int)g_datacall_last_category);
            rc = 1;
        }
        rc |= expect_contains(tag, g_datacall_last_text, "Retry DBSN: 2;");
        if (g_datacall_last_src != 0x000456U || g_datacall_last_dst != 0x000123U) {
            DSD_FPRINTF(stderr, "%s: notice attributed to src %u dst %u\n", tag, g_datacall_last_src,
                        g_datacall_last_dst);
            rc = 1;
        }
    }
    return rc;
}

// Every flag set means nothing is to be retried, and the notice says so rather than listing
// nothing.
static int
test_response_packet_data_all_received(void) {
    static const uint8_t flags[8] = {0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU};
    char output[2048];
    if (run_sack_response_with_data_block(3U, flags, "dmr_sack_rdata_none", output, sizeof(output), NULL) != 0) {
        return 1;
    }
    int rc = expect_contains("sack-none", output, "No Retry Requested;");
    rc |= expect_lacks("sack-none", output, "Retry DBSN");
    return rc;
}

// The response header's Blocks To Follow field (table 9.13) sizes the C_RDATA that follows; it
// used to be ignored, so a two-block SACK completed after its first block.
static void
test_response_header_blocks_to_follow_sets_block_count(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    opts.aggressive_framesync = 1;
    state.currentslot = 0;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    set_sack_response_header_bits(bits, 3U, 2U);
    reset_datacall_spy();
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_header_blocks[0] == 2U);
    assert(state.data_header_valid[0] == 1U);
    // An ACK carries no data blocks, so the header must not leave the assembler waiting for one:
    // a stray continuation block would otherwise be read as retry flags.
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    set_response_header_bits(bits);
    reset_datacall_spy();
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(g_datacall_calls == 1U);
    assert(state.data_header_valid[0] == 0U);
}

static void
test_short_data_defined_sets_blocks_and_confirmed_flag(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));
    state.currentslot = 0;
    opts.aggressive_framesync = 1;
    set_bits(bits, 1, 1U, 1);  // response requested
    set_bits(bits, 2, 1U, 2);  // S_AB high bits
    set_bits(bits, 4, 13U, 4); // DPF=13, short data defined
    set_bits(bits, 8, 10U, 4); // SAP=short data
    set_bits(bits, 12, 1U, 4); // S_AB low bits: total blocks 17
    set_bits(bits, 16, 0x010203U, 24);
    set_bits(bits, 40, 0x040506U, 24);
    set_bits(bits, 64, 18U, 6); // DD format UTF-8
    set_bits(bits, 72, 7U, 8);  // pad bits

    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);

    assert(state.data_header_format[0] == 13);
    assert(state.data_header_sap[0] == 10);
    assert(state.data_header_blocks[0] == 17);
    assert(state.data_header_dd_format[0] == 0x12U);
    assert(state.data_header_bit_padding[0] == 7U);
    assert(state.data_block_poc[0] == 0U);
    assert(state.data_conf_data[0] == 1);
    assert(strstr(state.dmr_lrrp_gps[0], "Short DT") != NULL);
    assert(strstr(state.dmr_lrrp_gps[0], "- RSP REQ") != NULL);
}

static void
test_short_data_raw_padding_and_packet_poc_isolation(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));
    state.currentslot = 0;
    opts.aggressive_framesync = 1;

    set_bits(bits, 4, 14U, 4); // DPF=14, raw short data
    set_bits(bits, 8, 10U, 4);
    set_bits(bits, 12, 3U, 4); // appended blocks, not POC
    set_bits(bits, 72, 11U, 8);
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_header_blocks[0] == 3U);
    assert(state.data_header_bit_padding[0] == 11U);
    assert(state.data_header_dd_format[0] == 0U);
    assert(state.data_block_poc[0] == 0U);

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 2U, 4);  // DPF=2 packet data
    set_bits(bits, 12, 9U, 4); // POC
    set_bits(bits, 65, 1U, 7);
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_block_poc[0] == 9U);
    assert(state.data_header_dd_format[0] == 0U);
    assert(state.data_header_bit_padding[0] == 0U);

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 3U, 4);   // DPF=3 packet data
    set_bits(bits, 8, 4U, 4);   // SAP=4, IP based: it may take a proprietary header (TS 102 361-3 5.4.1)
    set_bits(bits, 12, 6U, 4);  // POC
    set_bits(bits, 65, 2U, 7);  // BF 2: the proprietary header and one block
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_block_poc[0] == 6U);

    // The proprietary header is admitted and keeps the packet's POC.
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 15U, 4); // DPF=15 proprietary extension
    set_bits(bits, 8, 0x77U, 8);
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_header_valid[0] == 1U);
    assert(state.data_block_poc[0] == 6U);

    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 14U, 4); // A new non-proprietary header must not inherit packet POC.
    set_bits(bits, 12, 1U, 4);
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_block_poc[0] == 0U);
}

static void
test_motorola_encryption_header_updates_payload_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));
    state.currentslot = 0;
    state.data_ks_start[0] = 3;
    set_bits(bits, 0, 2U, 4);            // p_sap != 1
    set_bits(bits, 4, 15U, 4);           // DPF=15, proprietary
    set_bits(bits, 8, 0x10U, 8);         // Motorola MFID
    set_bits(bits, 17, 4U, 3);           // AES128
    set_bits(bits, 20, 1U, 4);           // encrypted
    set_bits(bits, 24, 0x42U, 8);        // key id
    set_bits(bits, 48, 0x11223344U, 32); // MI(32)
    state.symbol_clock += 288U;          // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.dmr_so == 0x100);
    assert(state.payload_algid == 4);
    assert(state.payload_keyid == 0x42);
    assert((uint32_t)state.payload_mi == 0x11223344U);
    assert(state.data_ks_start[0] == 0);

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(bits, 0, sizeof(bits));
    state.currentslot = 1;
    state.data_ks_start[1] = 3;
    set_bits(bits, 0, 2U, 4);
    set_bits(bits, 4, 15U, 4);
    set_bits(bits, 8, 0x10U, 8);
    set_bits(bits, 17, 5U, 3); // AES256
    set_bits(bits, 20, 1U, 4);
    set_bits(bits, 24, 0x24U, 8);
    set_bits(bits, 48, 0x55667788U, 32);
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.dmr_soR == 0x100);
    assert(state.payload_algidR == 5);
    assert(state.payload_keyidR == 0x24);
    assert((uint32_t)state.payload_miR == 0x55667788U);
    assert(state.data_ks_start[1] == 0);
}

// Feeds `blocks` data blocks of `width` octets (the CRC32 in the last four) to an armed type-1 assembler and
// returns the length the SAP decoder was handed. CRC verdicts are not enforced (aggressive_framesync 0).
static uint16_t
run_type1_length_case(uint8_t sap, uint8_t width, uint8_t blocks, uint8_t poc, uint8_t slot) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    state.event_history_s = history;
    state.currentslot = slot;
    state.data_header_valid[slot] = 1;
    // The reception the header was heard on, which its blocks must share (issue #800).
    dsd_position_origin_capture(NULL, &state, &state.dmr_data_origin[slot]);
    state.data_header_blocks[slot] = blocks;
    state.data_header_format[slot] = 2;
    state.data_header_sap[slot] = sap;
    state.data_block_counter[slot] = 1;
    state.data_block_poc[slot] = poc;
    reset_datacall_spy();
    g_udp_comp_last_len = 0xFFFFU;
    g_decode_ip_last_len = 0xFFFFU;
    g_sd_pdu_last_len = 0xFFFFU;
    for (uint8_t b = 0; b < blocks; b++) {
        uint8_t block[24];
        DSD_MEMSET(block, 0x5A, sizeof(block));
        block[0] = (uint8_t)(0x40U + b);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        // The data type of a block this wide (a confirmed block loses its DBSN/CRC9 octets): rate 1/2, 3/4 or 1.
        const uint8_t databurst = (width <= 12U) ? 0x07U : (width <= 18U) ? 0x08U : 0x0AU;
        dmr_block_assembler(&opts, &state, block, width, databurst, 1);
    }
    if (sap == 3U) {
        return g_udp_comp_last_len;
    }
    return (sap == 4U) ? g_decode_ip_last_len : g_sd_pdu_last_len;
}

// TS 102 361-1 9.3.22: the user data is the octets the blocks carried less the CRC32 and the pad
// octets. A single block used to be counted twice, and a malformed width wrapped the length.
static int
test_type1_length_is_received_octets_less_crc_and_pad(void) {
    int rc = 0;
    static const uint8_t widths[] = {12U, 18U, 24U, 10U, 16U, 22U};
    for (size_t i = 0; i < sizeof(widths); i++) {
        for (uint8_t slot = 0; slot < 2; slot++) {
            const uint8_t w = widths[i];
            if (run_type1_length_case(3U, w, 1U, 0U, slot) != (uint16_t)(w - 4U)
                || run_type1_length_case(4U, w, 1U, 0U, slot) != (uint16_t)(w - 4U)
                || run_type1_length_case(10U, w, 1U, 0U, slot) != (uint16_t)(w - 4U)
                || run_type1_length_case(3U, w, 3U, 0U, slot) != (uint16_t)(3U * w - 4U)) {
                DSD_FPRINTF(stderr, "type1 length: width %u slot %u wrong\n", (unsigned)w, (unsigned)slot);
                rc |= 1;
            }
        }
    }
    // The reporter's PDU: nine octets in one rate-3/4 unconfirmed block, 18 - 4 - 5 pad octets.
    rc |= (run_type1_length_case(3U, 18U, 1U, 5U, 0U) != 9U);
    rc |= (run_type1_length_case(4U, 24U, 2U, 7U, 1U) != (uint16_t)(48U - 4U - 7U));
    // A pad count larger than the data leaves no user data (issue #800, fail closed): never wrapped, never ignored.
    rc |= (run_type1_length_case(3U, 12U, 1U, 20U, 0U) != 0U);
    rc |= (run_type1_length_case(3U, 12U, 1U, 9U, 0U) != 0U);
    rc |= (run_type1_length_case(3U, 12U, 1U, 8U, 0U) != 0U);
    rc |= (run_type1_length_case(3U, 12U, 1U, 7U, 0U) != 1U);
    // Widths too narrow to hold a CRC32 carry no data.
    rc |= (run_type1_length_case(3U, 2U, 1U, 0U, 0U) != 0U);
    rc |= (run_type1_length_case(3U, 3U, 1U, 0U, 0U) != 0U);
    if (rc) {
        DSD_FPRINTF(stderr, "type1 length cases failed\n");
    }
    return rc;
}

static void
build_data_header_bits(uint8_t bits[196], uint8_t dpf, uint8_t sap, uint8_t bf_or_ab, uint8_t poc) {
    DSD_MEMSET(bits, 0, 196);
    set_bits(bits, 4, dpf, 4);
    set_bits(bits, 8, sap, 4);
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);
    if (dpf == 13U || dpf == 14U) {
        set_bits(bits, 2, (uint32_t)(bf_or_ab >> 4), 2); // appended blocks MSBs
        set_bits(bits, 12, (uint32_t)(bf_or_ab & 0xFU), 4);
    } else {
        set_bits(bits, 3, (uint32_t)(poc >> 4), 1);
        set_bits(bits, 12, (uint32_t)(poc & 0xFU), 4);
        set_bits(bits, 65, bf_or_ab, 7);
    }
}

// A standard header starts a new packet. Confirmed mode, an MNIS P_HEAD's flag and the assembler's
// arming belonged to the packet before it, which may have been cut off.
static int
test_fresh_header_drops_interrupted_packet_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t dheader[12];
    uint8_t bits[196];
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    opts.aggressive_framesync = 1;

    for (uint8_t slot = 0; slot < 2; slot++) {
        // Confirmed packet cut off, then an unconfirmed one: its blocks must not lose two octets each
        // to a DBSN/CRC9 that is not there.
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = slot;
        build_data_header_bits(bits, 3U, 3U, 3U, 0U);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        dmr_dheader(&opts, &state, dheader, bits, 1, 0);
        rc |= (state.data_conf_data[slot] != 1U);
        build_data_header_bits(bits, 2U, 3U, 1U, 0U);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        dmr_dheader(&opts, &state, dheader, bits, 1, 0);
        if (state.data_conf_data[slot] != 0U || state.data_header_valid[slot] != 1U) {
            DSD_FPRINTF(stderr, "slot %u: unconfirmed header after a cut-off confirmed one kept confirmed mode\n",
                        (unsigned)slot);
            rc |= 1;
        }

        // MNIS packet (standard header + Motorola P_HEAD with SAP 1) cut off, then an ordinary confirmed
        // packet: its CRC9 verdicts must be counted from block 1. The standard header's SAP 9 (proprietary packet
        // data) announces the P_HEAD (TS 102 361-1 8.2.1.4), as on the captured MNIS packets.
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = slot;
        build_data_header_bits(bits, 2U, 9U, 3U, 0U);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        dmr_dheader(&opts, &state, dheader, bits, 1, 0);
        DSD_MEMSET(bits, 0, sizeof(bits));
        set_bits(bits, 0, 1U, 4);
        set_bits(bits, 4, 15U, 4);
        set_bits(bits, 8, 0x10U, 8);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        dmr_dheader(&opts, &state, dheader, bits, 1, 0);
        rc |= (state.data_p_head[slot] != 1U);
        build_data_header_bits(bits, 3U, 4U, 1U, 0U);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        dmr_dheader(&opts, &state, dheader, bits, 1, 0);
        if (state.data_p_head[slot] != 0U || state.data_conf_data[slot] != 1U) {
            DSD_FPRINTF(stderr, "slot %u: confirmed header after a cut-off MNIS packet kept its P_HEAD flag\n",
                        (unsigned)slot);
            rc |= 1;
        }

        // A proprietary header continues the standard one: it keeps confirmed mode and the arming.
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = slot;
        build_data_header_bits(bits, 3U, 4U, 3U, 0U);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        dmr_dheader(&opts, &state, dheader, bits, 1, 0);
        DSD_MEMSET(bits, 0, sizeof(bits));
        set_bits(bits, 0, 4U, 4);
        set_bits(bits, 4, 15U, 4);
        set_bits(bits, 8, 0x10U, 8);
        state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
        dmr_dheader(&opts, &state, dheader, bits, 1, 0);
        if (state.data_conf_data[slot] != 1U || state.data_header_valid[slot] != 1U) {
            DSD_FPRINTF(stderr, "slot %u: proprietary header dropped the standard header's state\n", (unsigned)slot);
            rc |= 1;
        }
    }
    return rc;
}

// Only formats with blocks after the header arm the assembler (TS 102 361-1 table 9.30; table 9.17A:
// an SP_HEAD's Appended Blocks "shall be set to 0"). A header that does not arm it disarms it, so a
// stray continuation cannot finish the packet a header interrupted.
static int
test_header_only_formats_disarm_the_assembler(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    uint8_t dheader[12];
    uint8_t bits[196];
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(dheader, 0, sizeof(dheader));

    static const struct {
        const char* tag;
        uint8_t dpf;
        uint8_t blocks;
    } cases[] = {
        {"reserved dpf 4", 4U, 2U},
        {"reserved dpf 12", 12U, 2U},
        {"sp_head", 14U, 0U},
        {"dd_head without blocks", 13U, 0U},
        {"response without blocks", 1U, 0U},
        {"unconfirmed without blocks", 2U, 0U},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (uint8_t slot = 0; slot < 2; slot++) {
            DSD_MEMSET(&state, 0, sizeof(state));
            DSD_MEMSET(history, 0, sizeof(history));
            state.event_history_s = history;
            state.currentslot = slot;
            build_data_header_bits(bits, 2U, 3U, 3U, 0U);
            state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
            dmr_dheader(&opts, &state, dheader, bits, 1, 0);
            build_data_header_bits(bits, cases[i].dpf, 3U, cases[i].blocks, 0U);
            if (cases[i].dpf == 1U) {
                set_response_header_bits(bits);
            }
            state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
            dmr_dheader(&opts, &state, dheader, bits, 1, 0);
            if (state.data_header_valid[slot] != 0U) {
                DSD_FPRINTF(stderr, "%s slot %u: header left the assembler armed\n", cases[i].tag, (unsigned)slot);
                rc |= 1;
            }
            reset_datacall_spy();
            uint8_t block[12];
            DSD_MEMSET(block, 0x00, sizeof(block));
            append_type1_crc32(block, sizeof(block));
            state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
            dmr_block_assembler(&opts, &state, block, (uint8_t)sizeof(block), 0x07, 1);
            if (g_udp_comp_calls != 0U || g_decode_ip_calls != 0U || g_sd_pdu_calls != 0U) {
                DSD_FPRINTF(stderr, "%s slot %u: stray block was dispatched\n", cases[i].tag, (unsigned)slot);
                rc |= 1;
            }
        }
    }

    // Formats with blocks still arm: R_HEAD and DD_HEAD with appended blocks, confirmed short data.
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    build_data_header_bits(bits, 14U, 10U, 2U, 0U);
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, 1, 0);
    rc |= (state.data_header_valid[0] != 1U || state.data_header_blocks[0] != 2U);
    build_data_header_bits(bits, 13U, 10U, 1U, 0U);
    set_bits(bits, 1, 1U, 1);   // A: confirmed
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, 1, 0);
    rc |= (state.data_header_valid[0] != 1U || state.data_conf_data[0] != 1U);
    return rc;
}

/* TS 102 361-3 table 6.5: confirmed short data (A = 1) confirms the whole message with SARQ 0, block by block with SARQ
   1; the header line says which. */
static int
test_short_data_confirmed_names_its_sarq(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    uint8_t dheader[12];
    uint8_t bits[196];
    char output[2048];
    int rc = (opts == NULL || state == NULL) ? 1 : 0;
    for (uint8_t sarq = 0; sarq < 2U && rc == 0; sarq++) {
        dsd_test_capture_stderr cap;
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        DSD_MEMSET(dheader, 0, sizeof(dheader));
        opts->aggressive_framesync = 1;
        build_data_header_bits(bits, 14U, 10U, 2U, 0U);
        set_bits(bits, 1, 1U, 1);    // A: confirmed
        set_bits(bits, 70, sarq, 1); // SARQ
        if (dsd_test_capture_stderr_begin(&cap, "dmr_sd_sarq") != 0) {
            rc = 1;
            break;
        }
        dmr_dheader(opts, state, dheader, bits, 1, 0);
        if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, output, sizeof(output)) != 0) {
            (void)remove(cap.path);
            rc = 1;
            break;
        }
        (void)remove(cap.path);
        rc |= expect_contains("sd-sarq", output,
                              sarq ? "Confirmed Data (SARQ, block by block)" : "Confirmed Data (whole message)");
    }
    free(state);
    free(opts);
    return rc;
}

int
main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    test_reset_blocks_restores_integer_defaults();
    test_udt_iso7_single_block_dispatches_text_event();
    test_udt_text_and_dispatch_formats();
    test_udt_reports_carry_header_destination();
    test_udt_binary_addressing_reserved_and_slot1_paths();
    test_crc_valid_type1_pdu_dispatches_in_strict_mode();
    test_crc_valid_type1_pdu_dispatches_short_data_and_udp_saps();
    test_type1_mnis_classifies_decoded_service();
    test_type1_encrypted_notice_reports_missing_key();
    test_type2_rejects_out_of_bounds_aggregate_length();
    int rc = test_data_header_prints_fsn_and_final_flag();
    rc |= test_data_header_labels_proprietary_packet_data_sap();
    rc |= test_data_headers_clear_the_vendor_late_entry_mode();
    rc |= test_data_header_reports_conventional_scan_activity();
    rc |= test_type1_mnis_ars_registration_prints_device_id();
    rc |= test_type1_mnis_ars_fallback_dump_is_bounded();
    rc |= test_ars_message_type_labels();
    rc |= test_type1_mnis_short_pdu_length_underflow_guard();
    rc |= test_type1_mnis_locn_length_is_not_offset_adjusted();
    rc |= test_type1_mnis_notice_labels_match_observation();
    rc |= test_type1_mnis_header_prints_ip_id();
    rc |= test_type1_mnis_notice_carries_ip_id();
    test_irrecoverable_header_resets_data_state();
    rc |= test_response_headers_emit_control_events();
    test_response_header_event_acceptance_gates();
    rc |= test_response_packet_data_is_not_dispatched_by_sap();
    rc |= test_response_packet_data_all_received();
    test_response_header_blocks_to_follow_sets_block_count();
    test_short_data_defined_sets_blocks_and_confirmed_flag();
    test_short_data_raw_padding_and_packet_poc_isolation();
    test_motorola_encryption_header_updates_payload_state();
    rc |= test_type1_length_is_received_octets_less_crc_and_pad();
    rc |= test_fresh_header_drops_interrupted_packet_state();
    rc |= test_header_only_formats_disarm_the_assembler();
    rc |= test_short_data_confirmed_names_its_sarq();

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;

    // Craft a minimal DMR Data Header bit array (MSB-first) with:
    // - DPF=2 (Unconfirmed Delivery)
    // - SAP=4 (IP Based)
    // - Non-zero Source/Target
    // We will call dmr_dheader with CRCCorrect=0 and IrrecoverableErrors=0.
    // Expect: strict mode rejects; relaxed mode accepts and stores SAP=4 and DPF=2.

    uint8_t dheader[12];
    uint8_t bits[196];
    DSD_MEMSET(dheader, 0, sizeof(dheader));
    DSD_MEMSET(bits, 0, sizeof(bits));

    // gi(0), a(0), ab(0)
    // mpoc at bit 3 -> 0
    // dpf at [4..7] = 2
    set_bits(bits, 4, 2U, 4);
    // sap at [8..11] = 4 (IP Based)
    set_bits(bits, 8, 4U, 4);
    // poc at [12..15] = 0

    // target [16..39] (24 bits) and source [40..63] (24 bits)
    set_bits(bits, 16, 0x000123U, 24);
    set_bits(bits, 40, 0x000456U, 24);

    // f at [64] = 0, bf [65..71] = 1 (non-zero blocks)
    set_bits(bits, 65, 1U, 7);

    // Relaxed mode: should accept header despite CRC failure
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    opts.aggressive_framesync = 0;
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/0, /*IrrecoverableErrors=*/0);

    assert(state.data_header_format[state.currentslot] == 2); // DPF accepted
    assert(state.data_header_sap[state.currentslot] == 4);    // SAP=4 stored
    assert(state.dmr_lrrp_target[state.currentslot] != 0);
    assert(state.dmr_lrrp_source[state.currentslot] != 0);

    // UDT NMEA with encoded UAB=2 yields decoded UAB=3, which is reserved/unknown.
    // dsd-neo keeps the announced count and marks it for CRC-based end detection.
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    opts.aggressive_framesync = 1;
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 4, 0U, 4);    // DPF=0 UDT
    set_bits(bits, 8, 0U, 4);    // SAP=0 UDT
    set_bits(bits, 12, 0x5U, 4); // UDT format=NMEA LOCN
    set_bits(bits, 16, 0x123456U, 24);
    set_bits(bits, 40, 0x654321U, 24);
    set_bits(bits, 70, 2U, 2);  // UAB encoded value 2 -> decoded count 3
    state.symbol_clock += 288U; // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.data_header_format[0] == 0);
    assert(state.data_header_valid[0] == 1);
    assert(state.data_header_blocks[0] == 3);
    assert(state.udt_uab_reserved[0] == 1);

    // Vertex proprietary extended header (MFID 0x77), slot 0.
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.data_ks_start[0] = 3;
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 0, 2U, 4);            // p_sap != 1
    set_bits(bits, 4, 15U, 4);           // dpf=15 (proprietary)
    set_bits(bits, 8, 0x77U, 8);         // p_mfid=Vertex
    set_bits(bits, 16, 0x5AU, 8);        // key id
    set_bits(bits, 48, 0xA1B2C3D4U, 32); // MI(32)
    state.symbol_clock += 288U;          // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.payload_algid == 0x07);
    assert(state.payload_keyid == 0x5A);
    assert((uint32_t)state.payload_mi == 0xA1B2C3D4U);
    assert(state.dmr_so == 0x100);
    assert(state.data_ks_start[0] == 0);

    // Vertex proprietary extended header (MFID 0x77), slot 1 mirror fields.
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    state.data_ks_start[1] = 2;
    DSD_MEMSET(bits, 0, sizeof(bits));
    set_bits(bits, 0, 2U, 4);            // p_sap != 1
    set_bits(bits, 4, 15U, 4);           // dpf=15 (proprietary)
    set_bits(bits, 8, 0x77U, 8);         // p_mfid=Vertex
    set_bits(bits, 16, 0x33U, 8);        // key id
    set_bits(bits, 48, 0x01020304U, 32); // MI(32)
    state.symbol_clock += 288U;          // each burst is the slot's next, a TDMA frame on
    dmr_dheader(&opts, &state, dheader, bits, /*CRCCorrect=*/1, /*IrrecoverableErrors=*/0);
    assert(state.payload_algidR == 0x07);
    assert(state.payload_keyidR == 0x33);
    assert((uint32_t)state.payload_miR == 0x01020304U);
    assert(state.dmr_soR == 0x100);
    assert(state.data_ks_start[1] == 0);

    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
