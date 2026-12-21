// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/* Issue #496: exercise real header/assembler/service/event-log paths, not emitter stubs. */
#include <assert.h>
#include <dsd-neo/core/bp.h>
#include <dsd-neo/core/call_channel.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/rc4.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/fec/trellis34.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_off_code.h"
#include "dmr_bptc_test_encoder.h"
#include "dmr_pdu_internal.h"
#include "dmr_ras_mac.h"
#include "dmr_rs_test_encoder.h"
#include "dsd-neo/core/bit_packing.h"
#include "test_support.h"

static void
unpack(const uint8_t* bytes, uint8_t* bits, size_t count) {
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8U] >> (7U - i % 8U)) & 1U);
    }
}

/* Each burst below is its slot's next one, a TDMA frame (288 symbols) after the last: a packet's header, proprietary
   header and blocks join only there (TS 102 361-1 4.2). */
static void
header(dsd_opts* opts, dsd_state* state, uint8_t bytes[12], int crc_ok) {
    uint8_t bits[96];
    unpack(bytes, bits, 12);
    state->symbol_clock += 288U;
    dmr_dheader(opts, state, bytes, bits, (uint32_t)crc_ok, 0);
}

static void
assemble(dsd_opts* opts, dsd_state* state, uint8_t* block, uint8_t len, uint8_t databurst, uint8_t type) {
    state->symbol_clock += 288U;
    dmr_block_assembler(opts, state, block, len, databurst, type);
}

static void
crc32(uint8_t* bytes, size_t count) {
    uint8_t bits[8 * 64];
    assert(count <= 64 && count >= 4 && count % 2 == 0);
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[(i / 8U) ^ 1U] >> (7U - i % 8U)) & 1U);
    }
    uint32_t crc = ComputeCrc32Bit(bits, (uint32_t)(count * 8U - 32U));
    for (size_t i = 0; i < 4; ++i) {
        bytes[count - 4 + i] = (uint8_t)(crc >> (24U - i * 8U));
    }
}

static void
send_udt(dsd_opts* opts, dsd_state* state, int header_ok, int payload_ok) {
    uint8_t hdr[12] = {0x00, 0x04, 0, 0, 42, 0, 0, 24, 0, 0, 0, 0};
    uint8_t block[12] = {'H', 'E', 'L', 'L', 'O', 0, 0, 0, 0, 0, 0, 0};
    uint8_t bits[96];
    unpack(block, bits, 12);
    uint16_t crc = (uint16_t)dsd_crc_ccitt16_bits(bits, 80);
    block[10] = (uint8_t)(crc >> 8);
    block[11] = (uint8_t)(crc ^ (payload_ok ? 0U : 1U));
    header(opts, state, hdr, header_ok);
    assemble(opts, state, block, 12, 0x07, 3);
}

static void
send_mnis(dsd_opts* opts, dsd_state* state, int header_ok, int extension_ok, int payload_ok) {
    /* Standard header plus actual DPF=15/SAP=1 extension, not the old DPF=2 test shortcut. */
    uint8_t hdr[12] = {0x02, 0x90, 0, 0, 42, 0, 0, 24, 0x82, 0, 0, 0};
    /* Independently computed using node-dmr-lib's span and CRC32 algorithm. */
    uint8_t pdu[22] = {0x1F, 0x10, 0x02, 0x01, 0x88, 0x55, 0x01, 0,    0,    0,    0,
                       0,    0,    0,    0,    0,    0,    0,    0x14, 0x43, 0xAE, 0x84};
    uint8_t ext[12] = {0};
    pdu[21] ^= (uint8_t)(payload_ok ? 0 : 1);
    DSD_MEMCPY(ext, pdu, 10);
    header(opts, state, hdr, header_ok);
    header(opts, state, ext, extension_ok);
    assemble(opts, state, pdu + 10, 12, 0x07, 1);
}

static void
send_captured_mnis(dsd_opts* opts, dsd_state* state, int corrupt) {
    // Untouched LRRP packet from https://github.com/lwvmobile/dsd-fme/issues/283.
    // The dump's last two zeros are buffer fill: first ten header octets + three data blocks = 46.
    uint8_t hdr[12] = {0x02, 0x99, 0, 0, 0x64, 0, 0x04, 0x42, 0x84, 0, 0xF4, 0xF0};
    uint8_t ext[12] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32, 0x0D, 0x18, 0x23, 0x8F, 0x80};
    uint8_t blocks[36] = {0x41, 0x34, 0x1F, 0x9A, 0x36, 0x71, 0xCF, 0x51, 0x49, 0x22, 0x23, 0x00,
                          0x0F, 0xA0, 0x02, 0x0E, 0x21, 0x26, 0x6C, 0x00, 0x25, 0x56, 0x00, 0x00,
                          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0xE8, 0x1D, 0x14};
    blocks[5] ^= (uint8_t)(corrupt ? 1 : 0);
    header(opts, state, hdr, 1);
    header(opts, state, ext, 1);
    for (size_t i = 0; i < sizeof blocks; i += 12) {
        assemble(opts, state, blocks + i, 12, 0x07, 1);
    }
}

static void
send_unknown(dsd_opts* opts, dsd_state* state, int header_ok, int payload_ok, int encrypted) {
    uint8_t hdr[12] = {0x02, 0x50, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    uint8_t block[12] = {0};
    crc32(block, sizeof block);
    block[11] ^= (uint8_t)(payload_ok ? 0 : 1);
    header(opts, state, hdr, header_ok);
    if (encrypted) {
        state->dmr_so = 0x100;
        state->payload_algid = 0x07;
    }
    assemble(opts, state, block, 12, 0x07, 1);
}

static int
count_location_rows(const char* path) {
    FILE* file = dsd_fopen_private(path, "rb");
    if (file == NULL) {
        return -1;
    }
    int rows = 0;
    int ch;
    while ((ch = fgetc(file)) != EOF) {
        if (ch == '\n') {
            ++rows;
        }
    }
    int read_error = ferror(file);
    int close_error = fclose(file);
    return read_error || close_error ? -1 : rows;
}

static int
test_mnis_location_file(dsd_opts* opts, dsd_state* state) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "dmr-mnis-lrrp-crc");
    if (fd < 0) {
        return 1;
    }
    if (dsd_close(fd) != 0) {
        dsd_remove_file(path);
        return 1;
    }
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", path);
    opts->lrrp_file_output = 1;
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    state->currentslot = 0;
    int rc = 0;
    for (int corrupt = 0; corrupt <= 1; ++corrupt) {
        int before = count_location_rows(path);
        send_captured_mnis(opts, state, corrupt);
        int after = count_location_rows(path);
        int expected = corrupt ? 0 : 1;
        if (before < 0 || after < 0 || after != before + expected) {
            DSD_FPRINTF(stderr, "\nMNIS %s -L rows: expected %d new row(s), before=%d after=%d\n",
                        corrupt ? "corrupt" : "clean", expected, before, after);
            rc = 1;
            break;
        }
    }
    opts->lrrp_file_output = 0;
    if (dsd_remove_file(path) != 0) {
        rc = 1;
    }
    return rc;
}

// `flags` is the row's exact DSD_CRC_* provenance: a failure renders [CRC ERR] at warning severity whatever else it
// carries, RAS alone renders [RAS] at the row's ordinary severity, and a verified row carries neither.
static void
expect_row(const Event_History* row, uint8_t flags, dsd_event_severity clean_severity) {
    assert(row->crc_invalid == flags);
    assert((strstr(row->event_string, "[CRC ERR]") != NULL) == dsd_crc_is_failed(flags));
    assert((strstr(row->event_string, "[RAS]") != NULL) == (flags == DSD_CRC_RAS_UNVERIFIED));
    assert(row->severity == (dsd_crc_is_failed(flags) ? DSD_EVENT_SEVERITY_WARNING : clean_severity));
}

static void
expect_event(dsd_state* state, uint8_t slot, uint64_t before, int emitted, uint8_t flags, const char* payload) {
    assert(state->event_history_s[slot].push_seq == before + (uint64_t)emitted);
    if (!emitted) {
        return;
    }
    const Event_History* row = &state->event_history_s[slot].Event_History_Items[1];
    assert(strstr(row->event_string, payload) != NULL || strstr(row->text_message, payload) != NULL);
    expect_row(row, flags, DSD_EVENT_SEVERITY_INFO);
}

static const uint8_t k_ras_reserved[3] = {0, 0, 1}; // BPTC reserved bits = 4, the RAS marker
static const uint8_t k_no_reserved[3] = {0, 0, 0};

static void
send_burst_bits(dsd_opts* opts, dsd_state* state, const uint8_t bits[96], const uint8_t reserved[3],
                uint8_t databurst) {
    uint8_t info[196];
    // Each burst is its slot's next one, a TDMA frame (288 symbols) after the last: an MBC continuation joins its
    // header only there.
    state->symbol_clock += 288U;
    dmr_test_encode_bptc_196x96(bits, reserved, info);
    dmr_data_burst_handler(opts, state, info, databurst, NULL);
}

// A fully BPTC-encoded data header whose CCITT CRC is deliberately wrong, with the RAS reserved bits: under -F the
// heuristic accepts it, and nothing else is wrong with it. Its check is not the default access key's either, so it is
// a RAS header of a system with its own key, the only kind the decoder cannot verify.
static void
send_ras_header(dsd_opts* opts, dsd_state* state, const uint8_t hdr[12]) {
    uint8_t bytes[12];
    uint8_t bits[96];
    DSD_MEMCPY(bytes, hdr, 12);
    unpack(bytes, bits, sizeof bytes);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xCCCCU ^ 0x0001U);
    assert(crc != (uint16_t)(dmr_ras_mac_type0(bytes) ^ 0xCCCCU));
    bytes[10] = (uint8_t)(crc >> 8);
    bytes[11] = (uint8_t)crc;
    unpack(bytes, bits, sizeof bytes);
    send_burst_bits(opts, state, bits, k_ras_reserved, 0x06);
}

// One confirmed rate-1/2 block: DBSN and CRC9 (mask 0x0F0) ahead of ten data octets. A failed CRC9 sent with the RAS
// reserved bits is what the heuristic accepts; without them it is a plain failure.
static void
confirmed_block_bits(uint8_t dbsn, const uint8_t data[10], int crc9_ok, uint8_t bits[96]) {
    uint8_t bytes[12] = {0};
    uint8_t conf[87];
    DSD_MEMCPY(bytes + 2, data, 10);
    unpack(bytes, bits, sizeof bytes);
    for (unsigned i = 0; i < 7U; ++i) {
        bits[i] = (uint8_t)((dbsn >> (6U - i)) & 1U);
    }
    for (unsigned i = 0; i < 80U; ++i) {
        conf[i] = bits[i + 16U];
    }
    for (unsigned i = 0; i < 7U; ++i) {
        conf[80U + i] = bits[i];
    }
    uint16_t crc = (uint16_t)((ComputeCrc9Bit(conf, 87) ^ 0x0F0U) & 0x1FFU);
    if (!crc9_ok) {
        crc ^= 0x001U;
    }
    for (unsigned i = 0; i < 9U; ++i) {
        bits[7U + i] = (uint8_t)((crc >> (8U - i)) & 1U);
    }
}

static void
send_confirmed_block(dsd_opts* opts, dsd_state* state, uint8_t dbsn, const uint8_t data[10], int crc9_ok, int ras) {
    uint8_t bits[96];
    confirmed_block_bits(dbsn, data, crc9_ok, bits);
    send_burst_bits(opts, state, bits, ras ? k_ras_reserved : k_no_reserved, 0x07);
}

/* Sends @p bits as burst type @p databurst, the slot's next burst, left off the code with its payload intact
   (dmr_test_bptc_make_off_code()); returns 0 when the extractor does not say so. */
static int
send_off_code_burst(dsd_opts* opts, dsd_state* state, const uint8_t bits[96], uint8_t databurst) {
    uint8_t info[196];
    state->symbol_clock += 288U;
    dmr_test_encode_bptc_196x96(bits, k_no_reserved, info);
    if (!dmr_test_bptc_make_off_code(info, bits, k_no_reserved)) {
        DSD_FPRINTF(stderr, "FAIL: the burst is not off the code with its payload intact\n");
        return 0;
    }
    dmr_data_burst_handler(opts, state, info, databurst, NULL);
    return 1;
}

// A confirmed packet of `blocks` blocks behind a clean header; crc9_ok/ras say how each block arrives.
static void
send_confirmed(dsd_opts* opts, dsd_state* state, int blocks, const int* crc9_ok, const int* ras) {
    // FSN 1000: a confirmed packet that is a whole message (TS 102 361-1 table 9.38); FSN 0 would be a first fragment.
    uint8_t hdr[12] = {0x03, 0x50, 0, 0, 42, 0, 0, 24, (uint8_t)(0x80U | (unsigned)blocks), 0x08, 0, 0};
    uint8_t payload[30] = {0x11, 0x22, 0x33};
    assert(blocks >= 1 && blocks <= 3);
    crc32(payload, (size_t)blocks * 10U);
    header(opts, state, hdr, 1);
    for (int b = 0; b < blocks; ++b) {
        send_confirmed_block(opts, state, (uint8_t)b, payload + (size_t)b * 10U, crc9_ok[b], ras[b]);
    }
}

static void
put_bits(uint8_t* bits, size_t offset, unsigned width, uint32_t value) {
    for (unsigned i = 0; i < width; ++i) {
        bits[offset + i] = (uint8_t)((value >> (width - i - 1U)) & 1U);
    }
}

// An MBC TV_GRANT (TG 1001, source 2002, TS1) to absolute channel 0xFFF: the header (RAS-accepted, or checked) and its
// continuation (checked, or failing its CRC16 when @p continuation_ok is 0) both go through the burst handler. Learning
// the channel posts a notice from inside the MBC's CRC scope, which is the only place the MBC's provenance becomes
// visible.
static void
send_mbc_grant(dsd_opts* opts, dsd_state* state, int ras, uint16_t lpcn, int continuation_ok) {
    uint8_t hdr[12] = {0x31, 0x00, 0xFF, 0xF0, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0, 0};
    uint8_t bits[96];
    unpack(hdr, bits, sizeof hdr);
    uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xAAAAU);
    if (ras) {
        crc ^= 0x0001U;
    }
    hdr[10] = (uint8_t)(crc >> 8);
    hdr[11] = (uint8_t)crc;
    unpack(hdr, bits, sizeof hdr);
    send_burst_bits(opts, state, bits, ras ? k_ras_reserved : k_no_reserved, 0x04);

    uint8_t block[96] = {0};
    put_bits(block, 0, 1, 1U);     // last block
    put_bits(block, 2, 6, 0x31U);  // CSBKO: the header's (CG_AP, TS 102 361-4 Table 7.16)
    put_bits(block, 22, 12, lpcn); // logical channel the absolute parameters describe (CSBK bits 118..129)
    put_bits(block, 57, 10, 851U); // RX MHz (CSBK bits 153..162)
    put_bits(block, 67, 13, 100U); // RX 125 Hz steps (CSBK bits 163..175)
    put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80) ^ (continuation_ok ? 0U : 1U));
    send_burst_bits(opts, state, block, k_no_reserved, 0x05);
}

static void
test_ras_data_provenance(dsd_opts* opts, dsd_state* state) {
    const uint8_t slot = 0;
    state->currentslot = slot;
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    uint64_t before = state->event_history_s[slot].push_seq;

    // A RAS-accepted header followed by a packet that fails its own CRC32 is a failure, not RAS.
    const uint8_t unknown_hdr[12] = {0x02, 0x50, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    uint8_t block[12] = {0};
    crc32(block, sizeof block);
    block[11] ^= 1U;
    send_ras_header(opts, state, unknown_hdr);
    assemble(opts, state, block, 12, 0x07, 1);
    expect_event(state, slot, before++, 1, (uint8_t)(DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED), "Unknown PDU");
    block[11] ^= 1U;
    send_ras_header(opts, state, unknown_hdr);
    assemble(opts, state, block, 12, 0x07, 1);
    expect_event(state, slot, before++, 1, DSD_CRC_RAS_UNVERIFIED, "Unknown PDU");

    // UDT: the header's RAS provenance reaches the MBC/UDT flags; a failed continuation CRC16 still fails.
    const uint8_t udt_hdr[12] = {0x00, 0x04, 0, 0, 42, 0, 0, 24, 0, 0, 0, 0};
    for (int payload_ok = 1; payload_ok >= 0; --payload_ok) {
        uint8_t udt[12] = {'H', 'E', 'L', 'L', 'O', 0, 0, 0, 0, 0, 0, 0};
        uint8_t bits[96];
        unpack(udt, bits, sizeof udt);
        const uint16_t crc = (uint16_t)dsd_crc_ccitt16_bits(bits, 80);
        udt[10] = (uint8_t)(crc >> 8);
        udt[11] = (uint8_t)(crc ^ (payload_ok ? 0U : 1U));
        send_ras_header(opts, state, udt_hdr);
        assemble(opts, state, udt, 12, 0x07, 3);
        expect_event(state, slot, before++, 1,
                     payload_ok ? DSD_CRC_RAS_UNVERIFIED : (uint8_t)(DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED), "HELLO");
    }

    // A proprietary (DPF 15) extension inherits the standard header's RAS verdict and adds its own.
    const uint8_t mnis_hdr[12] = {0x02, 0x90, 0, 0, 42, 0, 0, 24, 0x82, 0, 0, 0};
    for (int extension_ok = 1; extension_ok >= 0; --extension_ok) {
        uint8_t pdu[22] = {0x1F, 0x10, 0x02, 0x01, 0x88, 0x55, 0x01, 0,    0,    0,    0,
                           0,    0,    0,    0,    0,    0,    0,    0x14, 0x43, 0xAE, 0x84};
        uint8_t ext[12] = {0};
        DSD_MEMCPY(ext, pdu, 10);
        send_ras_header(opts, state, mnis_hdr);
        header(opts, state, ext, extension_ok);
        assemble(opts, state, pdu + 10, 12, 0x07, 1);
        expect_event(state, slot, before++, 1,
                     extension_ok ? DSD_CRC_RAS_UNVERIFIED : (uint8_t)(DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED),
                     "IP ID: 5501");
    }

    // Confirmed blocks: a RAS-accepted CRC9 is RAS; a genuinely failed one, in either order beside a RAS block and
    // followed by a clean final block, is a failure.
    static const struct {
        int blocks;
        int crc9_ok[3];
        int ras[3];
        uint8_t flags;
    } confirmed[] = {
        {1, {1, 1, 1}, {0, 0, 0}, 0U},
        {1, {0, 1, 1}, {1, 0, 0}, DSD_CRC_RAS_UNVERIFIED},
        {3, {0, 0, 1}, {0, 1, 0}, DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED},
        {3, {0, 0, 1}, {1, 0, 0}, DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED},
    };

    for (size_t i = 0; i < sizeof confirmed / sizeof confirmed[0]; ++i) {
        send_confirmed(opts, state, confirmed[i].blocks, confirmed[i].crc9_ok, confirmed[i].ras);
        expect_event(state, slot, before++, 1, confirmed[i].flags, "Unknown PDU");
    }

    // MBC: a RAS-accepted header with a checked continuation keeps RAS (not a failure) through the MBC's CRC scope.
    for (int ras = 1; ras >= 0; --ras) {
        const uint16_t lpcn = ras ? 291U : 292U;
        send_mbc_grant(opts, state, ras, lpcn, 1);
        expect_event(state, slot, before++, 1, ras ? DSD_CRC_RAS_UNVERIFIED : 0U,
                     ras ? "Learned channel 291 -> 851.012500 MHz" : "Learned channel 292 -> 851.012500 MHz");
    }

    // The separate relaxed-CRC configuration accepts failures but never runs the RAS heuristic: the same RAS-shaped
    // header and block are plain failures there.
    opts->aggressive_framesync = 1;
    send_ras_header(opts, state, unknown_hdr);
    assemble(opts, state, block, 12, 0x07, 1);
    expect_event(state, slot, before++, 1, DSD_CRC_FAILED, "Unknown PDU");
    const int ras_block_ok[1] = {0};
    const int ras_block[1] = {1};
    send_confirmed(opts, state, 1, ras_block_ok, ras_block);
    expect_event(state, slot, before++, 1, DSD_CRC_FAILED, "Unknown PDU");
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 0;
}

static dsd_trunk_tune_result
grant_tune(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)ted_sps;
    (void)request_id;
    opts->trunk_is_tuned = 1;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

// An absolute grant's channel rides the assembler's decision on its MBC: a failed continuation dispatches nothing (no
// follow, no channel learned), and a RAS-accepted header with a checked continuation under -F is followed on the
// channel its CdefParms name, the call keeping the header's RAS provenance.
static int
test_t3_mbc_grant_channel_provenance(dsd_opts* opts, dsd_state* state) {
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    state->trunk_cc_freq = 852000000L;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = grant_tune});
    dmr_sm_init(opts, state);

    send_mbc_grant(opts, state, 1, 301U, 0);
    int rc = state->trunk_vc_freq[0] == 0 && state->trunk_chan_map[301] == 0 && dmr_sm_get_ctx()->state != DMR_SM_TUNED
                 ? 0
                 : 1;

    send_mbc_grant(opts, state, 1, 302U, 1);
    rc |= state->trunk_vc_freq[0] == 851012500L && state->trunk_chan_map[302] == 851012500L ? 0 : 1;
    state->dmr_confidence_voice_open[0] = 1;
    state->dmr_confidence_voice_m[0] = dsd_decode_now_mono_s();
    dmr_sm_emit_voice_sync(opts, state, 0);
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    rc |= dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE ? 0 : 1;
    rc |= call.ota_target_id == 1001U && call.channel == 302U && call.channel_kind == DSD_CALL_CHANNEL_LPCN ? 0 : 1;
    rc |= call.crc_invalid == DSD_CRC_RAS_UNVERIFIED ? 0 : 1;
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: absolute grant channel provenance (channel %u kind %u crc %u)\n", call.channel,
                    call.channel_kind, call.crc_invalid);
    }

    (void)dsd_call_state_end(state, 0U, dsd_decode_now_mono_s());
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    opts->trunk_enable = 0;
    opts->dmr_crc_relaxed_default = 0;
    return rc;
}

/* The next helper call sends its burst on @p slot at symbol time @p t (every helper advances the clock by one TDMA
   frame first): a packet's bursts join only as their slot's next one, 288 symbols apart, and the two slots alternate
   144 symbols apart. */
static void
at_burst(dsd_state* state, uint8_t slot, uint64_t t) {
    state->currentslot = slot;
    state->symbol_clock = t - 288U;
}

/* Strict CRC, both slots: slot 1's three-block confirmed packet has taken its first block (DBSN 0, so data position 1
   is next) and slot 2's two-block packet takes its blocks in between. An off-code block on slot 1 that still carries DBSN 0 and a
   passing CRC9 is no evidence: it takes position 1 as a failed block and reaches nothing beyond its slot, so slot 1's
   clean DBSN 2 after it is no sequence error, slot 2's packet stays armed and completes, and slot 1's packet completes
   with the failed block, which strict CRC suppresses. */
static int
test_off_code_confirmed_block_keeps_other_slot(dsd_opts* opts, dsd_state* state) {
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    uint8_t three[30] = {0x11, 0x22, 0x33};
    crc32(three, sizeof three);
    uint8_t two[20] = {0x44, 0x55, 0x66};
    crc32(two, sizeof two);
    uint8_t hdr_three[12] = {0x03, 0x50, 0, 0, 42, 0, 0, 24, 0x83, 0x08, 0, 0};
    uint8_t hdr_two[12] = {0x03, 0x50, 0, 0, 43, 0, 0, 25, 0x82, 0x08, 0, 0};
    const uint64_t before0 = state->event_history_s[0].push_seq;
    const uint64_t before1 = state->event_history_s[1].push_seq;
    const uint64_t t = state->symbol_clock + 1440U;

    at_burst(state, 0, t);
    header(opts, state, hdr_three, 1);
    at_burst(state, 0, t + 288U);
    send_confirmed_block(opts, state, 0U, three, 1, 0);
    at_burst(state, 1, t + 432U);
    header(opts, state, hdr_two, 1);
    uint8_t bits[96];
    // Position 1's own octets under a wrong DBSN (0) and a matching CRC9: the bits are no sequence evidence, and the
    // packet CRC32 still matches, so only the failed FEC can keep strict CRC from publishing it.
    confirmed_block_bits(0U, three + 10, 1, bits);
    at_burst(state, 0, t + 576U);
    if (!send_off_code_burst(opts, state, bits, 0x07)) {
        return 1;
    }
    int rc = 0;
    if (state->data_header_valid[0] != 1U || state->data_dbsn_expected[0] != 2U || state->data_header_valid[1] != 1U) {
        DSD_FPRINTF(stderr,
                    "FAIL: an off-code confirmed block did not take its position alone (valid %u / %u, next %u)\n",
                    state->data_header_valid[0], state->data_header_valid[1], state->data_dbsn_expected[0]);
        rc = 1;
    }
    at_burst(state, 1, t + 720U);
    send_confirmed_block(opts, state, 0U, two, 1, 0);
    at_burst(state, 0, t + 864U);
    send_confirmed_block(opts, state, 2U, three + 20, 1, 0);
    if (state->data_header_valid[1] != 1U) {
        DSD_FPRINTF(stderr, "FAIL: a clean block after the off-code one reset the other slot\n");
        rc = 1;
    }
    if (state->event_history_s[0].push_seq != before0) {
        DSD_FPRINTF(stderr, "FAIL: strict CRC published slot 1's packet with an off-code block\n");
        rc = 1;
    }
    at_burst(state, 1, t + 1008U);
    send_confirmed_block(opts, state, 1U, two + 10, 1, 0);
    if (state->event_history_s[1].push_seq != before1 + 1U) {
        DSD_FPRINTF(stderr, "FAIL: the other slot's packet did not complete\n");
        rc = 1;
    } else {
        expect_event(state, 1, before1, 1, 0, "Unknown PDU");
    }
    state->currentslot = 0;
    opts->aggressive_framesync = 0;
    return rc;
}

static void send_cmove_header(dsd_opts* opts, dsd_state* state, uint8_t databurst, uint16_t mask);

/* Strict CRC: slot 1's three-block confirmed packet takes DBSN 0, then an MBC header whose CRC
   failed interrupts it (disarming slot 1's header), then an off-code DBSN 1, a checked MBC header (which arms the slot
   for its MBC) and a clean DBSN 2 follow, with slot 2's header between the MBC header and DBSN 2. Neither header leaves
   the old confirmed sequence active, so DBSN 2 is no sequence error that resets both slots: slot 2's header stays
   armed and its block completes its packet. */
static int
test_interrupted_header_keeps_other_slot(dsd_opts* opts, dsd_state* state) {
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    uint8_t three[30] = {0x11, 0x22, 0x33};
    crc32(three, sizeof three);
    uint8_t one[10] = {0x44, 0x55, 0x66};
    crc32(one, sizeof one);
    uint8_t hdr_three[12] = {0x03, 0x50, 0, 0, 42, 0, 0, 24, 0x83, 0x08, 0, 0};
    uint8_t hdr_one[12] = {0x03, 0x50, 0, 0, 43, 0, 0, 25, 0x81, 0x08, 0, 0};
    const uint64_t before = state->event_history_s[1].push_seq;
    const uint64_t t = state->symbol_clock + 1440U;

    at_burst(state, 0, t);
    header(opts, state, hdr_three, 1);
    at_burst(state, 0, t + 288U);
    send_confirmed_block(opts, state, 0U, three, 1, 0);
    uint8_t mbc[12] = {0x39, 0x00, 0x00, 0x00, 0x02, 0x0F, 0xFF, 0x00, 0x00, 0x00, 0, 0};
    uint8_t bits[96];
    unpack(mbc, bits, sizeof mbc);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xAAAAU ^ 0x0001U);
    mbc[10] = (uint8_t)(crc >> 8);
    mbc[11] = (uint8_t)crc;
    unpack(mbc, bits, sizeof mbc);
    at_burst(state, 0, t + 576U);
    send_burst_bits(opts, state, bits, k_no_reserved, 0x04);
    int rc = 0;
    if (state->data_header_valid[0] != 0U || state->data_conf_data[0] != 0U) {
        DSD_FPRINTF(stderr, "FAIL: a failed MBC header leaves slot 1 armed or confirmed (valid %u, conf %u)\n",
                    state->data_header_valid[0], state->data_conf_data[0]);
        rc = 1;
    }
    confirmed_block_bits(1U, three + 10, 1, bits);
    at_burst(state, 0, t + 864U);
    if (!send_off_code_burst(opts, state, bits, 0x07)) {
        return 1;
    }
    at_burst(state, 0, t + 1152U);
    send_cmove_header(opts, state, 0x04, 0xAAAAU);
    if (state->data_header_valid[0] != 1U) {
        DSD_FPRINTF(stderr, "FAIL: setup: a checked MBC header does not arm slot 1\n");
        rc = 1;
    }
    // Slot 2's one-block packet takes its header now and its block after slot 1's DBSN 2 (each the slot's next burst).
    at_burst(state, 1, t + 1296U);
    header(opts, state, hdr_one, 1);
    at_burst(state, 0, t + 1440U);
    send_confirmed_block(opts, state, 2U, three + 20, 1, 0);
    if (state->data_header_valid[1] != 1U) {
        DSD_FPRINTF(stderr, "FAIL: a block after an interrupted header reset the other slot\n");
        rc = 1;
    }
    at_burst(state, 1, t + 1584U);
    send_confirmed_block(opts, state, 0U, one, 1, 0);
    if (state->event_history_s[1].push_seq != before + 1U) {
        DSD_FPRINTF(stderr, "FAIL: the other slot's packet did not complete after an interrupted header\n");
        rc = 1;
    }
    state->currentslot = 0;
    opts->aggressive_framesync = 0;
    return rc;
}

/* A UDT header and its last block off the code: the packet ends with its format, so a rate-1/2 block after it, with no
   header, is no UDT block (subtype R12U, not UDTU) and reaches no UDT decode. */
static int
test_off_code_udt_block_ends_the_format(dsd_opts* opts, dsd_state* state) {
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    uint8_t hdr[12] = {0x00, 0x04, 0, 0, 42, 0, 0, 24, 0, 0, 0, 0};
    uint8_t block[12] = {'H', 'E', 'L', 'L', 'O', 0, 0, 0, 0, 0, 0, 0};
    uint8_t bits[96];
    unpack(block, bits, 12);
    const uint16_t crc = (uint16_t)dsd_crc_ccitt16_bits(bits, 80);
    block[10] = (uint8_t)(crc >> 8);
    block[11] = (uint8_t)crc;
    unpack(block, bits, 12);
    const uint64_t before = state->event_history_s[0].push_seq;
    header(opts, state, hdr, 1);
    int rc = 0;
    if (state->data_header_format[0] != 0U || state->data_header_valid[0] != 1U) {
        DSD_FPRINTF(stderr, "FAIL: setup: no UDT header armed\n");
        return 1;
    }
    if (!send_off_code_burst(opts, state, bits, 0x07)) {
        return 1;
    }
    send_burst_bits(opts, state, bits, k_no_reserved, 0x07);
    if (strcmp(state->fsubtype, " R12U ") != 0 || state->event_history_s[0].push_seq != before) {
        DSD_FPRINTF(stderr, "FAIL: a block after a dropped UDT is still read as UDT ('%s', %llu events)\n",
                    state->fsubtype, (unsigned long long)(state->event_history_s[0].push_seq - before));
        rc = 1;
    }
    opts->aggressive_framesync = 0;
    return rc;
}

/* Strict CRC: a confirmed header and its Motorola proprietary header (P_HEAD, MNIS) wait for their block, and an orphan
   off-code MBC continuation arrives between them: it is discarded with the packet's state as it was, P_HEAD included,
   which the packet's block verdicts are counted from. */
static int
test_orphan_off_code_continuation_keeps_p_head(dsd_opts* opts, dsd_state* state) {
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    uint8_t hdr[12] = {0x03, 0x90, 0, 0, 42, 0, 0, 24, 0x82, 0, 0, 0};
    uint8_t ext[12] = {0x1F, 0x10, 0x02, 0x01, 0x88, 0x55, 0x01, 0, 0, 0, 0, 0};
    header(opts, state, hdr, 1);
    header(opts, state, ext, 1);
    int rc = 0;
    if (state->data_p_head[0] != 1U || state->data_conf_data[0] != 1U) {
        DSD_FPRINTF(stderr, "FAIL: setup: no confirmed packet with a P_HEAD (p_head %u conf %u)\n",
                    state->data_p_head[0], state->data_conf_data[0]);
        return 1;
    }
    uint8_t block[96] = {0};
    put_bits(block, 0, 1, 1U);
    put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
    if (!send_off_code_burst(opts, state, block, 0x05)) {
        return 1;
    }
    if (state->data_p_head[0] != 1U || state->data_header_valid[0] != 1U || state->data_conf_data[0] != 1U) {
        DSD_FPRINTF(stderr, "FAIL: an orphan off-code continuation ended the P_HEAD (p_head %u valid %u conf %u)\n",
                    state->data_p_head[0], state->data_header_valid[0], state->data_conf_data[0]);
        rc = 1;
    }
    dmr_reset_blocks(opts, state);
    opts->aggressive_framesync = 0;
    return rc;
}

/* Strict CRC: a confirmed header with no blocks to follow arms nothing but leaves confirmed mode set. An off-code
   rate-1/2 burst after it is discarded like any block of no armed packet: it reaches no assembly, and the slot keeps
   the header's format. */
static int
test_off_code_block_after_zero_bf_confirmed_header(dsd_opts* opts, dsd_state* state) {
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    uint8_t hdr[12] = {0x03, 0x50, 0, 0, 42, 0, 0, 24, 0x80, 0x08, 0, 0};
    uint8_t data[10] = {0x11, 0x22, 0x33};
    header(opts, state, hdr, 1);
    int rc = 0;
    if (state->data_header_valid[0] != 0U || state->data_conf_data[0] != 1U || state->data_header_format[0] != 3U) {
        DSD_FPRINTF(stderr, "FAIL: setup: a zero-BF confirmed header (valid %u conf %u format %u)\n",
                    state->data_header_valid[0], state->data_conf_data[0], state->data_header_format[0]);
        return 1;
    }
    uint8_t bits[96];
    confirmed_block_bits(0U, data, 1, bits);
    if (!send_off_code_burst(opts, state, bits, 0x07)) {
        return 1;
    }
    if (state->data_header_format[0] != 3U || state->data_block_counter[0] != 1) {
        DSD_FPRINTF(stderr,
                    "FAIL: an off-code block after a zero-BF header reached the assembly (format %u, block %d)\n",
                    state->data_header_format[0], state->data_block_counter[0]);
        rc = 1;
    }
    opts->aggressive_framesync = 0;
    return rc;
}

/* An off-code MBC continuation with no MBC armed joins nothing and ends nothing: the data packet waiting on the slot
   stays armed and its last report text is kept. It was still a burst on the slot, so the packet's block after it is
   not the packet's next burst and is dropped with the packet (dmr_data_packet_continuity_refusal()). */
static int
test_orphan_off_code_continuation_touches_nothing(dsd_opts* opts, dsd_state* state) {
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    uint8_t hdr[12] = {0x02, 0x50, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    uint8_t packet[12] = {0};
    uint8_t packet_bits[96];
    crc32(packet, sizeof packet);
    unpack(packet, packet_bits, sizeof packet);
    const uint64_t before = state->event_history_s[0].push_seq;
    header(opts, state, hdr, 1);
    DSD_SNPRINTF(state->dmr_lrrp_gps[0], sizeof state->dmr_lrrp_gps[0], "%s", "last report");
    uint8_t block[96] = {0};
    put_bits(block, 0, 1, 1U);
    put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
    if (!send_off_code_burst(opts, state, block, 0x05)) {
        return 1;
    }
    int rc = 0;
    if (state->data_header_valid[0] != 1U || strcmp(state->dmr_lrrp_gps[0], "last report") != 0) {
        DSD_FPRINTF(stderr, "FAIL: an orphan off-code continuation disturbed the slot (valid %u, '%s')\n",
                    state->data_header_valid[0], state->dmr_lrrp_gps[0]);
        rc = 1;
    }
    send_burst_bits(opts, state, packet_bits, k_no_reserved, 0x07);
    if (state->event_history_s[0].push_seq != before || state->data_header_valid[0] != 0U) {
        DSD_FPRINTF(stderr, "FAIL: a block after a burst on its slot still completed the packet\n");
        rc = 1;
    }
    opts->aggressive_framesync = 0;
    return rc;
}

/* A Hytera Enhanced voice LC header (FID 0x68, FLCO 0x02, ALG 0x02, key 0x34, MI 0x0123456789, its vendor checksum
   intact, RS parity under the voice header mask) whose BPTC stayed off the code with that payload: its checksum passing
   does not rekey the slot. The same header received clean does, as the vendor path always has. */
static int
test_off_code_hytera_header_does_not_rekey(dsd_opts* opts, dsd_state* state) {
    uint8_t word[12] = {0x02U, 0x68U, 0x34U, 0x01U, 0x23U, 0x45U, 0x67U, 0x89U, 0x09U, 0, 0, 0};
    dmr_test_encode_rs_12_9(word, word + 9);
    for (size_t i = 9; i < 12; ++i) {
        word[i] ^= 0x96U;
    }
    uint8_t bits[96];
    unpack(word, bits, sizeof word);
    int rc = 0;
    for (int clean = 0; clean <= 1; clean++) {
        state->currentslot = 0;
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state->payload_algid = 0;
        state->payload_keyid = 0;
        state->payload_mi = 0;
        state->dmr_so = 0;
        state->dmr_crypto_pi_verified[0] = 0;
        if (clean) {
            send_burst_bits(opts, state, bits, k_no_reserved, 0x01);
        } else if (!send_off_code_burst(opts, state, bits, 0x01)) {
            return 1;
        }
        const int rekeyed = state->payload_algid == 0x02 && state->payload_keyid == 0x34;
        if (rekeyed != clean) {
            DSD_FPRINTF(stderr, "FAIL: a %s Hytera Enhanced header %s the slot (alg %02X key %02X)\n",
                        clean ? "clean" : "off-code", clean ? "did not rekey" : "rekeyed", state->payload_algid,
                        state->payload_keyid);
            rc = 1;
        }
        (void)dsd_call_state_end(state, 0U, dsd_decode_now_mono_s());
    }
    state->payload_algid = 0;
    state->payload_keyid = 0;
    state->payload_mi = 0;
    state->dmr_so = 0;
    state->dmr_crypto_pi_verified[0] = 0;
    return rc;
}

/* A RAS TV_GRANT through the burst handler: LPCN 18, TS1, group 2002 from 1001, made up, with the reserved-bit marker
   and its check field keyed under the default access key (@p other_key 0) or under another key (1), both computed by
   an independent reference implementation of the keyed check. The default key's is a checked grant without -F:
   followed, and the call it opens carries no RAS mark. The other key's is refused without -F, and under -F followed
   marked RAS. */
static int
keyed_grant_case(dsd_opts* opts, dsd_state* state, int other_key, int relaxed, int want_follow, uint8_t want_flags) {
    uint8_t grant[12] = {0xB1, 0x00, 0x01, 0x20, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0xBA, 0x2A};
    if (other_key) {
        grant[10] = 0xE1;
        grant[11] = 0x98;
    }
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_is_tuned = 0;
    opts->aggressive_framesync = relaxed ? 0 : 1;
    opts->dmr_crc_relaxed_default = relaxed;
    state->trunk_cc_freq = 852000000L;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
    state->trunk_chan_map[18] = 851012500L;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = grant_tune});
    dmr_sm_init(opts, state);
    uint8_t bits[96];
    unpack(grant, bits, sizeof grant);
    send_burst_bits(opts, state, bits, k_ras_reserved, 0x03);
    const int followed = state->trunk_vc_freq[0] == 851012500L;
    int rc = followed == want_follow ? 0 : 1;
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    if (followed) {
        state->dmr_confidence_voice_open[0] = 1;
        state->dmr_confidence_voice_m[0] = dsd_decode_now_mono_s();
        dmr_sm_emit_voice_sync(opts, state, 0);
        rc |= dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE ? 0 : 1;
        rc |= call.ota_target_id == 2002U && call.channel == 18U && call.crc_invalid == want_flags ? 0 : 1;
        (void)dsd_call_state_end(state, 0U, dsd_decode_now_mono_s());
    }
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: keyed grant (other key %d, -F %d): followed %d, target %llu channel %u crc %u\n",
                    other_key, relaxed, followed, (unsigned long long)call.ota_target_id, call.channel,
                    call.crc_invalid);
    }
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    opts->trunk_enable = 0;
    opts->trunk_is_tuned = 0;
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 0;
    state->trunk_chan_map[18] = 0;
    return rc;
}

static int
test_keyed_grant_follow(dsd_opts* opts, dsd_state* state) {
    int rc = keyed_grant_case(opts, state, 0, 0, 1, 0U);
    rc |= keyed_grant_case(opts, state, 0, 1, 1, 0U);
    rc |= keyed_grant_case(opts, state, 1, 0, 0, 0U);
    rc |= keyed_grant_case(opts, state, 1, 1, 1, DSD_CRC_RAS_UNVERIFIED);
    return rc;
}

/* A checked MBC header for an absolute TV_GRANT (TG 1001, source 2002, TS1) whose LB bit is @p last, through the burst
   handler. */
static void
send_mbc_grant_header(dsd_opts* opts, dsd_state* state, int last) {
    uint8_t hdr[12] = {0x31, 0x00, 0xFF, 0xF0, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0, 0};
    if (last) {
        hdr[0] |= 0x80U;
    }
    uint8_t bits[96];
    unpack(hdr, bits, sizeof hdr);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xAAAAU);
    hdr[10] = (uint8_t)(crc >> 8);
    hdr[11] = (uint8_t)crc;
    unpack(hdr, bits, sizeof hdr);
    send_burst_bits(opts, state, bits, k_no_reserved, 0x04);
}

/* An MBC header that is its own last block carries no continuation, so nothing is decoded from the bytes an earlier,
   unfinished MBC left in the assembly buffer: a checked grant header, a continuation naming LPCN 304 whose CRC16 checks
   but whose LB bit is clear (the MBC is not finished), then a checked grant header with its LB bit set. The channel the
   stale continuation names is never learned. */
static int
test_t3_mbc_header_only_reads_no_stale_block(dsd_opts* opts, dsd_state* state) {
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts->aggressive_framesync = 0;
    send_mbc_grant_header(opts, state, 0);
    uint8_t block[96] = {0};
    put_bits(block, 2, 6, 0x31U);  // CSBKO of the header (TV_GRANT): only the assembler keeps the block out
    put_bits(block, 22, 12, 304U); // logical channel the absolute parameters describe (CSBK bits 118..129)
    put_bits(block, 57, 10, 851U); // RX MHz (CSBK bits 153..162)
    put_bits(block, 67, 13, 100U); // RX 125 Hz steps (CSBK bits 163..175)
    put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
    send_burst_bits(opts, state, block, k_no_reserved, 0x05);
    int rc = 0;
    if (state->trunk_chan_map[304] != 0) {
        DSD_FPRINTF(stderr, "FAIL: an unfinished MBC teaches the channel map nothing\n");
        rc = 1;
    }
    send_mbc_grant_header(opts, state, 1);
    if (state->trunk_chan_map[304] != 0) {
        DSD_FPRINTF(stderr, "FAIL: a header-only MBC reads no stale continuation (LPCN 304 -> %ld)\n",
                    state->trunk_chan_map[304]);
        rc = 1;
    }
    return rc;
}

/* A header-only MBC's rejection disarms the assembly: orphan continuations that follow are no MBC. Under -F (relaxed
   CRC handling, where a checked last continuation is accepted with any header the assembly holds), a checked grant
   header with its LB bit set, then a continuation carrying an absolute grant header's bytes, then a checked last
   continuation naming LPCN 304: the second is never taken as a header, so nothing is dispatched and LPCN 304 is never
   learned. */
static int
test_t3_mbc_header_only_disarms_the_assembly(dsd_opts* opts, dsd_state* state) {
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts->aggressive_framesync = 0;
    send_mbc_grant_header(opts, state, 1);
    uint8_t orphan[12] = {0x31, 0x00, 0xFF, 0xF0, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0, 0};
    uint8_t orphan_bits[96];
    unpack(orphan, orphan_bits, sizeof orphan);
    send_burst_bits(opts, state, orphan_bits, k_no_reserved, 0x05);
    uint8_t block[96] = {0};
    block[0] = 1U;                 // LB: the last block
    put_bits(block, 2, 6, 0x31U);  // CSBKO of the header (TV_GRANT): only the assembler keeps the block out
    put_bits(block, 22, 12, 304U); // logical channel the absolute parameters describe (CSBK bits 118..129)
    put_bits(block, 57, 10, 851U); // RX MHz (CSBK bits 153..162)
    put_bits(block, 67, 13, 100U); // RX 125 Hz steps (CSBK bits 163..175)
    put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
    send_burst_bits(opts, state, block, k_no_reserved, 0x05);
    if (state->trunk_chan_map[304] != 0) {
        DSD_FPRINTF(stderr, "FAIL: orphan continuations after a header-only MBC act as one (LPCN 304 -> %ld)\n",
                    state->trunk_chan_map[304]);
        return 1;
    }
    return 0;
}

/* An absolute TV_GRANT MBC with two checked continuations (the last block's CRC16 covers both, TS 102 361-1 §7.4.0),
   the first an intermediate block whose bits 2..7 carry the header's CSBKO and whose CdefParms name LPCN 305: a
   grant's absolute parameters are its MBC's one, last block (TS 102 361-4 Table 7.16), so LPCN 305 is never learned
   and the grant is not read from either block. */
static int
test_t3_mbc_grant_reads_only_one_block(dsd_opts* opts, dsd_state* state) {
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts->aggressive_framesync = 0;
    send_mbc_grant_header(opts, state, 0);
    uint8_t blocks[192] = {0};
    put_bits(blocks, 2, 6, 0x31U);  // CSBKO of the header (TV_GRANT)
    put_bits(blocks, 22, 12, 305U); // CdefParms LPCN (MBC bits 118..129)
    put_bits(blocks, 57, 10, 851U); // RX MHz (MBC bits 153..162)
    put_bits(blocks, 67, 13, 100U); // RX 125 Hz steps (MBC bits 163..175)
    blocks[96] = 1U;                // LB: the last block
    put_bits(blocks, 98, 6, 0x31U);
    put_bits(blocks, 176, 16, (uint32_t)dsd_crc_ccitt16_bits(blocks, 176));
    send_burst_bits(opts, state, blocks, k_no_reserved, 0x05);
    send_burst_bits(opts, state, blocks + 96, k_no_reserved, 0x05);
    if (state->trunk_chan_map[305] != 0) {
        DSD_FPRINTF(stderr, "FAIL: a grant reads no intermediate block as its parameters (LPCN 305 -> %ld)\n",
                    state->trunk_chan_map[305]);
        return 1;
    }
    return 0;
}

/* A checked MBC header of opcode @p csbko under FID @p fid (no other fields) then its last continuation, whose bits
   2..7 are @p block_bits, through the burst handler; what it prints goes to @p out. */
static int
capture_mbc(dsd_opts* opts, dsd_state* state, uint8_t csbko, uint8_t fid, uint8_t block_bits, char* out,
            size_t out_size) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dmr_mbc_block") != 0) {
        return 1;
    }
    uint8_t hdr[12] = {csbko, fid, 0x0F, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t bits[96];
    unpack(hdr, bits, sizeof hdr);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xAAAAU);
    hdr[10] = (uint8_t)(crc >> 8);
    hdr[11] = (uint8_t)crc;
    unpack(hdr, bits, sizeof hdr);
    send_burst_bits(opts, state, bits, k_no_reserved, 0x04);
    uint8_t block[96] = {0};
    block[0] = 1U; // LB: the last block
    put_bits(block, 2, 6, block_bits);
    put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
    send_burst_bits(opts, state, block, k_no_reserved, 0x05);
    dsd_test_capture_stderr_end(&cap);
    return dsd_test_capture_stderr_read(&cap, out, out_size) != 0;
}

/* Only an MBC whose block repeats its header's CSBKO (an absolute-parameters block, TS 102 361-4 Tables 7.16, 7.18 and
   7.21) is checked for another message's block, which refuses it as malformed. A manufacturer's MBC (here C_MOVE's
   opcode under FID 0x10) carries payload in those bits (TS 102 361-1 §7.4.0, Figures 7.12 and 7.13): its block is its
   own whatever they hold. */
static int
test_t3_foreign_block_check_only_where_repeated(dsd_opts* opts, dsd_state* state) {
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    opts->aggressive_framesync = 0;
    char out[4096];
    int rc = capture_mbc(opts, state, 57U, 0x10U, 0x15U, out, sizeof out);
    if (rc != 0 || strstr(out, "Manufacturer CSBK: FID 10; Opcode 39;") == NULL || strstr(out, "Malformed") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: a manufacturer's MBC block is its own: '%s'\n", out);
        rc = 1;
    }
    int standard = capture_mbc(opts, state, 57U, 0x00U, 0x15U, out, sizeof out);
    if (standard != 0 || strstr(out, "Malformed Control Signalling Block (CSBKO 39); ignored") == NULL
        || strstr(out, "Move TSCC") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: a C_MOVE with another message's block is refused: '%s'\n", out);
        standard = 1;
    }
    return rc | standard;
}

/* A checked C_MOVE header (TS 102 361-4 Table 7.17: Backoff 2, PCN 0xFFF, MS 0) through the burst handler, as data
   type @p databurst with CRC mask @p mask. LB is clear: it claims an appended MV_AP block. */
static void
send_cmove_header(dsd_opts* opts, dsd_state* state, uint8_t databurst, uint16_t mask) {
    uint8_t hdr[12] = {0x39, 0x00, 0x00, 0x00, 0x02, 0x0F, 0xFF, 0x00, 0x00, 0x00, 0, 0};
    uint8_t bits[96];
    unpack(hdr, bits, sizeof hdr);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ mask);
    hdr[10] = (uint8_t)(crc >> 8);
    hdr[11] = (uint8_t)crc;
    unpack(hdr, bits, sizeof hdr);
    send_burst_bits(opts, state, bits, k_no_reserved, databurst);
}

/* What the burst handler prints for a C_MOVE: when @p as_mbc, an MBC header (0x04) then its MV_AP continuation; else the same
   header as a standalone CSBK, 0x03), in @p out. */
static int
capture_cmove(dsd_opts* opts, dsd_state* state, int as_mbc, char* out, size_t out_size) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dmr_cmove_block") != 0) {
        return 1;
    }
    if (as_mbc) {
        send_cmove_header(opts, state, 0x04, 0xAAAAU);
        uint8_t block[96] = {0};
        put_bits(block, 0, 1, 1U);     // last block
        put_bits(block, 2, 6, 57U);    // CSBKO of the header
        put_bits(block, 22, 12, 303U); // CdefParms LPCN (MBC bits 118..129)
        put_bits(block, 57, 10, 851U); // RX MHz (MBC bits 153..162)
        put_bits(block, 67, 13, 100U); // RX 125 Hz steps (MBC bits 163..175)
        put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
        send_burst_bits(opts, state, block, k_no_reserved, 0x05);
    } else {
        send_cmove_header(opts, state, 0x03, 0xA5A5U);
    }
    dsd_test_capture_stderr_end(&cap);
    return dsd_test_capture_stderr_read(&cap, out, out_size) != 0;
}

/* A C_MOVE's absolute TSCC frequency comes only from an MV_AP block that was received: the assembled MBC prints it and
   the channel map learns it (a checked Move TSCC, discussion #900); the same header heard as a standalone CSBK (one
   decoded block) names 0xFFF with no MV_AP, so it is malformed and refused, reading no frequency from the bits past
   it. */
static int
test_t3_cmove_appended_block(dsd_opts* opts, dsd_state* state) {
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    char out[4096];
    int rc = capture_cmove(opts, state, 1, out, sizeof out);
    if (rc != 0 || strstr(out, "Move TSCC: MS 0 to channel 303 (851.012500 MHz)") == NULL
        || state->trunk_chan_map[303] != 851012500L) {
        DSD_FPRINTF(stderr, "FAIL: assembled C_MOVE MBC prints its MV_AP block: '%s'\n", out);
        rc = 1;
    }
    int lone = capture_cmove(opts, state, 0, out, sizeof out);
    if (lone != 0 || strstr(out, "Malformed Control Signalling Block (CSBKO 39); ignored") == NULL
        || strstr(out, "Move TSCC") != NULL || strstr(out, "MHz") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: a standalone C_MOVE header reads no MV_AP block: '%s'\n", out);
        lone = 1;
    }
    return rc | lone;
}

/* An MBC continuation or rate-1/2 data block whose BPTC stayed off the code drops its packet, with or without -F,
   though the aggregate check over its best-effort bytes passes: a checked C_MOVE header and an off-code MV_AP
   continuation (its CRC16 good) learn no channel, nor does a clean continuation after it, as the slot's next burst; a
   checked unconfirmed header and an off-code block (its packet CRC32 good) publish nothing, nor does a clean block
   after it. The same header and a clean block publish. */
static int
test_off_code_block_drops_packet(dsd_opts* opts, dsd_state* state) {
    state->currentslot = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    int rc = 0;
    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        opts->aggressive_framesync = relaxed ? 0 : 1;
        const uint16_t lpcn = relaxed ? 308U : 306U;
        send_cmove_header(opts, state, 0x04, 0xAAAAU);
        uint8_t block[96] = {0};
        put_bits(block, 0, 1, 1U);     // last block
        put_bits(block, 2, 6, 57U);    // CSBKO of the header
        put_bits(block, 22, 12, lpcn); // CdefParms LPCN (MBC bits 118..129)
        put_bits(block, 57, 10, 851U); // RX MHz (MBC bits 153..162)
        put_bits(block, 67, 13, 100U); // RX 125 Hz steps (MBC bits 163..175)
        put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
        if (!send_off_code_burst(opts, state, block, 0x05)) {
            return 1;
        }
        if (state->dmr_mbc_armed[0] != 0U || state->data_header_valid[0] != 0U) {
            DSD_FPRINTF(stderr, "FAIL: an off-code MBC continuation leaves its MBC armed (%s)\n",
                        relaxed ? "-F" : "strict");
            rc = 1;
        }
        put_bits(block, 22, 12, lpcn + 1U);
        put_bits(block, 80, 16, (uint32_t)dsd_crc_ccitt16_bits(block, 80));
        send_burst_bits(opts, state, block, k_no_reserved, 0x05);
        if (state->trunk_chan_map[lpcn] != 0 || state->trunk_chan_map[lpcn + 1U] != 0) {
            DSD_FPRINTF(stderr, "FAIL: an off-code MBC continuation teaches a channel (%s: %ld / %ld)\n",
                        relaxed ? "-F" : "strict", state->trunk_chan_map[lpcn], state->trunk_chan_map[lpcn + 1U]);
            rc = 1;
        }

        uint8_t hdr[12] = {0x02, 0x50, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
        uint8_t packet[12] = {0};
        uint8_t packet_bits[96];
        crc32(packet, sizeof packet);
        unpack(packet, packet_bits, sizeof packet);
        const uint64_t before = state->event_history_s[0].push_seq;
        header(opts, state, hdr, 1);
        if (!send_off_code_burst(opts, state, packet_bits, 0x07)) {
            return 1;
        }
        if (state->data_header_valid[0] != 0U) {
            DSD_FPRINTF(stderr, "FAIL: an off-code data block leaves its header armed (%s)\n",
                        relaxed ? "-F" : "strict");
            rc = 1;
        }
        send_burst_bits(opts, state, packet_bits, k_no_reserved, 0x07);
        if (state->event_history_s[0].push_seq != before) {
            DSD_FPRINTF(stderr, "FAIL: an off-code data block completes its packet (%s)\n", relaxed ? "-F" : "strict");
            rc = 1;
        }
        header(opts, state, hdr, 1);
        send_burst_bits(opts, state, packet_bits, k_no_reserved, 0x07);
        expect_event(state, 0, before, 1, 0, "Unknown PDU");
    }
    opts->aggressive_framesync = 0;
    return rc;
}

// A RAS-accepted voice LC header publishes the call marked [RAS] at the voice row's ordinary severity, which the
// terminal colours by category; a checked header publishes it unmarked.
static void
test_ras_voice_row(void) {
    for (int ras = 0; ras <= 1; ++ras) {
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        assert(opts && state);
        state->event_history_s = calloc(2, sizeof(Event_History_I));
        assert(state->event_history_s);
        for (int slot = 0; slot < 2; ++slot) {
            init_event_history(&state->event_history_s[slot], 0, 255);
        }
        opts->aggressive_framesync = 0;
        state->currentslot = 0;
        state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
        // Group voice LC, TG 2002 / SRC 1001; RS(12,9) parity under the voice LC header mask.
        uint8_t word[12] = {0, 0, 0, 0, 7, 0xD2, 0, 3, 0xE9, 0, 0, 0};
        dmr_test_encode_rs_12_9(word, word + 9);
        for (size_t i = 9; i < 12; ++i) {
            word[i] ^= 0x96U;
        }
        if (ras) {
            // A RAS system's private check: zero parity under the mask is beyond what RS(12,9) corrects, so the
            // standard check fails outright (one flipped octet would just be corrected).
            word[9] = word[10] = word[11] = 0x96U;
        }
        uint8_t bits[96];
        dsd_unpack_bytes_to_bits(word, sizeof word, bits, sizeof bits, sizeof word);
        send_burst_bits(opts, state, bits, ras ? k_ras_reserved : k_no_reserved, 0x01);

        dsd_call_snapshot call;
        assert(dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
        assert(call.ota_source_id == 1001U && call.ota_target_id == 2002U);
        const uint8_t flags = ras ? DSD_CRC_RAS_UNVERIFIED : 0U;
        assert(call.crc_invalid == flags);
        const Event_History* row = &state->event_history_s[0].Event_History_Items[0];
        assert(strstr(row->event_string, "TGT: 00002002; SRC: 00001001;") != NULL);
        assert(row->category == DSD_EVENT_CATEGORY_VOICE);
        expect_row(row, flags, DSD_EVENT_SEVERITY_INFO);
        dsd_state_ext_free_all(state);
        free(state->event_history_s);
        free(state);
        free(opts);
    }
}

// CRC32 over any packet length (the helper above covers three blocks at most).
static void
crc32_long(uint8_t* bytes, size_t count) {
    assert(count >= 4 && count % 2 == 0);
    uint8_t* bits = calloc(count * 8U, 1);
    assert(bits);
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[(i / 8U) ^ 1U] >> (7U - i % 8U)) & 1U);
    }
    uint32_t crc = ComputeCrc32Bit(bits, (uint32_t)(count * 8U - 32U));
    free(bits);
    for (size_t i = 0; i < 4; ++i) {
        bytes[count - 4 + i] = (uint8_t)(crc >> (24U - i * 8U));
    }
}

static const Event_History*
newest_row(const dsd_state* state, uint8_t slot) {
    return &state->event_history_s[slot].Event_History_Items[1];
}

// Issue #746: a SAP 3 (compressed UDP/IPv4) PDU through the real header, assembler and decoders. `user` octets
// follow the header; `blocks` rate-1/2 blocks carry them, the pad octets the header announces and the CRC32.
static void
send_sap3_poc(dsd_opts* opts, dsd_state* state, const uint8_t* user, size_t user_len, uint8_t blocks, uint8_t poc,
              int payload_ok) {
    uint8_t pdu[48] = {0};
    const size_t total = (size_t)blocks * 12U;
    assert(blocks >= 1 && blocks <= 4 && user_len + 4U <= total && poc < 32U);
    uint8_t hdr[12] = {0x02, 0, 0, 0, 42, 0, 0, 24, (uint8_t)(0x80U | blocks), 0, 0, 0};
    hdr[0] = (uint8_t)(hdr[0] | ((poc & 0x10U) ? 0x10U : 0U));
    hdr[1] = (uint8_t)(0x30U | (poc & 0x0FU));
    DSD_MEMCPY(pdu, user, user_len);
    crc32(pdu, total);
    pdu[total - 1U] ^= (uint8_t)(payload_ok ? 0 : 1);
    header(opts, state, hdr, 1);
    for (uint8_t b = 0; b < blocks; ++b) {
        assemble(opts, state, pdu + (size_t)b * 12U, 12, 0x07, 1);
    }
}

static void
send_sap3(dsd_opts* opts, dsd_state* state, const uint8_t* user, size_t user_len, uint8_t blocks, int payload_ok) {
    send_sap3_poc(opts, state, user, user_len, blocks, (uint8_t)((size_t)blocks * 12U - 4U - user_len), payload_ok);
}

// The same, RC4-encrypted behind a Motorola encryption P_HEAD (DPF 15, MFID 0x10, ALG 1, ENC 1).
static void
send_sap3_rc4(dsd_opts* opts, dsd_state* state, const uint8_t* user, size_t user_len, uint8_t blocks,
              unsigned long long key, uint32_t mi, int ext_ok) {
    uint8_t pdu[48] = {0};
    const size_t total = (size_t)blocks * 12U;
    assert(blocks >= 1 && blocks <= 4 && user_len + 4U <= total);
    const uint8_t poc = (uint8_t)(total - 4U - user_len);
    uint8_t hdr[12] = {0x02, (uint8_t)(0x30U | (poc & 0x0FU)), 0, 0, 42, 0, 0,
                       24,   (uint8_t)(0x80U | (blocks + 1U)), 0, 0, 0};
    uint8_t ext[12] = {
        0x3F, 0x10, 0x11, 0x2A, 0, 0, (uint8_t)(mi >> 24), (uint8_t)(mi >> 16), (uint8_t)(mi >> 8), (uint8_t)mi, 0, 0};
    uint8_t iv[9] = {(uint8_t)(key >> 32), (uint8_t)(key >> 24), (uint8_t)(key >> 16),
                     (uint8_t)(key >> 8),  (uint8_t)key,         (uint8_t)(mi >> 24),
                     (uint8_t)(mi >> 16),  (uint8_t)(mi >> 8),   (uint8_t)mi};
    uint8_t stream[64] = {0};
    rc4_block_output(256, 9, (int)user_len, iv, stream);
    for (size_t i = 0; i < user_len; ++i) {
        pdu[i] = (uint8_t)(user[i] ^ stream[i]);
    }
    crc32(pdu, total);
    header(opts, state, hdr, 1);
    header(opts, state, ext, ext_ok);
    for (uint8_t b = 0; b < blocks; ++b) {
        assemble(opts, state, pdu + (size_t)b * 12U, 12, 0x07, 1);
    }
}

static int
test_sap3_ars_real_path(dsd_opts* opts, dsd_state* state) {
    // The reporter's vector: SPID/DPID 97, ARS Device Registration Ack, refresh 30 min. Nine octets in
    // two rate-1/2 blocks leave eleven pad octets, which must not reach the payload decoder.
    static const uint8_t ack[] = {0x00, 0x00, 0x10, 0x61, 0x61, 0x00, 0x02, 0xBF, 0x01};
    // Fits one block exactly: an ARS Query on the same indices.
    static const uint8_t query[] = {0x00, 0x01, 0x10, 0x61, 0x61, 0x00, 0x01, 0x74};
    int rc = 0;
    opts->event_out_file[0] = '\0';
    opts->dmr_crc_relaxed_default = 0;

    for (uint8_t slot = 0; slot < 2; ++slot) {
        state->currentslot = slot;
        opts->aggressive_framesync = 1;
        uint64_t before = state->event_history_s[slot].push_seq;
        send_sap3(opts, state, ack, sizeof ack, 2, 1);
        expect_event(state, slot, before++, 1, 0, "ARS SRC: 24; DST: 42; ARS Ack: OK; refresh 30 min;");
        assert(newest_row(state, slot)->category == DSD_EVENT_CATEGORY_CONTROL);
        send_sap3(opts, state, query, sizeof query, 1, 1);
        expect_event(state, slot, before++, 1, 0, "ARS Query;");

        // A failed CRC32 is not published in strict mode and is marked when relaxed.
        send_sap3(opts, state, ack, sizeof ack, 2, 0);
        expect_event(state, slot, before, 0, 0, "");
        opts->aggressive_framesync = 0;
        send_sap3(opts, state, ack, sizeof ack, 2, 0);
        expect_event(state, slot, before++, 1, DSD_CRC_FAILED, "ARS Ack: OK; refresh 30 min;");

        // RC4 with the key decrypts to the same ARS ack; without it the PDU stays an encrypted notice.
        opts->aggressive_framesync = 1;
        // The slot's own RC4/DES key register: slot 2 reads RR, not R.
        unsigned long long* slot_rc4 = (slot == 0) ? &state->R : &state->RR;
        *slot_rc4 = 0x0123456789ULL;
        const unsigned long long rc4_value = *slot_rc4;
        send_sap3_rc4(opts, state, ack, sizeof ack, 2, rc4_value, 0x11223344U, 1);
        expect_event(state, slot, before++, 1, 0, "ARS Ack: OK; refresh 30 min;");
        // An unverified encryption header is a failure: strict mode publishes nothing, relaxed marks it.
        send_sap3_rc4(opts, state, ack, sizeof ack, 2, rc4_value, 0x11223344U, 0);
        expect_event(state, slot, before, 0, 0, "");
        opts->aggressive_framesync = 0;
        send_sap3_rc4(opts, state, ack, sizeof ack, 2, rc4_value, 0x11223344U, 0);
        expect_event(state, slot, before++, 1, DSD_CRC_FAILED, "ARS Ack");
        opts->aggressive_framesync = 1;
        state->R = 0;
        state->RR = 0;
        send_sap3_rc4(opts, state, ack, sizeof ack, 2, rc4_value, 0x11223344U, 1);
        expect_event(state, slot, before++, 1, 0, "ENC PDU");
        assert(state->event_crc_invalid[slot] == 0U);
    }
    state->currentslot = 0;
    return rc;
}

// Compressed LRRP on an extended-header port and on an --lrrp-extra-port port: a clean packet appends one
// location row, a CRC32-failed one none.
static int
test_sap3_lrrp_location_rows(dsd_opts* opts, dsd_state* state) {
    // POINT_2D response, as DMR_LRRP_EVENT_CRC_GATING sends it over IPv4: lat 11.25, lon 45.
    static const uint8_t lrrp_doc[] = {0x07, 11, 0x22, 0, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "dmr-sap3-lrrp");
    if (fd < 0 || dsd_close(fd) != 0) {
        return 1;
    }
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", path);
    opts->lrrp_file_output = 1;
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    opts->lrrp_extra_ports[0] = 6001U;
    opts->lrrp_extra_port_count = 1;
    state->currentslot = 0;
    int rc = 0;
    for (int port = 0; port < 2 && rc == 0; ++port) {
        uint8_t user[32] = {0x00, 0x20, 0x00, 0x3F, 0x00, 0x0F, 0xA1};
        if (port == 1) {
            user[5] = 0x17;
            user[6] = 0x71;
        }
        DSD_MEMCPY(user + 7, lrrp_doc, sizeof lrrp_doc);
        for (int corrupt = 0; corrupt <= 1; ++corrupt) {
            int before = count_location_rows(path);
            send_sap3(opts, state, user, 7U + sizeof lrrp_doc, 3, !corrupt);
            int after = count_location_rows(path);
            int expected = corrupt ? 0 : 1;
            if (before < 0 || after < 0 || after != before + expected) {
                DSD_FPRINTF(stderr, "\nSAP 3 LRRP port %d %s -L rows: expected %d new, before=%d after=%d\n", port,
                            corrupt ? "corrupt" : "clean", expected, before, after);
                rc = 1;
                break;
            }
        }
    }
    assert(state->event_crc_invalid[0] == 0U);
    opts->lrrp_file_output = 0;
    opts->lrrp_extra_port_count = 0;
    opts->lrrp_extra_ports[0] = 0;
    opts->dmr_crc_relaxed_default = 0;
    if (dsd_remove_file(path) != 0) {
        rc = 1;
    }
    return rc;
}

// Issue #800 spec 2.3 step 3: a position report is admitted against the reception its packet's data header was heard
// on. A retune completed between the header and the last block refuses it (no -L row); the same packet without one
// is admitted. `retune` advances the tuning generation before the last block.
static void
send_lrrp_packet(dsd_opts* opts, dsd_state* state, int retune) {
    // Compressed UDP/IPv4 on the LRRP port with a POINT_2D response (lat 11.25, lon 45), in three blocks.
    static const uint8_t lrrp_doc[] = {0x07, 11, 0x22, 0, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};
    uint8_t pdu[36] = {0x00, 0x20, 0x00, 0x3F, 0x00, 0x0F, 0xA1};
    DSD_MEMCPY(pdu + 7, lrrp_doc, sizeof lrrp_doc);
    const uint8_t poc = (uint8_t)(sizeof pdu - 4U - 7U - sizeof lrrp_doc);
    uint8_t hdr[12] = {(uint8_t)(0x02U | ((poc & 0x10U) ? 0x10U : 0U)),
                       (uint8_t)(0x30U | (poc & 0x0FU)),
                       0,
                       0,
                       42,
                       0,
                       0,
                       24,
                       0x83,
                       0,
                       0,
                       0};
    crc32(pdu, sizeof pdu);
    header(opts, state, hdr, 1);
    for (size_t b = 0; b < 3U; ++b) {
        if (retune && b == 2U) {
            dsd_trunk_tuning_generation_advance();
        }
        assemble(opts, state, pdu + b * 12U, 12, 0x07, 1);
    }
}

// The same for an MNIS LOCN report: a standard header, the DPF 15 MNIS extension, then three data blocks; @p corrupt
// fails the packet CRC32.
static void
send_locn_packet_crc(dsd_opts* opts, dsd_state* state, int retune, int group, int corrupt) {
    static const uint8_t locn[] = "A123456070826N2230.0000E04500.0000";
    uint8_t pdu[46] = {0x1F, 0x10, 0x02, 0x01, 0x01, 0x00, 0x01};
    DSD_MEMCPY(pdu + 7, locn, sizeof locn - 1U);
    // 46 octets less the 7-octet MNIS header, the report and the CRC32: one pad octet.
    uint8_t hdr[12] = {(uint8_t)(group ? 0x82U : 0x02U), 0x91, 0, 0, 42, 0, 0, 24, 0x84, 0, 0, 0};
    uint8_t ext[12] = {0};
    // The MNIS CRC32 leaves out the first three octets and the one before the CRC (dmr_block_type1_update_crc()).
    uint8_t span[42] = {0};
    DSD_MEMCPY(span, pdu + 3, 38);
    crc32(span, sizeof span);
    DSD_MEMCPY(pdu + 42, span + 38, 4);
    pdu[45] ^= (uint8_t)(corrupt ? 1U : 0U);
    DSD_MEMCPY(ext, pdu, 10);
    header(opts, state, hdr, 1);
    header(opts, state, ext, 1);
    for (size_t b = 0; b < 3U; ++b) {
        if (retune && b == 2U) {
            dsd_trunk_tuning_generation_advance();
        }
        assemble(opts, state, pdu + 10U + b * 12U, 12, 0x07, 1);
    }
}

static void
send_locn_packet_to(dsd_opts* opts, dsd_state* state, int retune, int group) {
    send_locn_packet_crc(opts, state, retune, group, 0);
}

static void
send_locn_packet(dsd_opts* opts, dsd_state* state, int retune) {
    send_locn_packet_to(opts, state, retune, 0);
}

// Issue #800, fail closed: a position report whose packet failed its check (accepted under -F) prints only that its
// position was suppressed, never a part of it: an MNIS LOCN report's text, coordinates and time stay off the console
// unless the payload option (-Z) asks for the packet's content. A clean packet prints them.
static int
test_failed_locn_prints_no_content(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    for (int run = 0; run < 3; run++) {
        const int corrupt = run < 2;
        opts->payload = run == 1 ? 1 : 0;
        dsd_test_capture_stderr cap;
        char out[8192];
        out[0] = '\0';
        if (dsd_test_capture_stderr_begin(&cap, "dmr_failed_locn") != 0) {
            return 1;
        }
        send_locn_packet_crc(opts, state, 0, 0, corrupt);
        dsd_test_capture_stderr_end(&cap);
        if (dsd_test_capture_stderr_read(&cap, out, sizeof out) != 0) {
            return 1;
        }
        const int shows = strstr(out, "LOCN Text:") != NULL || strstr(out, "2230") != NULL
                          || strstr(out, "04500") != NULL || strstr(out, "12:34:56") != NULL;
        const int want = !corrupt || opts->payload == 1;
        if (shows != want || (corrupt && strstr(out, "Position suppressed (CRC ERR)") == NULL)) {
            DSD_FPRINTF(stderr, "\nLOCN %s, -Z %d: content shown %d (want %d): %s\n", corrupt ? "CRC ERR" : "clean",
                        opts->payload, shows, want, out);
            rc = 1;
        }
    }
    opts->payload = 0;
    opts->aggressive_framesync = 1;
    return rc;
}

/* The newest kept position report, or a zeroed one. */
static dsd_position_fix
newest_kept_position(dsd_state* state) {
    static dsd_position_fix kept[64];
    dsd_position_feed_meta meta;
    const int n = dsd_position_feed_copy_since(state, 0U, kept, 64U, &meta);
    dsd_position_fix none;
    DSD_MEMSET(&none, 0, sizeof none);
    return n > 0 ? kept[n - 1] : none;
}

// Issue #800: a position report's group flag is the checked data header's G/I bit. The MNIS extension header (DPF 15)
// that follows a group-addressed header clears the decryption-key lookup's group qualifier; the LOCN report still
// names its talkgroup as a group. So does an LRRP report whose qualifier was cleared after its header.
static int
test_position_group_from_checked_header(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    if (dsd_position_feed_start(state) != 0) {
        return 1;
    }
    for (int group = 0; group <= 1; group++) {
        send_locn_packet_to(opts, state, 0, group);
        const dsd_position_fix locn = newest_kept_position(state);
        const int marked = (locn.flags & DSD_POS_FLAG_TARGET_GROUP) != 0U;
        if (locn.kind != DSD_POS_DMR_LOCN || locn.target_id != 42U || marked != group) {
            DSD_FPRINTF(stderr, "\nMNIS LOCN %s: kind %u target %u group flag %d\n", group ? "group" : "individual",
                        (unsigned)locn.kind, (unsigned)locn.target_id, marked);
            rc = 1;
        }
    }
    // A group-addressed LRRP header, its decryption-key qualifier cleared before the blocks arrive.
    static const uint8_t lrrp_doc[] = {0x07, 11, 0x22, 0, 0x66, 0x10, 0, 0, 0, 0x30, 0, 0, 0};
    uint8_t pdu[36] = {0x00, 0x20, 0x00, 0x3F, 0x00, 0x0F, 0xA1};
    DSD_MEMCPY(pdu + 7, lrrp_doc, sizeof lrrp_doc);
    const uint8_t poc = (uint8_t)(sizeof pdu - 4U - 7U - sizeof lrrp_doc);
    uint8_t hdr[12] = {(uint8_t)(0x82U | ((poc & 0x10U) ? 0x10U : 0U)),
                       (uint8_t)(0x30U | (poc & 0x0FU)),
                       0,
                       0,
                       42,
                       0,
                       0,
                       24,
                       0x83,
                       0,
                       0,
                       0};
    crc32(pdu, sizeof pdu);
    header(opts, state, hdr, 1);
    state->dmr_data_target_is_group[0] = 0U;
    for (size_t b = 0; b < 3U; ++b) {
        assemble(opts, state, pdu + b * 12U, 12, 0x07, 1);
    }
    const dsd_position_fix lrrp = newest_kept_position(state);
    if (lrrp.kind != DSD_POS_DMR_LRRP || lrrp.target_id != 42U || (lrrp.flags & DSD_POS_FLAG_TARGET_GROUP) == 0U) {
        DSD_FPRINTF(stderr, "\nLRRP group header: kind %u target %u flags %04X\n", (unsigned)lrrp.kind,
                    (unsigned)lrrp.target_id, (unsigned)lrrp.flags);
        rc = 1;
    }
    return rc;
}

static int
test_position_origin_across_retune(dsd_opts* opts, dsd_state* state) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "dmr-position-origin");
    if (fd < 0 || dsd_close(fd) != 0) {
        return 1;
    }
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", path);
    opts->lrrp_file_output = 1;
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    int rc = 0;
    for (int kind = 0; kind < 2 && rc == 0; ++kind) {
        for (int retune = 0; retune <= 1; ++retune) {
            int before = count_location_rows(path);
            if (kind == 0) {
                send_lrrp_packet(opts, state, retune);
            } else {
                send_locn_packet(opts, state, retune);
            }
            int after = count_location_rows(path);
            int expected = retune ? 0 : 1;
            if (before < 0 || after < 0 || after != before + expected) {
                DSD_FPRINTF(stderr, "\n%s %s -L rows: expected %d new, before=%d after=%d\n", kind ? "LOCN" : "LRRP",
                            retune ? "after a retune" : "clean", expected, before, after);
                rc = 1;
                break;
            }
        }
    }
    opts->lrrp_file_output = 0;
    if (dsd_remove_file(path) != 0) {
        rc = 1;
    }
    return rc;
}

/* One MNIS packet through the real headers and assembler: a standard header (@p poc pad octets), the DPF 15 MNIS
 * extension carrying octets 0-9, then @p blocks rate-1/2 blocks. @p pdu holds 10 + 12 x @p blocks octets: the 7-octet
 * MNIS header, the service payload, the pad octets, the octet before the CRC32 and the CRC32, which this computes over
 * Motorola's span (octets 3 up to that octet, dmr_block_type1_update_crc()). @p corrupt fails it. */
static void
send_mnis_packet(dsd_opts* opts, dsd_state* state, uint8_t* pdu, size_t blocks, uint8_t poc, int corrupt) {
    const size_t total = 10U + 12U * blocks;
    assert(blocks >= 1U && blocks <= 30U && poc < 32U);
    uint8_t span[384];
    assert(total - 4U <= sizeof span);
    DSD_MEMCPY(span, pdu + 3, total - 8U);
    crc32_long(span, total - 4U);
    DSD_MEMCPY(pdu + total - 4U, span + total - 8U, 4);
    pdu[total - 1U] ^= (uint8_t)(corrupt ? 1U : 0U);
    uint8_t hdr[12] = {(uint8_t)(0x02U | ((poc & 0x10U) ? 0x10U : 0U)),
                       (uint8_t)(0x90U | (poc & 0x0FU)),
                       0,
                       0,
                       42,
                       0,
                       0,
                       24,
                       (uint8_t)(0x80U | (blocks + 1U)),
                       0,
                       0,
                       0};
    uint8_t ext[12] = {0};
    DSD_MEMCPY(ext, pdu, 10);
    header(opts, state, hdr, 1);
    header(opts, state, ext, 1);
    for (size_t b = 0; b < blocks; ++b) {
        assemble(opts, state, pdu + 10U + b * 12U, 12, 0x07, 1);
    }
}

/* Issue #800, fail closed: Motorola's compressed MNIS data leaves the octet just before the CRC32 out of the CRC, so it
 * is never payload. With no pad octets it follows the LOCN text directly; a longitude whose fourth fraction digit would
 * be that octet is cut short, and the report gives no position whatever the octet holds (with it, 0 read as 45 E and
 * 9 as 45.0000150 E). The same report with its last digit inside the checked span gives its position. */
static int
test_mnis_unchecked_trailer(dsd_opts* opts, dsd_state* state) {
    static const uint8_t cut[] = " A123456070826N2230.0000E04500.000";
    static const uint8_t whole[] = "A123456070826N2230.0000E04500.0000";
    static const uint8_t trailers[] = {0x30, 0x39};
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    opts->payload = 0;
    state->currentslot = 0;
    int rc = 0;
    for (size_t t = 0; t < 3U; ++t) {
        const int checked = t == 2U;
        uint8_t pdu[46] = {0x1F, 0x10, 0x02, 0x01, 0x01, 0x00, 0x01};
        // Octets 7-40; octet 41 is the one the CRC leaves out.
        DSD_MEMCPY(pdu + 7, checked ? whole : cut, sizeof whole - 1U);
        pdu[41] = checked ? 0x00 : trailers[t];
        const uint64_t before = state->event_history_s[0].push_seq;
        send_mnis_packet(opts, state, pdu, 3U, 0U, 0);
        const Event_History* notice = newest_row(state, 0);
        const int ok = state->event_history_s[0].push_seq == before + 1U
                       && (checked ? notice->pos.valid == 1U && notice->pos.lon_e7 == 450000000
                                   : notice->pos.valid == 0U && notice->gps_s[0] == '\0');
        if (!ok) {
            DSD_FPRINTF(stderr, "\nMNIS LOCN, %s %02X: position valid %u (%d, %d)\n",
                        checked ? "last digit checked, trailer" : "last digit in the unchecked octet", pdu[41],
                        (unsigned)notice->pos.valid, notice->pos.lat_e7, notice->pos.lon_e7);
            rc = 1;
        }
    }
    return rc;
}

/* Issue #800, fail closed: a checked MNIS LOCN report's text is a position in any form, so the console shows it only
 * once its position was admitted, or with -Z. A clean packet whose position admission refuses (0, 0) prints only that
 * the position was suppressed. */
static int
test_mnis_locn_text_needs_admission(dsd_opts* opts, dsd_state* state) {
    static const char* const reports[] = {"A123456070826N0000.0000E00000.0000", "A123456070826N2230.0000E04500.0000"};
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->currentslot = 0;
    int rc = 0;
    for (size_t r = 0; r < 2U; ++r) {
        for (int payload = 0; payload <= 1; ++payload) {
            opts->payload = payload;
            uint8_t pdu[46] = {0x1F, 0x10, 0x02, 0x01, 0x01, 0x00, 0x01};
            DSD_MEMCPY(pdu + 7, reports[r], strlen(reports[r]));
            dsd_test_capture_stderr cap;
            char out[8192];
            out[0] = '\0';
            if (dsd_test_capture_stderr_begin(&cap, "dmr_locn_text_admission") != 0) {
                return 1;
            }
            send_mnis_packet(opts, state, pdu, 3U, 1U, 0);
            dsd_test_capture_stderr_end(&cap);
            if (dsd_test_capture_stderr_read(&cap, out, sizeof out) != 0) {
                return 1;
            }
            const int shows = strstr(out, "LOCN Text:") != NULL;
            const int want = r == 1U || payload == 1;
            if (shows != want || (r == 0U && strstr(out, "Position suppressed (not usable)") == NULL)) {
                DSD_FPRINTF(stderr, "\nLOCN %s, -Z %d: text shown %d (want %d): %s\n", r == 0U ? "(0, 0)" : "admitted",
                            payload, shows, want, out);
                rc = 1;
            }
        }
    }
    opts->payload = 0;
    return rc;
}

/* An MNIS LRRP response document of more than 150 octets: a point-2d (11.25, 45) near its start, 150 one-octet
 * tokens, then a circle-2d (22.5, 22.5) with a 10 m radius, which ranks above the point. @p declared_extra adds to the
 * document length it declares (a document the payload holds only part of). Returns the octets used. */
static size_t
build_long_lrrp(uint8_t* pdu, size_t cap, uint32_t declared_extra) {
    static const uint8_t point[] = {0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};
    static const uint8_t circle[] = {0x51, 0x20, 0, 0, 0, 0x10, 0, 0, 0, 0x0A, 0x00};
    const size_t filler = 150U;
    const uint32_t doc_len = (uint32_t)(sizeof point + filler + sizeof circle) + declared_extra;
    assert(3U + sizeof point + filler + sizeof circle <= cap);
    size_t n = 0;
    pdu[n++] = 0x07;
    pdu[n++] = (uint8_t)(0x80U | (doc_len >> 7));
    pdu[n++] = (uint8_t)(doc_len & 0x7FU);
    DSD_MEMCPY(pdu + n, point, sizeof point);
    n += sizeof point;
    DSD_MEMSET(pdu + n, 0x38, filler); // opaque one-octet tokens
    n += filler;
    DSD_MEMCPY(pdu + n, circle, sizeof circle);
    n += sizeof circle;
    return n;
}

/* Issue #800, fail closed: an MNIS LRRP document is parsed whole, however long, and the best-ranked shape gives the
 * position (here the circle past octet 150, never the point before it); a document that declares more than the
 * checked payload holds gives no position. */
static int
test_mnis_long_lrrp_document(dsd_opts* opts, dsd_state* state) {
    enum { kBlocks = 16 };

    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    opts->payload = 0;
    state->currentslot = 0;
    int rc = 0;
    for (uint32_t extra = 0; extra <= 5U; extra += 5U) {
        uint8_t pdu[10U + 12U * kBlocks] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0x00, 0x01};
        const size_t doc = build_long_lrrp(pdu + 7, sizeof pdu - 7U - 5U, extra);
        const uint8_t poc = (uint8_t)(sizeof pdu - 7U - doc - 5U);
        const uint64_t before = state->event_history_s[0].push_seq;
        send_mnis_packet(opts, state, pdu, kBlocks, poc, 0);
        const Event_History* notice = newest_row(state, 0);
        const int emitted = state->event_history_s[0].push_seq == before + 1U;
        const int circle =
            notice->pos.valid == 1U && notice->pos.lat_e7 == 225000000 && notice->pos.lon_e7 == 225000000;
        const int none = notice->pos.valid == 0U && notice->gps_s[0] == '\0';
        if (!emitted || (extra == 0U ? !circle : !none)) {
            DSD_FPRINTF(stderr, "\nLong MNIS LRRP (declared +%u): emitted %d, position valid %u (%d, %d)\n",
                        (unsigned)extra, emitted, (unsigned)notice->pos.valid, notice->pos.lat_e7, notice->pos.lon_e7);
            rc = 1;
        }
    }
    return rc;
}

/* Issue #800, fail closed: a data header whose pad octet count is more than its packet's blocks hold after the CRC32
 * leaves no user data, so a checked packet's octets never reach a position decoder under lengths that disagree. Two
 * rate-1/2 blocks carry 20 octets after the CRC32 (the MNIS header's 7 and Motorola's unchecked octet less): a
 * compressed UDP/IPv4 LRRP report (SAP 3) and an MNIS LRRP report each give their position with the pad count that
 * fits, and none, in a notice or -L, when the header declares 31 pad octets. */
static int
test_impossible_padding_gives_no_position(dsd_opts* opts, dsd_state* state) {
    static const uint8_t lrrp_doc[] = {0x07, 11, 0x22, 0, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "dmr-impossible-poc");
    if (fd < 0 || dsd_close(fd) != 0) {
        return 1;
    }
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", path);
    opts->lrrp_file_output = 1;
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    opts->payload = 0;
    state->currentslot = 0;
    int rc = 0;
    for (int mnis = 0; mnis <= 1; ++mnis) {
        for (int impossible = 0; impossible <= 1; ++impossible) {
            const int rows_before = count_location_rows(path);
            const uint64_t before = state->event_history_s[0].push_seq;
            if (mnis) {
                uint8_t pdu[34] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0x00, 0x01};
                DSD_MEMCPY(pdu + 7, lrrp_doc, sizeof lrrp_doc);
                send_mnis_packet(opts, state, pdu, 2U, impossible ? 31U : 9U, 0);
            } else {
                uint8_t user[20] = {0x00, 0x20, 0x00, 0x3F, 0x00, 0x0F, 0xA1};
                DSD_MEMCPY(user + 7, lrrp_doc, sizeof lrrp_doc);
                send_sap3_poc(opts, state, user, sizeof user, 2, impossible ? 31U : 0U, 1);
            }
            const int rows = count_location_rows(path) - rows_before;
            const Event_History* notice = newest_row(state, 0);
            const int emitted = state->event_history_s[0].push_seq == before + 1U;
            const int located = notice->pos.valid == 1U && notice->pos.lat_e7 == 112500000
                                && notice->pos.lon_e7 == 450000000 && rows == 1;
            // SAP 3 has no datagram left to decode, so it adds no notice; an MNIS packet's notice names its endpoints.
            const int none =
                rows == 0 && (!emitted || (notice->pos.valid == 0U && notice->gps_s[0] == '\0')) && emitted == mnis;
            if (rows_before < 0 || (impossible ? !none : !(located && emitted))) {
                DSD_FPRINTF(stderr, "\n%s LRRP, %s pad count: emitted %d, -L rows %d, position valid %u (%d, %d)\n",
                            mnis ? "MNIS" : "SAP 3", impossible ? "impossible" : "fitting", emitted, rows,
                            (unsigned)notice->pos.valid, notice->pos.lat_e7, notice->pos.lon_e7);
                rc = 1;
            }
        }
    }
    opts->lrrp_file_output = 0;
    if (dsd_remove_file(path) != 0) {
        rc = 1;
    }
    return rc;
}

/* Issue #800, fail closed: the LRRP summary is the packet's notice text, so it carries the speed and heading of an
 * admitted report only. A report whose packet failed its CRC32 (decoded under -F) shows neither, with -Z or without;
 * the explicit payload diagnostics keep them under -Z. The speed is shown as the record keeps it, in 0.1 km/h steps:
 * 3/128 m/s (0.084 km/h) reads 0.1 km/h, not 0.10. */
static int
test_lrrp_summary_motion(dsd_opts* opts, dsd_state* state) {
    // POINT_2D (11.25, 45), speed 10 m/s (36 km/h) or 3/128 m/s, direction 45 x 2 degrees.
    static const struct {
        uint8_t speed_whole;
        uint8_t speed_frac;
        const char* shown;
    } speeds[] = {{0x0A, 0, " 36.0 km/h"}, {0x00, 3, " 0.1 km/h"}};

    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    state->currentslot = 0;
    int rc = 0;
    for (size_t sp = 0; sp < sizeof speeds / sizeof speeds[0]; ++sp) {
        const uint8_t lrrp_doc[] = {
            0x07, 16, 0x22, 0, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0, 0x6C, speeds[sp].speed_whole, speeds[sp].speed_frac,
            0x56, 45};
        for (int corrupt = 0; corrupt <= 1; ++corrupt) {
            for (int payload = 0; payload <= 1; ++payload) {
                opts->payload = payload;
                uint8_t user[32] = {0x00, 0x20, 0x00, 0x3F, 0x00, 0x0F, 0xA1};
                DSD_MEMCPY(user + 7, lrrp_doc, sizeof lrrp_doc);
                const uint64_t before = state->event_history_s[0].push_seq;
                send_sap3(opts, state, user, 7U + sizeof lrrp_doc, 3, !corrupt);
                const Event_History* notice = newest_row(state, 0);
                const int motion = strstr(notice->event_string, "km/h") != NULL
                                   || strstr(state->dmr_lrrp_gps[0], "km/h") != NULL
                                   || strstr(state->dmr_lrrp_gps[0], " 90") != NULL;
                const int want = !corrupt;
                if (state->event_history_s[0].push_seq != before + 1U || motion != want
                    || (want && strstr(notice->event_string, speeds[sp].shown) == NULL)) {
                    DSD_FPRINTF(stderr, "\nLRRP summary, %s, -Z %d: motion %d (want %d, '%s'): '%s'\n",
                                corrupt ? "CRC ERR" : "clean", payload, motion, want, speeds[sp].shown,
                                notice->event_string);
                    rc = 1;
                }
            }
        }
    }
    opts->payload = 0;
    opts->dmr_crc_relaxed_default = 0;
    opts->aggressive_framesync = 1;
    return rc;
}

// A confirmed packet may announce 127 blocks (Blocks to Follow is 7 bits). Every block's CRC9 verdict counts,
// the 127th included; it used to be written past its row and left out of the packet's verdict.
static int
test_confirmed_127_blocks(dsd_opts* opts, dsd_state* state) {
    enum { kBlocks = 127 };

    uint8_t* payload = calloc((size_t)kBlocks * 10U, 1);
    assert(payload);
    payload[0] = 0x11;
    crc32_long(payload, (size_t)kBlocks * 10U);
    // FSN 1000: a confirmed whole message (TS 102 361-1 table 9.38), so the packet is decoded and published.
    uint8_t hdr[12] = {0x03, 0x50, 0, 0, 42, 0, 0, 24, (uint8_t)(0x80U | kBlocks), 0x08, 0, 0};
    int rc = 0;
    opts->event_out_file[0] = '\0';
    opts->dmr_crc_relaxed_default = 0;
    for (uint8_t slot = 0; slot < 2; ++slot) {
        state->currentslot = slot;
        for (int last_ok = 0; last_ok <= 1; ++last_ok) {
            opts->aggressive_framesync = 1;
            uint64_t before = state->event_history_s[slot].push_seq;
            const uint8_t other_header_verdict = state->data_block_crc_valid[slot ^ 1U][0];
            header(opts, state, hdr, 1);
            for (int b = 0; b < kBlocks; ++b) {
                send_confirmed_block(opts, state, (uint8_t)b, payload + (size_t)b * 10U, b < kBlocks - 1 || last_ok, 0);
            }
            assert(state->data_block_crc_valid[slot ^ 1U][0] == other_header_verdict);
            // Strict mode publishes the packet only when every block's CRC9 passed.
            expect_event(state, slot, before, last_ok ? 1 : 0, 0, "Unknown PDU");
        }
    }
    state->currentslot = 0;
    free(payload);
    return rc;
}

/* Discussion #980: how each header of the captured MNIS LRRP packet arrives. */
enum { HDR_FAILED = 0, HDR_CHECKED = 1, HDR_RAS = 2 };

static void
send_header_as(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12], int how) {
    if (how == HDR_RAS) {
        send_ras_header(opts, state, bytes);
        return;
    }
    uint8_t copy[12];
    DSD_MEMCPY(copy, bytes, sizeof copy);
    header(opts, state, copy, how); // the slot's next burst, as send_burst_bits() sends the RAS one
}

/* One data block of an MNIS case, as the slot's next burst. */
static void
send_case_block(dsd_opts* opts, dsd_state* state, uint8_t block[12]) {
    state->symbol_clock += 288U;
    dmr_block_assembler(opts, state, block, 12, 0x07, 1);
}

typedef struct {
    int std;            // the standard header (DPF 2, SAP 9, target 100, source 1090)
    int ext;            // the MNIS extension (DPF 15, SAP 1, MFID 0x10)
    int corrupt;        // flip a payload octet the CRC32 covers
    int ext_mfid;       // the extension's MFID (0x10 Motorola)
    int std_byte0;      // replace the standard header's first octet (-1: 0x02, unconfirmed DPF 2, pad bit clear)
    int std_byte1;      // replace its second octet (-1: SAP 9 and the pad count's low bits)
    int second_ext;     // send the extension twice
    int block_first;    // send the first data block before the extension
    int encrypted;      // mark the slot's packet data encrypted
    uint8_t outer;      // the scope the blocks are dispatched in
    const uint8_t* doc; // replace the document at stored octet 7 (NULL: the captured one)
    size_t doc_len;     // its length, at most 35 (35: its last octet is the one the CRC32 leaves out)
    uint8_t service;    // the MNIS service octet (0x11 LRRP, 0x01 LOCN)
    uint8_t ext_opcode; // the extension's opcode (0x02 compressed data)
    int pad_delta;      // added to the pad count the document leaves
    int air_ts2;        // the single-slot lane carries air slot 2 (decoded on lane 0)
    int enc_phead;      // a Motorola encryption P_HEAD (RC4, key loaded) before (1) or after (2) the extension
    int interrupt;      // another burst on the slot: a checked terminator (1) or a PI header (2) before the extension,
                        // an idle burst after it (3); a burst the decoder missed before the extension (4)
    int slip;           // symbols the extension arrives late, within a slot's grid slip
    int timeline;       // before the extension, at the next burst's spacing: a new symbol timeline (1) or carrier (2)
    int sack;           // the standard header is a SACK (DPF 1, class 2, type 0) with SAP 4 and two C_RDATA: armed,
                        // announcing no proprietary header
} mnis_ras_case;

/* A checked group-call terminator (TG 2002, SRC 1001: RS(12,9) under the terminator mask), a PI header or an idle
   burst on slot 1: each ends the packet being sent there. */
static void
send_interrupting_burst(dsd_opts* opts, dsd_state* state, int kind) {
    uint8_t word[12] = {0, 0, 0, 0, 7, 0xD2, 0, 3, 0xE9, 0, 0, 0};
    uint8_t databurst = 0x09;
    if (kind == 1) {
        dmr_test_encode_rs_12_9(word, word + 9);
        for (size_t i = 9; i < 12; ++i) {
            word[i] ^= 0x99U;
        }
        databurst = 0x02;
    } else if (kind == 2) {
        DSD_MEMSET(word, 0, sizeof word);
        databurst = 0x00;
    } else {
        DSD_MEMSET(word, 0, sizeof word);
    }
    uint8_t bits[96];
    dsd_unpack_bytes_to_bits(word, sizeof word, bits, sizeof bits, sizeof word);
    state->currentslot = 0;
    send_burst_bits(opts, state, bits, k_no_reserved, databurst);
    state->currentslot = 0;
}

/* Encrypts octets 3 to 32 of a 46-octet MNIS packet in place with the RC4 keystream the decoder uses for it
   (dmr_block_crypto.c): key 0123456789, MI 11223344, 256 octets dropped. */
static void
rc4_encrypt_mnis(uint8_t pdu[46], size_t pad) {
    static const uint8_t iv[9] = {0x01, 0x23, 0x45, 0x67, 0x89, 0x11, 0x22, 0x33, 0x44};
    uint8_t stream[64];
    const int len = 46 - 4 - (int)pad - 3;
    assert(len > 0 && (size_t)len <= sizeof stream);
    rc4_block_output(256, 9, len, iv, stream);
    for (int i = 0; i < len; ++i) {
        pdu[3 + i] ^= stream[i];
    }
}

/* A whole LRRP response with POINT_2D (11.25 N, 45 E) that fits the three blocks alone (stored octets 7-30), for a
   packet whose extension header stores nothing. */
static const uint8_t k_lrrp_short[24] = {0x07, 22,   0x22, 0x00, 0x66, 0x10, 0,    0,    0,    0x20, 0,    0,
                                         0,    0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38};

/* A DPF 15 extension of another MFID stores nothing, so the three blocks alone are the packet: here they are built to
   look like an MNIS LRRP packet anyway (Motorola's prefix and compressed span, a whole report and a matching CRC32).
   Returns the number of notices it added. */
static uint64_t
send_mnis_lookalike(dsd_opts* opts, dsd_state* state, int std_how, int ext_how) {
    uint8_t pdu[36] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32};
    DSD_MEMCPY(pdu + 7, k_lrrp_short, sizeof k_lrrp_short);
    uint8_t span[32];
    DSD_MEMCPY(span, pdu + 3, 28U); // octets 3-30; octet 31 is the one Motorola's CRC32 leaves out
    crc32(span, 32U);
    DSD_MEMCPY(pdu + 32, span + 28, 4U);
    const uint8_t hdr[12] = {0x02, 0x91, 0, 0, 0x64, 0, 0x04, 0x42, 0x84, 0, 0, 0};
    const uint8_t ext[12] = {0x1F, 0x68, 0x02, 0x01, 0x11, 0xF7, 0x32, 0, 0, 0, 0, 0};
    const uint64_t before = state->event_history_s[0].push_seq;
    send_header_as(opts, state, hdr, std_how);
    send_header_as(opts, state, ext, ext_how);
    for (size_t b = 0; b < 3U; ++b) {
        send_case_block(opts, state, pdu + b * 12U);
    }
    return state->event_history_s[0].push_seq - before;
}

/* The captured packet of send_captured_mnis() with its headers sent as the case says. Stored, it is the extension's
   first ten octets and the three blocks: the document at octets 7-32, pad octets 33-41 (41 is the octet Motorola's
   CRC32 leaves out) and the CRC32 at 42-45. A replaced document moves the pad count with it and gets its CRC32
   recomputed over Motorola's span. Returns the number of notices the packet added. */
static uint64_t
send_mnis_ras_case(dsd_opts* opts, dsd_state* state, const mnis_ras_case* c) {
    uint8_t pdu[46] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32, 0x0D, 0x18, 0x23, 0x41, 0x34, 0x1F, 0x9A, 0x36, 0x71,
                       0xCF, 0x51, 0x49, 0x22, 0x23, 0x00, 0x0F, 0xA0, 0x02, 0x0E, 0x21, 0x26, 0x6C, 0x00, 0x25, 0x56,
                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0xE8, 0x1D, 0x14};
    size_t pad = 9U;
    pdu[2] = c->ext_opcode;
    pdu[4] = c->service;
    if (c->doc != NULL) {
        assert(c->doc_len >= 2U && c->doc_len <= 35U);
        DSD_MEMSET(pdu + 7, 0, 35U);
        DSD_MEMCPY(pdu + 7, c->doc, c->doc_len);
        pad = 35U - c->doc_len;
    }
    if (c->enc_phead) {
        rc4_encrypt_mnis(pdu, pad); // the CRC32 covers the ciphertext
    }
    if (c->ext_opcode != 0x02U) {
        // Not Motorola's compressed span: the CRC32 matches over the standard span instead.
        crc32(pdu, sizeof pdu);
    } else if (c->doc != NULL || c->service != 0x11U || c->enc_phead) {
        uint8_t span[42];
        DSD_MEMCPY(span, pdu + 3, 38U); // octets 3-40
        crc32(span, sizeof span);
        DSD_MEMCPY(pdu + 42, span + 38, 4U);
    }
    const int padded = (int)pad + c->pad_delta;
    assert(padded >= 0 && padded < 32);
    pad = (size_t)padded;
    uint8_t hdr[12] = {(uint8_t)(0x02U | ((pad & 0x10U) ? 0x10U : 0U)),
                       (uint8_t)(0x90U | (pad & 0x0FU)),
                       0,
                       0,
                       0x64,
                       0,
                       0x04,
                       0x42,
                       (uint8_t)(c->enc_phead ? 0x85U : 0x84U),
                       0,
                       0,
                       0};
    // RC4 (ALG 1, ENC 1), key ID 0x2A, MI 11223344; the key is loaded, so the packet is decrypted.
    const uint8_t enc[12] = {0x3F, 0x10, 0x11, 0x2A, 0, 0, 0x11, 0x22, 0x33, 0x44, 0, 0};
    if (c->std_byte0 >= 0) {
        hdr[0] = (uint8_t)c->std_byte0;
    }
    if ((hdr[0] & 0x0FU) == 0x03U) {
        hdr[9] = 0x08U; // a confirmed whole message is the single fragment 1000 (TS 102 361-1 table 9.38)
    }
    if (c->std_byte1 >= 0) {
        hdr[1] = (uint8_t)c->std_byte1;
    }
    if (c->sack) {
        hdr[0] = 0x01U;                               // DPF 1
        hdr[1] = (uint8_t)(0x40U | (hdr[1] & 0x0FU)); // SAP 4 (IP based): announces no proprietary header
        hdr[8] = 0x02U;                               // BF 2: two C_RDATA
        hdr[9] = 0x80U;                               // class 2, type 0: SACK (TS 102 361-1 table 8.3)
    }
    uint8_t ext[12] = {0};
    DSD_MEMCPY(ext, pdu, 10U);
    ext[1] = (uint8_t)c->ext_mfid;
    if (c->corrupt) {
        pdu[20] ^= 0x01U;
    }
    const uint64_t before = state->event_history_s[0].push_seq;
    state->dmr_mono_rx_slot = c->air_ts2 ? (uint8_t)DSD_DMR_MONO_RX_TS2 : (uint8_t)DSD_DMR_MONO_RX_NONE;
    state->R = c->enc_phead ? 0x0123456789ULL : 0ULL;
    send_header_as(opts, state, hdr, c->std);
    if (c->sack) {
        assert(state->data_header_valid[0] == 1U); // the SACK armed the lane for its C_RDATA
    }
    if (c->block_first) {
        send_case_block(opts, state, pdu + 10);
    }
    if (c->interrupt == 1 || c->interrupt == 2) {
        send_interrupting_burst(opts, state, c->interrupt);
    } else if (c->interrupt == 4) {
        state->symbol_clock += 288U;
    }
    state->symbol_clock += (uint64_t)c->slip;
    if (c->timeline == 1) {
        state->symbol_clock_epoch++;
    } else if (c->timeline == 2) {
        state->carrier_seq++;
    }
    if (c->enc_phead == 1) {
        send_header_as(opts, state, enc, HDR_CHECKED);
    }
    send_header_as(opts, state, ext, c->ext);
    if (c->sack) {
        assert(state->data_header_valid[0] == 0U); // the unannounced extension dropped the response
    }
    if (c->second_ext) {
        send_header_as(opts, state, ext, c->ext);
    }
    if (c->enc_phead == 2) {
        send_header_as(opts, state, enc, HDR_CHECKED);
    }
    if (c->encrypted) {
        state->dmr_so = 0x100; // what an encryption header leaves (dmr_block_type1_encryption_required())
    }
    if (c->interrupt == 3) {
        send_interrupting_burst(opts, state, c->interrupt);
    }
    const uint8_t saved = state->event_crc_invalid[0];
    state->event_crc_invalid[0] = c->outer;
    // After a block sent early the extension starts the packet's assembly again: all three blocks follow it.
    for (size_t b = 0; b < 3U; ++b) {
        send_case_block(opts, state, pdu + 10 + b * 12U);
    }
    state->event_crc_invalid[0] = saved;
    state->dmr_so = 0;
    state->R = 0;
    state->dmr_mono_rx_slot = (uint8_t)DSD_DMR_MONO_RX_NONE;
    return state->event_history_s[0].push_seq - before;
}

static mnis_ras_case
mnis_ras_case_default(void) {
    mnis_ras_case c;
    DSD_MEMSET(&c, 0, sizeof c);
    c.std = HDR_RAS;
    c.ext = HDR_CHECKED;
    c.ext_mfid = 0x10;
    c.std_byte0 = -1;
    c.std_byte1 = -1;
    c.service = 0x11;
    c.ext_opcode = 0x02;
    return c;
}

/* Whether a line of a file holds @p needle and, when @p also is not NULL, that too. -1 when it cannot be read. */
static int
file_has_line(const char* path, const char* needle, const char* also) {
    FILE* f = dsd_fopen_private(path, "rb");
    if (f == NULL) {
        return -1;
    }
    char line[4096];
    int found = 0;
    while (!found && fgets(line, sizeof line, f) != NULL) {
        found = strstr(line, needle) != NULL && (also == NULL || strstr(line, also) != NULL);
    }
    fclose(f);
    return found;
}

static int
file_contains(const char* path, const char* needle) {
    return file_has_line(path, needle, NULL);
}

/* Discussion #980: LRRP documents for the captured packet's layout. A response (type 0x07) with a request ID and a
   POINT_2D (11.25 N, 45 E) followed by opaque one-octet tokens, whole up to stored octet 40, the last one the CRC32
   covers; the same one octet longer, so its last octet is the one the CRC32 leaves out (two trailer values); and a
   document whose first token is unknown, so only a resync guess finds its point. */
static const uint8_t k_lrrp_to_40[34] = {0x07, 32,   0x22, 0x00, 0x66, 0x10, 0,    0,    0,    0x20, 0,    0,
                                         0,    0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38,
                                         0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38};
static const uint8_t k_locn_report[34] = {'A', '1', '2', '3', '4', '5', '6', '0', '7', '0', '8', '2',
                                          '6', 'N', '2', '2', '3', '0', '.', '0', '0', '0', '0', 'E',
                                          '0', '4', '5', '0', '0', '.', '0', '0', '0', '0'};
static const uint8_t k_lrrp_guess[14] = {0x07, 12, 0xFE, 0x22, 0x00, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};

/* Discussion #980: the captured document with an unknown type octet (only the position-token fallback reads it), and
   the captured document behind a two-octet envelope (only the wrapped-document search finds it). */
static const uint8_t k_unknown_type_doc[26] = {0x42, 0x18, 0x23, 0x41, 0x34, 0x1F, 0x9A, 0x36, 0x71,
                                               0xCF, 0x51, 0x49, 0x22, 0x23, 0x00, 0x0F, 0xA0, 0x02,
                                               0x0E, 0x21, 0x26, 0x6C, 0x00, 0x25, 0x56, 0x00};
static const uint8_t k_wrapped_doc[28] = {0x42, 0x00, 0x0D, 0x18, 0x23, 0x41, 0x34, 0x1F, 0x9A, 0x36,
                                          0x71, 0xCF, 0x51, 0x49, 0x22, 0x23, 0x00, 0x0F, 0xA0, 0x02,
                                          0x0E, 0x21, 0x26, 0x6C, 0x00, 0x25, 0x56, 0x00};
/* k_lrrp_to_40 one octet longer, so its last octet is the one the CRC32 leaves out (two values of it). */
static const uint8_t k_lrrp_to_41_38[35] = {0x07, 33,   0x22, 0x00, 0x66, 0x10, 0,    0,    0,    0x20, 0,    0,
                                            0,    0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38,
                                            0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38};
static const uint8_t k_lrrp_to_41_00[35] = {0x07, 33,   0x22, 0x00, 0x66, 0x10, 0,    0,    0,    0x20, 0,    0,
                                            0,    0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38,
                                            0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x00};
/* k_lrrp_to_40 whose point is followed by a token the parser does not know, inside its declared length. */
static const uint8_t k_token_after[34] = {0x07, 32,   0x22, 0x00, 0x66, 0x10, 0,    0,    0,    0x20, 0,    0,
                                          0,    0xFE, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38,
                                          0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38, 0x38};
/* The captured document declaring one octet more than the payload holds. */
static const uint8_t k_incomplete[26] = {0x0D, 0x19, 0x23, 0x41, 0x34, 0x1F, 0x9A, 0x36, 0x71, 0xCF, 0x51, 0x49, 0x22,
                                         0x23, 0x00, 0x0F, 0xA0, 0x02, 0x0E, 0x21, 0x26, 0x6C, 0x00, 0x25, 0x56, 0x00};

/* The -L, -J and frame-log files of the discussion #980 cases. */
typedef struct {
    char loc[DSD_TEST_PATH_MAX];
    char log[DSD_TEST_PATH_MAX];
    char frame[DSD_TEST_PATH_MAX];
} ras980_files;

/* Admitted, anonymous: either header or both RAS-accepted. The slot string, which the terminal prints beside the label
   of the radio the slot's call names, is left empty. */
static int
ras980_admitted_modes(dsd_opts* opts, dsd_state* state, const ras980_files* f) {
    static const int admitted_modes[][2] = {{HDR_RAS, HDR_CHECKED}, {HDR_CHECKED, HDR_RAS}, {HDR_RAS, HDR_RAS}};
    int rc = 0;
    for (size_t m = 0; m < sizeof admitted_modes / sizeof admitted_modes[0]; ++m) {
        mnis_ras_case c = mnis_ras_case_default();
        c.std = admitted_modes[m][0];
        c.ext = admitted_modes[m][1];
        const int rows_before = count_location_rows(f->loc);
        const uint64_t added = send_mnis_ras_case(opts, state, &c);
        const Event_History* row = newest_row(state, 0);
        const dsd_position_fix kept = newest_kept_position(state);
        const int ok = added == 1U && row->crc_invalid == DSD_CRC_RAS_UNVERIFIED && row->pos.valid == 1U
                       && row->pos.anonymous == 1U && (row->pos.flags & DSD_POS_FLAG_SOURCE_UNVERIFIED) != 0U
                       && (row->pos.flags & DSD_POS_FLAG_TARGET_GROUP) == 0U && row->source_id == 0U
                       && row->target_id == 0U && strstr(row->event_string, "LRRP: (") != NULL
                       && strstr(row->event_string, "IP ID: F732") != NULL && strstr(row->event_string, "1090") == NULL
                       && strstr(row->gps_s, "1090") == NULL && kept.kind == DSD_POS_DMR_LRRP && kept.source_id == 0U
                       && kept.target_id == 0U && count_location_rows(f->loc) == rows_before + 1
                       && state->dmr_lrrp_gps[0][0] == '\0';
        if (!ok) {
            DSD_FPRINTF(stderr,
                        "\n#980 admitted case %zu: added %llu crc %02X pos %u anon %u flags %04X src %u tgt %u\n %s\n",
                        m, (unsigned long long)added, row->crc_invalid, row->pos.valid, row->pos.anonymous,
                        row->pos.flags, row->source_id, row->target_id, row->event_string);
            rc = 1;
        }
    }
    return rc;
}

/* The admitted variant @p a of ras980_admitted_variants(). */
static mnis_ras_case
ras980_admitted_variant(int a) {
    mnis_ras_case c = mnis_ras_case_default();
    c.air_ts2 = a == 0;
    if (a == 1) {
        c.doc = k_lrrp_to_40;
        c.doc_len = sizeof k_lrrp_to_40;
        c.pad_delta = -1; // no pad octets: octet 41, the one the CRC32 leaves out, is left over
    } else if (a == 2) {
        c.slip = 8;
    } else if (a == 3) {
        c.std = HDR_CHECKED;
        c.ext = HDR_RAS;
        c.std_byte0 = 0x82; // group target, unconfirmed DPF 2
    }
    return c;
}

/* A report from air slot 2 on the single-slot decoder's one lane, and a document that ends at the last octet the CRC32
   covers, are admitted the same way, on lane 0. An extension a few symbols late (the slot grid's slip) is still the
   slot's next burst. A checked group header with a RAS-accepted extension gives a fix that keeps no group qualifier
   either. */
static int
ras980_admitted_variants(dsd_opts* opts, dsd_state* state) {
    static const char* const variants[] = {"air slot 2", "document to octet 40", "extension 8 symbols late",
                                           "checked group header"};
    int rc = 0;
    for (int a = 0; a < 4; ++a) {
        const mnis_ras_case c = ras980_admitted_variant(a);
        const uint64_t added = send_mnis_ras_case(opts, state, &c);
        const Event_History* row = newest_row(state, 0);
        const dsd_position_fix kept = newest_kept_position(state);
        const int ok = added == 1U && row->pos.valid == 1U && row->pos.anonymous == 1U && row->source_id == 0U
                       && strstr(row->event_string, "LRRP: (") != NULL
                       && (row->pos.flags & DSD_POS_FLAG_TARGET_GROUP) == 0U
                       && (kept.flags & DSD_POS_FLAG_TARGET_GROUP) == 0U && kept.target_id == 0U
                       && (a != 1 || (row->pos.lat_e7 == 112500000 && row->pos.lon_e7 == 450000000));
        if (!ok) {
            DSD_FPRINTF(stderr, "\n#980 admitted %s: added %llu pos %u flags %04X (%d, %d)\n %s\n", variants[a],
                        (unsigned long long)added, row->pos.valid, row->pos.flags, row->pos.lat_e7, row->pos.lon_e7,
                        row->event_string);
            rc = 1;
        }
    }
    return rc;
}

/* The location file names no radio for the admitted reports, and the -J log never pairs their coordinates with the
   header's IDs. The frame log's line for them names no radio either. */
static int
ras980_files_name_no_radio(dsd_opts* opts, const ras980_files* f) {
    dsd_frame_log_close(opts);
    if (file_contains(f->loc, "\t00001090\t") != 0 || file_contains(f->loc, "\t00000000\t") != 1
        || file_contains(f->log, "LRRP SRC: 1090; (") != 0 || file_has_line(f->log, "[RAS]", "LRRP: (") != 1
        || file_has_line(f->frame, "src=0 dst=0", "LRRP: (") != 1 || file_has_line(f->frame, "1090", "LRRP: (") != 0) {
        DSD_FPRINTF(stderr, "\n#980: an anonymous report's radio ID reached -L or -J\n");
        return 1;
    }
    return 0;
}

/* Withheld case @p w: the case, what it is in *what, and in *notice the notice its completed packet gives, its report
   with the position withheld, so each case reaches the check it names (NULL: none assembles). */
static mnis_ras_case
ras980_withheld_case(int w, const char** what, const char** notice) {
    mnis_ras_case c = mnis_ras_case_default();
    *notice = "Position suppressed (";
    switch (w) {
        case 0: c.corrupt = 1, *what = "covered octet changed"; break;
        case 1: c.std = HDR_FAILED, *what = "standard header failed"; break;
        case 2: c.ext = HDR_FAILED, *what = "extension failed"; break;
        case 3:
            // Its octets are not stored, so the blocks alone are not an MNIS packet (send_mnis_lookalike()).
            c.ext_mfid = 0x68, *notice = "Unknown PDU Format", *what = "extension of another MFID";
            break;
        // The packet admits no second extension and no block before the one its header announced: the refused burst
        // drops it, and nothing assembles. An armed response that announced none admits no extension either: the
        // extension drops it, and the response header alone gives its own notice.
        case 4: c.second_ext = 1, *notice = NULL, *what = "duplicate extension"; break;
        case 5: c.block_first = 1, *notice = NULL, *what = "block before the extension"; break;
        case 6: c.sack = 1, *notice = "DATA RESP", *what = "response header (DPF 1)"; break;
        case 7: c.std_byte1 = 0x49, *what = "standard header SAP 4"; break;
        case 8: c.encrypted = 1, *notice = "ENC PDU", *what = "encrypted packet"; break;
        case 9: c.outer = DSD_CRC_RAS_UNVERIFIED, *what = "outer RAS scope"; break;
        case 10: c.outer = DSD_CRC_FAILED, *what = "outer failed scope"; break;
        case 11: c.doc = k_unknown_type_doc, c.doc_len = sizeof k_unknown_type_doc, *what = "unknown type"; break;
        case 12: c.doc = k_wrapped_doc, c.doc_len = sizeof k_wrapped_doc, *what = "wrapped document"; break;
        case 13: c.ext_opcode = 0x01, *what = "extension of another opcode"; break;
        case 14: c.pad_delta = 1, *what = "pad count one higher"; break;
        case 15: c.enc_phead = 1, *what = "RC4-decrypted, encryption header first"; break;
        case 16:
            // A DPF 15 header after the extension drops the extension's stored octets: nothing assembles.
            c.enc_phead = 2, *notice = NULL, *what = "RC4-decrypted, encryption header last";
            break;
        case 17: c.service = 0x01, c.doc = k_locn_report, c.doc_len = sizeof k_locn_report, *what = "MNIS LOCN"; break;
        case 18:
            c.doc = k_lrrp_to_41_38, c.doc_len = sizeof k_lrrp_to_41_38;
            *what = "document needing the uncovered octet (38)";
            break;
        case 19:
            c.doc = k_lrrp_to_41_00, c.doc_len = sizeof k_lrrp_to_41_00;
            *what = "document needing the uncovered octet (00)";
            break;
        case 20: c.doc = k_incomplete, c.doc_len = sizeof k_incomplete, *what = "incomplete document"; break;
        case 21: c.doc = k_lrrp_guess, c.doc_len = sizeof k_lrrp_guess, *what = "resync guess"; break;
        // A burst that is not the packet's next on its slot drops the packet (dmr_data_packet_continuity_refusal()):
        // nothing assembles.
        case 22: c.interrupt = 1, *notice = NULL, *what = "terminator before the extension"; break;
        case 23: c.interrupt = 2, *notice = NULL, *what = "PI header before the extension"; break;
        case 24: c.interrupt = 3, *notice = NULL, *what = "idle burst before the blocks"; break;
        case 25: c.interrupt = 4, *notice = NULL, *what = "burst missed before the extension"; break;
        case 26: c.timeline = 1, *notice = NULL, *what = "new symbol timeline before the extension"; break;
        case 27: c.timeline = 2, *notice = NULL, *what = "new carrier before the extension"; break;
        default:
            c.doc = k_token_after, c.doc_len = sizeof k_token_after, *what = "unknown token after the point";
            break;
    }
    return c;
}

/* Withheld: the position stays suppressed and nothing reaches -L. */
static int
ras980_withheld(dsd_opts* opts, dsd_state* state, const ras980_files* f) {
    int rc = 0;
    for (int w = 0; w < 29; ++w) {
        const char* what = NULL;
        const char* notice = NULL;
        const mnis_ras_case c = ras980_withheld_case(w, &what, &notice);
        const int rows_before = count_location_rows(f->loc);
        const uint64_t kept_before = newest_kept_position(state).seq;
        const uint64_t added = send_mnis_ras_case(opts, state, &c);
        const Event_History* row = newest_row(state, 0);
        if (count_location_rows(f->loc) != rows_before || newest_kept_position(state).seq != kept_before
            || (added > 0U && row->pos.valid != 0U)) {
            DSD_FPRINTF(stderr, "\n#980 withheld case '%s': a position was used\n %s\n", what, row->event_string);
            rc = 1;
        }
        if (notice != NULL ? (added == 0U || (c.sack && added != 1U) || strstr(row->event_string, notice) == NULL)
                           : added != 0U) {
            DSD_FPRINTF(stderr, "\n#980 withheld case '%s': not the notice expected (%s)\n %s\n", what,
                        notice != NULL ? notice : "none", row->event_string);
            rc = 1;
        }
    }
    return rc;
}

/* An extension of another MFID stores nothing: blocks built to look like an MNIS LRRP packet give no position, behind
   a RAS header or clean. Only an admitted MNIS header selects Motorola's CRC32 span, so their CRC32 fails. */
static int
ras980_lookalike(dsd_opts* opts, dsd_state* state, const ras980_files* f) {
    int rc = 0;
    for (int clean = 0; clean < 2; ++clean) {
        const int rows_before = count_location_rows(f->loc);
        const uint64_t added = send_mnis_lookalike(opts, state, clean ? HDR_CHECKED : HDR_RAS, HDR_CHECKED);
        const Event_History* row = newest_row(state, 0);
        // The ordinary span's CRC32 fails; Motorola's would have matched.
        const uint8_t crc = clean ? DSD_CRC_FAILED : (uint8_t)(DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED);
        if (added != 1U || row->crc_invalid != crc || row->pos.valid != 0U
            || count_location_rows(f->loc) != rows_before) {
            DSD_FPRINTF(stderr, "\n#980 extension of another MFID, clean %d: %s\n", clean, row->event_string);
            rc = 1;
        }
    }
    return rc;
}

/* A clean packet is unchanged: credited to the header's radio. The layout cases are withheld by the strict layout
   alone: with clean headers the same documents give a position. So are the token after the point, and the decrypted
   packet (its ciphertext decrypts to the captured report). */
static int
ras980_clean_controls(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    mnis_ras_case clean = mnis_ras_case_default();
    clean.std = HDR_CHECKED;
    (void)send_mnis_ras_case(opts, state, &clean);
    const Event_History* row = newest_row(state, 0);
    if (row->crc_invalid != 0U || row->pos.valid != 1U || row->pos.anonymous != 0U || row->source_id != 1090U
        || strstr(row->event_string, "LRRP SRC: 1090; (") == NULL
        || strstr(state->dmr_lrrp_gps[0], "LRRP SRC: 1090; (") == NULL) {
        DSD_FPRINTF(stderr, "\n#980 clean packet: %s\n", row->event_string);
        rc = 1;
    }

    static const struct {
        const char* name;
        const uint8_t* doc;
        size_t doc_len;
    } controls[] = {
        {"unknown type", k_unknown_type_doc, sizeof k_unknown_type_doc},
        {"wrapped", k_wrapped_doc, sizeof k_wrapped_doc},
        {"unknown token after the point", k_token_after, sizeof k_token_after},
        {"decrypted, encryption header first", NULL, 0U},
    };

    for (size_t d = 0; d < sizeof controls / sizeof controls[0]; ++d) {
        mnis_ras_case c = mnis_ras_case_default();
        c.std = HDR_CHECKED;
        c.doc = controls[d].doc;
        c.doc_len = controls[d].doc_len;
        c.enc_phead = controls[d].doc == NULL ? 1 : 0;
        const uint64_t added = send_mnis_ras_case(opts, state, &c);
        row = newest_row(state, 0);
        if (added != 1U || row->crc_invalid != 0U || row->pos.valid != 1U) {
            DSD_FPRINTF(stderr, "\n#980 clean control, %s: no position\n %s\n", controls[d].name, row->event_string);
            rc = 1;
        }
    }
    return rc;
}

/* Discussion #980: on a RAS system the data headers' CRCs are keyed, so -F accepts them as RAS. The captured MNIS
   LRRP packet's own CRC32 still matches: its position is used, anonymous (the headers' radio IDs are never checked),
   under the strict layout. Every other combination keeps the position withheld. */
static int
test_mnis_lrrp_ras_header_anonymous(dsd_opts* opts, dsd_state* state) {
    ras980_files f;
    int fd = dsd_test_mkstemp(f.loc, sizeof f.loc, "dmr-980-lrrp");
    assert(fd >= 0 && dsd_close(fd) == 0);
    fd = dsd_test_mkstemp(f.log, sizeof f.log, "dmr-980-log");
    assert(fd >= 0 && dsd_close(fd) == 0);
    fd = dsd_test_mkstemp(f.frame, sizeof f.frame, "dmr-980-frame");
    assert(fd >= 0 && dsd_close(fd) == 0);
    DSD_SNPRINTF(opts->frame_log_file, sizeof opts->frame_log_file, "%s", f.frame);
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", f.loc);
    DSD_SNPRINTF(opts->event_out_file, sizeof opts->event_out_file, "%s", f.log);
    opts->lrrp_file_output = 1;
    opts->aggressive_framesync = 0; // -F: the only mode that accepts a RAS header
    opts->dmr_crc_relaxed_default = 1;
    opts->payload = 0;
    state->currentslot = 0;
    // A timeline and carrier that are not the zero a reset leaves (the timeline cases move them on).
    state->symbol_clock_epoch = 7U;
    state->carrier_seq = 11U;
    if (dsd_position_feed_start(state) != 0) {
        return 1;
    }
    int rc = ras980_admitted_modes(opts, state, &f);
    rc |= ras980_admitted_variants(opts, state);
    rc |= ras980_files_name_no_radio(opts, &f);
    rc |= ras980_withheld(opts, state, &f);
    rc |= ras980_lookalike(opts, state, &f);
    rc |= ras980_clean_controls(opts, state);
    opts->lrrp_file_output = 0;
    opts->event_out_file[0] = '\0';
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    dsd_frame_log_close(opts);
    opts->frame_log_file[0] = '\0';
    if (dsd_remove_file(f.loc) != 0 || dsd_remove_file(f.log) != 0 || dsd_remove_file(f.frame) != 0) {
        rc = 1;
    }
    return rc;
}

/* Discussion #980: a report the RAS-header exception would admit prints its details (time, motion) only once its
   position was admitted: a point admission refuses, (0, 0), prints that it was suppressed and its heading only with -Z.
   A clean packet's refused report prints them as before. */
static int
test_ras_refused_report_details(dsd_opts* opts, dsd_state* state) {
    static const uint8_t doc[15] = {0x07, 13, 0x22, 0x00, 0x66, 0, 0, 0, 0, 0, 0, 0, 0, 0x56, 0x28};
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    state->currentslot = 0;
    int rc = 0;
    // 0: RAS header; 1: RAS header with -Z; 2: clean headers.
    for (int m = 0; m < 3; ++m) {
        mnis_ras_case c = mnis_ras_case_default();
        c.std = m == 2 ? HDR_CHECKED : HDR_RAS;
        c.doc = doc;
        c.doc_len = sizeof doc;
        opts->payload = m == 1 ? 1 : 0;
        dsd_test_capture_stderr cap;
        if (dsd_test_capture_stderr_begin(&cap, "dmr-980-details") != 0) {
            return 1;
        }
        const uint64_t added = send_mnis_ras_case(opts, state, &c);
        dsd_test_capture_stderr_end(&cap);
        static char out[32768];
        if (dsd_test_capture_stderr_read(&cap, out, sizeof out) != 0) {
            return 1;
        }
        const int track = strstr(out, "LRRP Track: 80") != NULL;
        const int suppressed = strstr(out, "Position: (suppressed; not usable)") != NULL;
        if (added != 1U || newest_row(state, 0)->pos.valid != 0U || !suppressed || track != (m != 0)) {
            DSD_FPRINTF(stderr, "\n#980 refused report, mode %d: added %llu suppressed %d track %d\n%s\n", m,
                        (unsigned long long)added, suppressed, track, out);
            rc = 1;
        }
    }
    opts->payload = 0;
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    return rc;
}

/* Discussion #980: an MNIS LRRP packet as a RAS system's radios send it, with the headers sent as the case says and the
   blocks through the burst handler: confirmed or not, rate 1/2 or 3/4, clear, Basic Privacy or RC4. */
enum { BLK_OK = 0, BLK_RAS = 1, BLK_FAILED = 2, BLK_DBSN = 3 };

enum { CIPHER_NONE = 0, CIPHER_BP = 1, CIPHER_RC4 = 2 };

enum { RATE_12 = 0, RATE_34 = 1, RATE_1 = 2 };

enum { POS_NONE = 0, POS_ANON = 1, POS_CREDITED = 2 };

/* How a header of a wire case arrives: RAS-accepted unless the case says otherwise; an encryption header is sent for an
   encrypted packet unless the case says none. WIRE_KEYED is a RAS header whose check is the default access key's
   (issue #1139): checked content, for the standard header only, as the keyed check covers no proprietary one. */
enum { WIRE_RAS_HDR = 0, WIRE_CHECKED = 1, WIRE_FAILED = 2, WIRE_NO_HDR = 3, WIRE_KEYED = 4 };

typedef struct {
    const char* what;
    const uint8_t* doc; // the document at stored octet 7 (NULL: the captured one)
    const char* notice; // in the one notice the packet adds; NULL: it adds none
    size_t doc_len;     // its length
    int confirmed;      // a confirmed standard header (DPF 3) and blocks, else DPF 2
    int rate;           // RATE_*
    int cipher;         // how the sender encrypted the payload (CIPHER_*), and so the encryption header it sent
    int std;            // the standard header (SAP 9, target 100, source 1090), WIRE_*
    int enc;            // the encryption header before the MNIS one, WIRE_* (none for a clear packet)
    int enc_after;      // the encryption header comes after the MNIS one instead
    int enc2; // when not 0, the encryption header's third octet is enc2 & 0xFF (ALG bits 1-3, ENC bits 4-7); else the cipher's
    int ext;          // the MNIS header, WIRE_*
    int key;          // the decoder's key: the sender's (1), none (0), BP key index 78 (2)
    int blk;          // BLK_* for the block at blk_at
    int blk_at;       // the block blk applies to
    int fsn;          // when not 0, the header's FSN octet is fsn & 0xFF; else 0x08 (a whole message) if confirmed
    int retry;        // the Full Message Flag 0: a subsequent attempt
    int lane;         // the decoder lane, 0 or 1
    int air_ts2;      // the single-slot lane carries air slot 2 (lane 0)
    int pos;          // POS_*: what the newest row holds
    uint8_t enc0;     // the encryption header's first octet when not 0; else 0x9F (SAP 9, DPF 15)
    uint8_t bp_index; // when not 0, the BP key index the decoder holds instead
    uint8_t crc;      // the notice's CRC flags
} mnis_wire_case;

/* The captured MNIS LRRP document (lwvmobile/dsd-fme#283), and its MNIS header octets 0-6. */
static const uint8_t k_captured_doc[26] = {0x0D, 0x18, 0x23, 0x41, 0x34, 0x1F, 0x9A, 0x36, 0x71,
                                           0xCF, 0x51, 0x49, 0x22, 0x23, 0x00, 0x0F, 0xA0, 0x02,
                                           0x0E, 0x21, 0x26, 0x6C, 0x00, 0x25, 0x56, 0x00};
static const uint8_t k_mnis_head[7] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32};

/* Whether @p c sends an encryption header. */
static int
wire_has_enc(const mnis_wire_case* c) {
    return c->enc != WIRE_NO_HDR && (c->cipher != CIPHER_NONE || c->enc != WIRE_RAS_HDR);
}

/* Sends a header of a wire case as @p how says, through the burst handler: RAS-accepted (send_ras_header()), or with
   no reserved bits and its CRC (data header mask 0xCCCC) right or one bit off. */
static void
send_wire_header(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12], int how) {
    if (how == WIRE_RAS_HDR) {
        send_ras_header(opts, state, bytes);
        return;
    }
    uint8_t copy[12];
    uint8_t bits[96];
    DSD_MEMCPY(copy, bytes, sizeof copy);
    if (how == WIRE_KEYED) {
        const uint16_t keyed = (uint16_t)(dmr_ras_mac_type0(copy) ^ 0xCCCCU);
        copy[10] = (uint8_t)(keyed >> 8);
        copy[11] = (uint8_t)keyed;
        unpack(copy, bits, sizeof copy);
        send_burst_bits(opts, state, bits, k_ras_reserved, 0x06);
        return;
    }
    unpack(copy, bits, sizeof copy);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xCCCCU ^ (how == WIRE_FAILED ? 0x0001U : 0U));
    copy[10] = (uint8_t)(crc >> 8);
    copy[11] = (uint8_t)crc;
    unpack(copy, bits, sizeof copy);
    send_burst_bits(opts, state, bits, k_no_reserved, 0x06);
}

/* The octets a block of @p c carries: confirmed blocks lose two to the DBSN and CRC-9. */
static size_t
wire_block_octets(const mnis_wire_case* c) {
    const size_t coded = c->rate == RATE_1 ? 24U : (c->rate == RATE_34 ? 18U : 12U);
    return c->confirmed ? coded - 2U : coded;
}

/* The stored packet's layout: the MNIS header's ten octets, then as few blocks as hold the document and the CRC32. */
typedef struct {
    uint8_t pdu[64];
    size_t total; // stored octets
    size_t blocks;
    size_t pad;
    size_t doc_len;
} mnis_wire_pdu;

/* Encrypts the octets from 3 up to the pad octets, as dmr_block_crypto.c decrypts them: BP with key index 77, or RC4
   with key 0123456789 and MI 11223344 (256 keystream octets dropped). */
static void
wire_encrypt(mnis_wire_pdu* w, int cipher) {
    const size_t len = 4U + w->doc_len; // octets 3 to the end of the document
    if (cipher == CIPHER_BP) {
        const uint8_t stream[2] = {(uint8_t)(BPK[77] >> 8U), (uint8_t)(BPK[77] & 0xFFU)};
        for (size_t i = 0; i < len; ++i) {
            w->pdu[3U + i] ^= stream[i % 2U];
        }
    } else if (cipher == CIPHER_RC4) {
        static const uint8_t iv[9] = {0x01, 0x23, 0x45, 0x67, 0x89, 0x11, 0x22, 0x33, 0x44};
        uint8_t stream[64];
        assert(len <= sizeof stream);
        rc4_block_output(256, 9, (int)len, iv, stream);
        for (size_t i = 0; i < len; ++i) {
            w->pdu[3U + i] ^= stream[i];
        }
    }
}

static void
build_wire_pdu(const mnis_wire_case* c, mnis_wire_pdu* w) {
    DSD_MEMSET(w, 0, sizeof *w);
    w->doc_len = c->doc != NULL ? c->doc_len : sizeof k_captured_doc;
    const size_t octets = wire_block_octets(c);
    const size_t need = 7U + w->doc_len + 4U - 10U; // the document and the CRC32, after the header's ten octets
    w->blocks = (need + octets - 1U) / octets;
    w->total = 10U + w->blocks * octets;
    w->pad = w->total - 4U - 7U - w->doc_len;
    assert(w->total <= 60U && w->total % 2U == 0U);
    DSD_MEMCPY(w->pdu, k_mnis_head, sizeof k_mnis_head);
    DSD_MEMCPY(w->pdu + 7, c->doc != NULL ? c->doc : k_captured_doc, w->doc_len);
    wire_encrypt(w, c->cipher);
    // Motorola's CRC32 over octets 3 to total - 6, on what is sent: the octet before the CRC32 is left out.
    uint8_t span[64] = {0};
    const size_t covered = w->total - 8U;
    DSD_MEMCPY(span, w->pdu + 3, covered);
    crc32(span, covered + 4U);
    DSD_MEMCPY(w->pdu + w->total - 4U, span + covered, 4U);
}

/* Encodes 18 octets as a rate-3/4 burst's 196 info bits: the inverse of dmr_34_viterbi.c (tribit states through the
   trellis FSM, constellation points as nibbles, then the dibit interleave). */
static void
r34_encode(const uint8_t bytes18[18], uint8_t info[196]) {
    uint8_t states[49];
    for (size_t group = 0; group < 6U; ++group) {
        const uint32_t packed = ((uint32_t)bytes18[group * 3U] << 16) | ((uint32_t)bytes18[group * 3U + 1U] << 8)
                                | (uint32_t)bytes18[group * 3U + 2U];
        for (size_t item = 0; item < 8U; ++item) {
            states[group * 8U + item] = (uint8_t)((packed >> (21U - item * 3U)) & 0x7U);
        }
    }
    states[48] = 0;
    uint8_t dei[98];
    for (size_t t = 0; t < 49U; ++t) {
        const uint8_t previous = t == 0U ? 0U : states[t - 1U];
        const uint8_t nib = dsd_trellis34_inverse_constellation[dsd_trellis34_fsm[previous * 8U + states[t]]];
        dei[t * 2U] = (uint8_t)(nib >> 2U);
        dei[t * 2U + 1U] = (uint8_t)(nib & 3U);
    }
    for (size_t i = 0; i < 98U; ++i) {
        const uint8_t dibit = dei[dsd_trellis_interleave_98[i]];
        info[i * 2U] = (uint8_t)(dibit >> 1U);
        info[i * 2U + 1U] = (uint8_t)(dibit & 1U);
    }
}

/* One confirmed rate-3/4 block: DBSN and CRC-9 (mask 0x1FF) ahead of sixteen data octets; a failed CRC-9 flips its
   last bit. */
static void
send_r34_block(dsd_opts* opts, dsd_state* state, uint8_t dbsn, const uint8_t* data, int confirmed, int crc9_ok) {
    uint8_t bytes[18] = {0};
    if (!confirmed) {
        DSD_MEMCPY(bytes, data, 18U);
    } else {
        uint8_t bits[144];
        uint8_t conf[135];
        DSD_MEMCPY(bytes + 2, data, 16U);
        unpack(bytes, bits, sizeof bytes);
        for (unsigned i = 0; i < 128U; ++i) {
            conf[i] = bits[i + 16U];
        }
        for (unsigned i = 0; i < 7U; ++i) {
            conf[128U + i] = (uint8_t)((dbsn >> (6U - i)) & 1U);
        }
        const uint16_t crc = (uint16_t)(((ComputeCrc9Bit(conf, 135) ^ 0x1FFU) & 0x1FFU) ^ (crc9_ok ? 0U : 1U));
        bytes[0] = (uint8_t)((dbsn << 1U) | (crc >> 8U));
        bytes[1] = (uint8_t)crc;
    }
    uint8_t info[196];
    r34_encode(bytes, info);
    state->symbol_clock += 288U;
    dmr_data_burst_handler(opts, state, info, 0x08, NULL);
}

/* One uncoded rate-1 block (data type 10), laid out as dmr_dburst_handle_full() reads it: info bits 0-95 and 100-195.
   Unconfirmed it carries 24 octets; confirmed, DBSN and CRC-9 (mask 0x10F) ahead of 22 octets. */
static void
send_r1_block(dsd_opts* opts, dsd_state* state, uint8_t dbsn, const uint8_t* data, int confirmed, int crc9_ok) {
    uint8_t info[196] = {0};
    uint8_t bits[24 * 8];
    if (!confirmed) {
        unpack(data, bits, 24);
        DSD_MEMCPY(info, bits, 96);
        DSD_MEMCPY(info + 100, bits + 96, 96);
    } else {
        uint8_t conf[183];
        unpack(data, bits, 22);
        DSD_MEMCPY(info + 16, bits, 80);
        DSD_MEMCPY(info + 100, bits + 80, 96);
        for (unsigned i = 0; i < 7U; ++i) {
            info[i] = (uint8_t)((dbsn >> (6U - i)) & 1U);
        }
        DSD_MEMCPY(conf, info + 16, 80);
        DSD_MEMCPY(conf + 80, info + 100, 96);
        DSD_MEMCPY(conf + 176, info, 7);
        const uint16_t crc = (uint16_t)(((ComputeCrc9Bit(conf, 183) ^ 0x10FU) & 0x1FFU) ^ (crc9_ok ? 0U : 1U));
        for (unsigned i = 0; i < 9U; ++i) {
            info[7U + i] = (uint8_t)((crc >> (8U - i)) & 1U);
        }
    }
    state->symbol_clock += 288U;
    dmr_data_burst_handler(opts, state, info, 0x0A, NULL);
}

/* Sends block @p b of @p w as @p c says: a DBSN out of position carries the position after it. */
static void
send_wire_block(dsd_opts* opts, dsd_state* state, const mnis_wire_case* c, const mnis_wire_pdu* w, size_t b) {
    const int how = (int)b == c->blk_at ? c->blk : BLK_OK;
    const uint8_t dbsn = (uint8_t)(how == BLK_DBSN ? b + 1U : b);
    const uint8_t* data = w->pdu + 10U + b * wire_block_octets(c);
    const int crc9_ok = how != BLK_RAS && how != BLK_FAILED;
    if (c->rate == RATE_34) {
        send_r34_block(opts, state, dbsn, data, c->confirmed, crc9_ok);
    } else if (c->rate == RATE_1) {
        send_r1_block(opts, state, dbsn, data, c->confirmed, crc9_ok);
    } else if (c->confirmed) {
        send_confirmed_block(opts, state, dbsn, data, crc9_ok, how == BLK_RAS);
    } else {
        uint8_t bits[96];
        unpack(data, bits, 12U);
        send_burst_bits(opts, state, bits, k_no_reserved, 0x07);
    }
}

/* The standard header of @p c for @p w. */
static void
wire_std_header(const mnis_wire_case* c, const mnis_wire_pdu* w, uint8_t hdr[12]) {
    const size_t bf = w->blocks + 1U + (wire_has_enc(c) ? 1U : 0U);
    DSD_MEMSET(hdr, 0, 12U);
    hdr[0] = (uint8_t)((c->confirmed ? 0x03U : 0x02U) | ((w->pad & 0x10U) ? 0x10U : 0U));
    hdr[1] = (uint8_t)(0x90U | (w->pad & 0x0FU));
    hdr[4] = 0x64;
    hdr[6] = 0x04;
    hdr[7] = 0x42;
    hdr[8] = (uint8_t)((c->retry ? 0U : 0x80U) | bf);
    hdr[9] = c->confirmed ? (uint8_t)(c->fsn != 0 ? (c->fsn & 0xFF) : 0x08) : 0U;
}

/* The encryption header of @p c: BP (ALG 0, ENC 1) or RC4 (ALG 1, ENC 1, key ID 0x2A, MI 11223344). */
static void
wire_enc_header(const mnis_wire_case* c, uint8_t enc[12]) {
    DSD_MEMSET(enc, 0, 12U);
    enc[0] = c->enc0 != 0U ? c->enc0 : 0x9FU;
    enc[1] = 0x10;
    if (c->cipher == CIPHER_RC4) {
        enc[2] = 0x11;
        enc[3] = 0x2A;
        enc[6] = 0x11;
        enc[7] = 0x22;
        enc[8] = 0x33;
        enc[9] = 0x44;
    } else {
        enc[2] = 0x01;
    }
    if (c->enc2 != 0) {
        enc[2] = (uint8_t)(c->enc2 & 0xFF);
    }
}

/* The decoder's keys for @p c, and on the other lane an algorithm the packet must not be decided by. */
static void
wire_load_keys(dsd_state* state, const mnis_wire_case* c) {
    state->M = 0;
    state->K = 0;
    state->R = 0;
    state->RR = 0;
    if (c->key == 1 && c->cipher == CIPHER_RC4) {
        state->R = 0x0123456789ULL;
        state->RR = 0x0123456789ULL;
    } else if (c->key != 0) {
        state->M = 1;
        state->K = c->bp_index != 0U ? c->bp_index : (c->key == 2 ? 78U : 77U);
    }
    if (c->lane == 0) {
        state->payload_algidR = 0x05;
    } else {
        state->payload_algid = 0x05;
    }
}

/* Sends the headers and blocks of @p c; returns the notices it added on its lane. */
static uint64_t
send_wire_case(dsd_opts* opts, dsd_state* state, const mnis_wire_case* c) {
    mnis_wire_pdu w;
    build_wire_pdu(c, &w);
    uint8_t hdr[12];
    uint8_t enc[12];
    uint8_t ext[12] = {0};
    wire_std_header(c, &w, hdr);
    wire_enc_header(c, enc);
    DSD_MEMCPY(ext, w.pdu, 10U);
    state->currentslot = c->lane;
    state->dmr_mono_rx_slot = c->air_ts2 ? (uint8_t)DSD_DMR_MONO_RX_TS2 : (uint8_t)DSD_DMR_MONO_RX_NONE;
    wire_load_keys(state, c);
    const uint64_t before = state->event_history_s[c->lane].push_seq;
    send_wire_header(opts, state, hdr, c->std);
    if (wire_has_enc(c) && !c->enc_after) {
        send_wire_header(opts, state, enc, c->enc);
    }
    send_wire_header(opts, state, ext, c->ext);
    if (wire_has_enc(c) && c->enc_after) {
        send_wire_header(opts, state, enc, c->enc);
    }
    for (size_t b = 0; b < w.blocks; ++b) {
        send_wire_block(opts, state, c, &w, b);
    }
    const uint64_t added = state->event_history_s[c->lane].push_seq - before;
    state->dmr_so = 0;
    state->dmr_soR = 0;
    state->payload_algid = 0;
    state->payload_algidR = 0;
    state->M = 0;
    state->K = 0;
    state->R = 0;
    state->RR = 0;
    state->currentslot = 0;
    state->dmr_mono_rx_slot = (uint8_t)DSD_DMR_MONO_RX_NONE;
    return added;
}

/* The point a wire case's document holds: the captured one, or POINT_2D 11.25 N, 45 E. */
static void
wire_expected_point(const mnis_wire_case* c, int32_t* lat_e7, int32_t* lon_e7) {
    *lat_e7 = c->doc == NULL ? 514218843 : 112500000;
    *lon_e7 = c->doc == NULL ? 219727003 : 450000000;
}

/* The feed's fix of the highest revision: the last one admitted, whether it started a track or updated one. Reads
   every page of the feed. */
static dsd_position_fix
latest_kept_position(dsd_state* state) {
    static dsd_position_fix kept[64];
    dsd_position_fix latest;
    DSD_MEMSET(&latest, 0, sizeof latest);
    dsd_position_feed_meta meta;
    uint64_t after = 0U;
    do {
        const int n = dsd_position_feed_copy_since(state, after, kept, 64U, &meta);
        for (int i = 0; i < n; ++i) {
            if (kept[i].rev > latest.rev) {
                latest = kept[i];
            }
        }
        if (n <= 0) {
            break;
        }
        after = meta.last_seq;
    } while (meta.more);
    return latest;
}

/* The kept fix a published case added (of a revision after @p kept_before): its point, and the air slot it names. */
static int
wire_kept_fix_ok(dsd_state* state, const mnis_wire_case* c, uint64_t kept_before) {
    const dsd_position_fix kept = latest_kept_position(state);
    int32_t lat_e7 = 0;
    int32_t lon_e7 = 0;
    wire_expected_point(c, &lat_e7, &lon_e7);
    const uint8_t slot = (uint8_t)((c->lane == 1 || c->air_ts2) ? 1U : 0U);
    return kept.rev > kept_before && kept.lat_e7 == lat_e7 && kept.lon_e7 == lon_e7 && kept.slot == slot
           && (kept.flags & DSD_POS_FLAG_SLOT_UNKNOWN) == 0U;
}

/* Whether the newest row of the case's lane holds what its pos says, at the document's point. */
static int
wire_row_position_ok(dsd_state* state, const mnis_wire_case* c) {
    const Event_History* row = newest_row(state, c->lane);
    const int pos = c->pos;
    int32_t lat_e7 = 0;
    int32_t lon_e7 = 0;
    wire_expected_point(c, &lat_e7, &lon_e7);
    if (pos != POS_NONE && (row->pos.lat_e7 != lat_e7 || row->pos.lon_e7 != lon_e7)) {
        return 0;
    }
    if (pos == POS_ANON) {
        return row->pos.valid == 1U && row->pos.anonymous == 1U && row->source_id == 0U && row->target_id == 0U
               && strstr(row->event_string, "LRRP: (") != NULL && strstr(row->event_string, "IP ID: F732") != NULL
               && strstr(row->event_string, "1090") == NULL;
    }
    if (pos == POS_CREDITED) {
        return row->pos.valid == 1U && row->pos.anonymous == 0U && row->source_id == 1090U;
    }
    return row->pos.valid == 0U;
}

/* Sends @p c and checks the one notice it gives (or that it gives none), its CRC flags, the row's position and the
   location file. */
static int
run_wire_case(dsd_opts* opts, dsd_state* state, const mnis_wire_case* c, const char* loc) {
    const int rows_before = count_location_rows(loc);
    const uint64_t kept_before = latest_kept_position(state).rev;
    const uint64_t added = send_wire_case(opts, state, c);
    const int rows = count_location_rows(loc) - rows_before;
    const Event_History* row = newest_row(state, c->lane);
    int ok = rows == (c->pos != POS_NONE ? 1 : 0)
             // A credited report repeats the radio's last kept one (the feed keeps no repeat): its row says it all.
             && (c->pos == POS_NONE ? latest_kept_position(state).rev == kept_before
                                    : (c->pos == POS_CREDITED || wire_kept_fix_ok(state, c, kept_before)));
    if (c->notice == NULL) {
        ok = ok && added == 0U;
    } else {
        ok = ok && added == 1U && strstr(row->event_string, c->notice) != NULL && row->crc_invalid == c->crc
             && wire_row_position_ok(state, c);
    }
    if (!ok) {
        const dsd_position_fix kept = latest_kept_position(state);
        DSD_FPRINTF(stderr,
                    "\n#980 MNIS packet, %s: added %llu crc %02X pos %u anon %u rows %d kept (%d, %d) slot %u flags "
                    "%04X src %u\n %s\n",
                    c->what, (unsigned long long)added, row->crc_invalid, row->pos.valid, row->pos.anonymous, rows,
                    kept.lat_e7, kept.lon_e7, kept.slot, kept.flags, row->source_id, row->event_string);
        return 1;
    }
    return 0;
}

#define WIRE_RAS DSD_CRC_RAS_UNVERIFIED
#define WIRE_ERR (DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED)

/* Admitted, credited and withheld cases; every one sends the headers RAS-accepted unless it says otherwise. */
static const mnis_wire_case k_wire_cases[] = {
    {.what = "the reporter's packets: confirmed, rate 3/4, BP, all headers RAS",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "confirmed, rate 1/2, BP",
     .confirmed = 1,
     .cipher = CIPHER_BP,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "unconfirmed, rate 1/2, BP",
     .cipher = CIPHER_BP,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "unconfirmed, rate 3/4, BP",
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "confirmed, rate 3/4, clear",
     .confirmed = 1,
     .rate = RATE_34,
     .enc = WIRE_NO_HDR,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "BP on lane 1",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .lane = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "BP from air slot 2 on the single-slot lane",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .air_ts2 = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "BP, only the standard header RAS",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .enc = WIRE_CHECKED,
     .ext = WIRE_CHECKED,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "BP, only the MNIS header RAS",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .std = WIRE_CHECKED,
     .enc = WIRE_CHECKED,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "BP, every header checked",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .std = WIRE_CHECKED,
     .enc = WIRE_CHECKED,
     .ext = WIRE_CHECKED,
     .key = 1,
     .pos = POS_CREDITED,
     .notice = "LRRP SRC: 1090; ("},
    {.what = "BP, the standard header keyed under the default key, the others RAS",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .std = WIRE_KEYED,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "BP, the standard header keyed under the default key, the others checked",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .std = WIRE_KEYED,
     .enc = WIRE_CHECKED,
     .ext = WIRE_CHECKED,
     .key = 1,
     .pos = POS_CREDITED,
     .notice = "LRRP SRC: 1090; ("},
    {.what = "BP, only the encryption header RAS",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .std = WIRE_CHECKED,
     .ext = WIRE_CHECKED,
     .key = 1,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "RC4 behind RAS headers",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_RC4,
     .key = 1,
     .notice = "Position suppressed (RAS)",
     .crc = WIRE_RAS},
    {.what = "RC4, every header checked (the same report)",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_RC4,
     .std = WIRE_CHECKED,
     .enc = WIRE_CHECKED,
     .ext = WIRE_CHECKED,
     .key = 1,
     .pos = POS_CREDITED,
     .notice = "LRRP SRC: 1090; ("},
    {.what = "first rate-1/2 block RAS",
     .confirmed = 1,
     .cipher = CIPHER_BP,
     .key = 1,
     .blk = BLK_RAS,
     .blk_at = 0,
     .notice = "Position suppressed (RAS)",
     .crc = WIRE_RAS},
    {.what = "last rate-1/2 block RAS",
     .confirmed = 1,
     .cipher = CIPHER_BP,
     .key = 1,
     .blk = BLK_RAS,
     .blk_at = 2,
     .notice = "Position suppressed (RAS)",
     .crc = WIRE_RAS},
    {.what = "first rate-3/4 block failed",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .blk = BLK_FAILED,
     .blk_at = 0,
     .notice = "Position suppressed (CRC ERR)",
     .crc = WIRE_ERR},
    {.what = "standard header failed",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .std = WIRE_FAILED,
     .key = 1,
     .notice = "Position suppressed (CRC ERR)",
     .crc = WIRE_ERR},
    {.what = "encryption header failed",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .enc = WIRE_FAILED,
     .key = 1,
     .notice = "Position suppressed (CRC ERR)",
     .crc = WIRE_ERR},
    {.what = "encryption header of SAP 8",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .enc0 = 0x8F,
     .key = 1,
     .notice = "Position suppressed (RAS)",
     .crc = WIRE_RAS},
    // Key 78's keystream shares key 77's second octet: the service octet still reads LRRP, the type does not.
    {.what = "another BP key",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 2,
     .notice = "Position suppressed (RAS)",
     .crc = WIRE_RAS},
    {.what = "no key: an encrypted notice",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .notice = "ENC PDU",
     .crc = WIRE_RAS},
    {.what = "ENC 0: the ciphertext read as clear",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .enc2 = 0x100,
     .key = 1,
     .notice = "MNIS TGT: 100",
     .crc = WIRE_RAS},
    {.what = "BP header with ALG 1, no RC4 key",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .enc2 = 0x11,
     .key = 1,
     .notice = "ENC PDU",
     .crc = WIRE_RAS},
    {.what = "encrypted, no encryption header",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .enc = WIRE_NO_HDR,
     .key = 1,
     .notice = "MNIS TGT: 100",
     .crc = WIRE_RAS},
    {.what = "encryption header after the MNIS one",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .enc_after = 1,
     .key = 1},
    {.what = "rate-3/4 DBSN out of position",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .blk = BLK_DBSN,
     .blk_at = 1},
    {.what = "a retry (F 0)",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .retry = 1,
     .notice = "Retry",
     .crc = WIRE_RAS},
    {.what = "a first fragment",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .key = 1,
     .fsn = 0x100,
     .notice = "ragment",
     .crc = WIRE_RAS},
    {.what = "BP, document to the last covered octet",
     .cipher = CIPHER_BP,
     .key = 1,
     .doc = k_lrrp_to_40,
     .doc_len = sizeof k_lrrp_to_40,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "BP, document needing the uncovered octet",
     .cipher = CIPHER_BP,
     .key = 1,
     .doc = k_lrrp_to_41_38,
     .doc_len = sizeof k_lrrp_to_41_38,
     .notice = "Position suppressed (RAS)",
     .crc = WIRE_RAS},
    {.what = "MNIS header failed",
     .confirmed = 1,
     .rate = RATE_34,
     .cipher = CIPHER_BP,
     .ext = WIRE_FAILED,
     .key = 1,
     .notice = "Position suppressed (CRC ERR)",
     .crc = WIRE_ERR},
    // Its only unverified check is the block's: the packet is no clean one.
    {.what = "every header checked, first rate-1/2 block RAS",
     .confirmed = 1,
     .cipher = CIPHER_BP,
     .std = WIRE_CHECKED,
     .enc = WIRE_CHECKED,
     .ext = WIRE_CHECKED,
     .key = 1,
     .blk = BLK_RAS,
     .blk_at = 0,
     .notice = "Position suppressed (RAS)",
     .crc = WIRE_RAS},
    {.what = "confirmed, rate 1, BP",
     .confirmed = 1,
     .rate = RATE_1,
     .cipher = CIPHER_BP,
     .key = 1,
     .doc = k_lrrp_short,
     .doc_len = sizeof k_lrrp_short,
     .pos = POS_ANON,
     .notice = "LRRP: (",
     .crc = WIRE_RAS},
    {.what = "confirmed, rate 1, BP, first block failed",
     .confirmed = 1,
     .rate = RATE_1,
     .cipher = CIPHER_BP,
     .key = 1,
     .doc = k_lrrp_short,
     .doc_len = sizeof k_lrrp_short,
     .blk = BLK_FAILED,
     .blk_at = 0,
     .notice = "Position suppressed (CRC ERR)",
     .crc = WIRE_ERR},
};

/* The ENC 0 header leaves the MNIS header sequence empty: no BP packet follows, whatever the blocks hold. */
static int
test_enc0_header_ends_mnis_sequence(dsd_opts* opts, dsd_state* state) {
    mnis_wire_case c = {.confirmed = 1, .rate = RATE_34, .cipher = CIPHER_BP, .enc2 = 0x100};
    mnis_wire_pdu w;
    build_wire_pdu(&c, &w);
    uint8_t hdr[12];
    uint8_t enc[12];
    wire_std_header(&c, &w, hdr);
    wire_enc_header(&c, enc);
    state->currentslot = 0;
    send_header_as(opts, state, hdr, HDR_RAS);
    const uint8_t after_std = state->dmr_mnis_header_seq[0];
    send_header_as(opts, state, enc, HDR_RAS);
    const uint8_t after_enc = state->dmr_mnis_header_seq[0];
    if (after_std != 1U || after_enc != 0U) {
        DSD_FPRINTF(stderr, "\n#980: MNIS sequence %u after the header, %u after an ENC 0 header\n", after_std,
                    after_enc);
        return 1;
    }
    return 0;
}

/* Every key but the sender's leaves the packet without a position: it decrypts to no MNIS LRRP report that parses. A
   check of this fixture; test_bp_wrong_key_keeps_no_response() checks the key table itself. */
static int
test_wire_every_other_bp_key(dsd_opts* opts, dsd_state* state, const char* loc) {
    int rc = 0;
    for (unsigned k = 1U; k < 256U && rc == 0; ++k) {
        if (BPK[k] == 0U || BPK[k] == BPK[77]) {
            continue;
        }
        const mnis_wire_case c = {.what = "another BP key",
                                  .confirmed = 1,
                                  .rate = RATE_34,
                                  .cipher = CIPHER_BP,
                                  .key = 1,
                                  .bp_index = (uint8_t)k,
                                  .notice = "IP ID: ",
                                  .crc = WIRE_RAS};
        rc |= run_wire_case(opts, state, &c, loc);
        if (rc != 0) {
            DSD_FPRINTF(stderr, " (decoder key %u)\n", k);
        }
    }
    return rc;
}

/* Discussion #980, the confirmed, Basic Privacy and rate-3/4 MNIS packets, with -F and a location file. */
static int
test_ras_wire_mnis(dsd_opts* opts, dsd_state* state) {
    char loc[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(loc, sizeof loc, "dmr-980-wire");
    assert(fd >= 0 && dsd_close(fd) == 0);
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", loc);
    opts->lrrp_file_output = 1;
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    opts->payload = 0;
    // The cases own their feed: a fresh stream, whatever ran before.
    int rc = dsd_position_feed_start(state) != 0 ? 1 : 0;
    for (size_t i = 0; i < sizeof k_wire_cases / sizeof k_wire_cases[0]; ++i) {
        rc |= run_wire_case(opts, state, &k_wire_cases[i], loc);
    }
    rc |= test_enc0_header_ends_mnis_sequence(opts, state);
    rc |= test_wire_every_other_bp_key(opts, state, loc);
    opts->lrrp_file_output = 0;
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    if (dsd_remove_file(loc) != 0) {
        rc = 1;
    }
    return rc;
}

/* Discussion #980: a BP-encrypted MNIS packet holds its service octet at stored octet 4 and its document type at 7,
   under the second and the first octet of the two-octet keystream (decryption starts at octet 3). For every pair of
   distinct BP keys, a genuine LRRP report or response sent under one never decrypts under the other to service 0x11
   and a type the decoder reads as a report or response (dmr_lrrp_type_is_response()): no wrong key gets an encrypted
   report past the type check. */
static int
test_bp_wrong_key_keeps_no_response(void) {
    for (unsigned a = 1U; a < 256U; ++a) {
        for (unsigned b = 1U; b < 256U; ++b) {
            if (BPK[a] == 0U || BPK[b] == 0U || BPK[a] == BPK[b] || ((BPK[a] ^ BPK[b]) & 0xFFU) != 0U) {
                continue;
            }
            const uint8_t d = (uint8_t)((BPK[a] ^ BPK[b]) >> 8U);
            for (unsigned t = 0U; t < 256U; ++t) {
                if (dmr_lrrp_type_is_response((uint8_t)t) && dmr_lrrp_type_is_response((uint8_t)(t ^ d))) {
                    DSD_FPRINTF(stderr, "\n#980: BP keys %u and %u map response type %02X to %02X\n", a, b, t, t ^ d);
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Discussion #980, the rule's limits: compressed UDP/IPv4 LRRP behind a RAS-accepted header keeps its position
   withheld. */
static int
test_ras_lrrp_outside_the_exception(dsd_opts* opts, dsd_state* state) {
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    opts->payload = 0;
    state->currentslot = 0;
    int rc = 0;
    // Compressed UDP/IPv4 on the LRRP port (POINT_2D 11.25 N, 45 E) behind a RAS-accepted header.
    static const uint8_t lrrp_doc[] = {0x07, 11, 0x22, 0, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};
    uint8_t pdu[36] = {0x00, 0x20, 0x00, 0x3F, 0x00, 0x0F, 0xA1};
    DSD_MEMCPY(pdu + 7, lrrp_doc, sizeof lrrp_doc);
    const uint8_t poc = (uint8_t)(sizeof pdu - 4U - 7U - sizeof lrrp_doc);
    const uint8_t hdr[12] = {0x02, (uint8_t)(0x30U | (poc & 0x0FU)), 0, 0, 42, 0, 0, 24, 0x83, 0, 0, 0};
    crc32(pdu, sizeof pdu);
    const uint64_t before = state->event_history_s[0].push_seq;
    send_ras_header(opts, state, hdr);
    for (size_t b = 0; b < 3U; ++b) {
        assemble(opts, state, pdu + b * 12U, 12, 0x07, 1);
    }
    const Event_History* row = newest_row(state, 0);
    if (state->event_history_s[0].push_seq != before + 1U || row->crc_invalid != DSD_CRC_RAS_UNVERIFIED
        || row->pos.valid != 0U || strstr(row->event_string, "Position suppressed (RAS)") == NULL) {
        DSD_FPRINTF(stderr, "\n#980 compressed UDP LRRP behind a RAS header: pos %u\n %s\n", row->pos.valid,
                    row->event_string);
        rc = 1;
    }
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    return rc;
}

/* Discussion #980's packet shape in strict mode: a packet with any header RAS-accepted (another key's) gives no position
   and no location row, whether its standard header is keyed under the default access key or not, and whichever one
   header alone is RAS; with the standard header keyed and the proprietary ones checked, it is credited as with -F
   (issue #1139). */
static int
test_ras_wire_mnis_strict(dsd_opts* opts, dsd_state* state) {
    static const mnis_wire_case k_all_ras = {
        .what = "strict, all headers RAS", .confirmed = 1, .rate = RATE_34, .cipher = CIPHER_BP, .key = 1};
    static const mnis_wire_case k_keyed_ras = {.what = "strict, standard header keyed, the others RAS",
                                               .confirmed = 1,
                                               .rate = RATE_34,
                                               .cipher = CIPHER_BP,
                                               .std = WIRE_KEYED,
                                               .key = 1};
    static const mnis_wire_case k_keyed_checked = {.what = "strict, standard header keyed, the others checked",
                                                   .confirmed = 1,
                                                   .rate = RATE_34,
                                                   .cipher = CIPHER_BP,
                                                   .std = WIRE_KEYED,
                                                   .enc = WIRE_CHECKED,
                                                   .ext = WIRE_CHECKED,
                                                   .key = 1,
                                                   .pos = POS_CREDITED};
    // Exactly one header RAS-accepted, the other two checked: each alone keeps the position out in strict mode.
    static const mnis_wire_case k_std_ras = {.what = "strict, only the standard header RAS",
                                             .confirmed = 1,
                                             .rate = RATE_34,
                                             .cipher = CIPHER_BP,
                                             .enc = WIRE_CHECKED,
                                             .ext = WIRE_CHECKED,
                                             .key = 1};
    static const mnis_wire_case k_enc_ras = {.what = "strict, only the encryption header RAS",
                                             .confirmed = 1,
                                             .rate = RATE_34,
                                             .cipher = CIPHER_BP,
                                             .std = WIRE_CHECKED,
                                             .ext = WIRE_CHECKED,
                                             .key = 1};
    static const mnis_wire_case k_ext_ras = {.what = "strict, only the MNIS header RAS",
                                             .confirmed = 1,
                                             .rate = RATE_34,
                                             .cipher = CIPHER_BP,
                                             .std = WIRE_CHECKED,
                                             .enc = WIRE_CHECKED,
                                             .key = 1};
    const mnis_wire_case* cases[] = {&k_all_ras, &k_keyed_ras, &k_keyed_checked, &k_std_ras, &k_enc_ras, &k_ext_ras};
    char loc[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(loc, sizeof loc, "dmr-980-strict");
    assert(fd >= 0 && dsd_close(fd) == 0);
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", loc);
    opts->lrrp_file_output = 1;
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    opts->payload = 0;
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        const mnis_wire_case* c = cases[i];
        const int rows_before = count_location_rows(loc);
        const uint64_t added = send_wire_case(opts, state, c);
        const int rows = count_location_rows(loc) - rows_before;
        const Event_History* row = newest_row(state, 0);
        const int credited = c->pos == POS_CREDITED;
        const int ok = credited ? (rows == 1 && added == 1U && row->pos.valid == 1U && row->pos.anonymous == 0U
                                   && row->source_id == 1090U && row->crc_invalid == 0U)
                                : (rows == 0 && (added == 0U || row->pos.valid == 0U));
        if (!ok) {
            DSD_FPRINTF(stderr, "\n#980 MNIS packet, %s: added %llu rows %d pos %u src %u crc %02X\n %s\n", c->what,
                        (unsigned long long)added, rows, row->pos.valid, row->source_id, row->crc_invalid,
                        row->event_string);
            rc = 1;
        }
    }
    opts->lrrp_file_output = 0;
    if (dsd_remove_file(loc) != 0) {
        rc = 1;
    }
    return rc;
}

/* Issue #1139: an LRRP report as a Capacity Max RAS system's radios send it. A confirmed data header (SAP 4, 2002 to
   1001) and three confirmed rate-3/4 blocks holding IPv4/UDP (12.0.7.210 port 4001 to 13.0.3.233 port 4001) with a
   16-octet Triggered Location Response (POINT_2D 11.25 N, 45 E), then a data terminator (TD_LC) and the system's
   response header (ACK). Every header and the terminator carry the RAS reserved bits; how their checks are made is
   the case's. Made-up IDs and point. */
enum { V4_KEYED = 0, V4_OTHER_KEY = 1 };

typedef struct {
    const char* what;
    int strict;     // strict CRC, else -F
    int hdr;        // V4_KEYED: the default access key's check; V4_OTHER_KEY: another system's (RAS-accepted under -F)
    int trail;      // the same for the terminator and the response header that follow the packet
    int ip_src;     // the IPv4 source's radio part, when not 2002
    int crc9_fail;  // the block whose CRC-9 fails (1-based), or 0
    int crc32_fail; // the packet CRC-32 is one bit off (every CRC-9 passes)
    int outer_fail; // the packet is dispatched inside an enclosing scope that already failed its check
    int pos;        // POS_*: what the report's row holds; POS_NONE with notice NULL: no report row at all
    const char* notice;
} v4_case;

static uint16_t
ones_sum16(const uint8_t* bytes, size_t len, uint32_t sum) {
    for (size_t i = 0; i + 1U < len; i += 2U) {
        sum += ((uint32_t)bytes[i] << 8) | bytes[i + 1U];
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)sum;
}

/* The 48 stored octets: IPv4 (20) and UDP (8) headers with their checksums, the document (16) and the CRC-32 (4). */
static void
v4_build_pdu(const v4_case* c, uint8_t pdu[48]) {
    static const uint8_t doc[16] = {0x0D, 0x0E, 0x22, 0x03, 0x00, 0x00, 0x01, 0x66,
                                    0x10, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00};
    const uint16_t src = (uint16_t)(c->ip_src != 0 ? c->ip_src : 2002);
    const uint8_t ip[20] = {
        0x45,         0x00, 0x00, 0x2C, 0x12, 0x34, 0x00, 0x00, 0x40, 0x11, 0x00, 0x00, 0x0C, 0x00, (uint8_t)(src >> 8),
        (uint8_t)src, 0x0D, 0x00, 0x03, 0xE9};
    DSD_MEMSET(pdu, 0, 48U);
    DSD_MEMCPY(pdu, ip, sizeof ip);
    const uint16_t ip_sum = (uint16_t)~ones_sum16(pdu, 20U, 0U);
    pdu[10] = (uint8_t)(ip_sum >> 8);
    pdu[11] = (uint8_t)ip_sum;
    const uint8_t udp[8] = {0x0F, 0xA1, 0x0F, 0xA1, 0x00, 0x18, 0x00, 0x00};
    DSD_MEMCPY(pdu + 20, udp, sizeof udp);
    DSD_MEMCPY(pdu + 28, doc, sizeof doc);
    // UDP checksum over the pseudo-header (addresses, protocol 17, length 24) and the datagram.
    const uint32_t pseudo = ones_sum16(pdu + 12, 8U, 0U) + 17U + 24U;
    const uint16_t udp_sum = (uint16_t)~ones_sum16(pdu + 20, 24U, pseudo);
    pdu[26] = (uint8_t)(udp_sum >> 8);
    pdu[27] = (uint8_t)udp_sum;
    crc32(pdu, 48U);
    if (c->crc32_fail) {
        pdu[47] ^= 0x01U;
    }
}

/* A BPTC burst of @p databurst with the RAS reserved bits and @p bytes' check made under the default access key
   (type 0 under @p mask for a header, type 1 for a terminator), or one bit off it for another system's key. */
static void
v4_send_ras_burst(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12], uint8_t databurst, int other_key) {
    uint8_t copy[12] = {0};
    uint8_t bits[96];
    DSD_MEMCPY(copy, bytes, sizeof copy);
    if (databurst == 0x02) {
        const uint32_t keyed = dmr_ras_mac_type1(copy) ^ 0x999999U ^ (other_key ? 1U : 0U);
        copy[9] = (uint8_t)(keyed >> 16);
        copy[10] = (uint8_t)(keyed >> 8);
        copy[11] = (uint8_t)keyed;
    } else {
        const uint16_t keyed = (uint16_t)(dmr_ras_mac_type0(copy) ^ 0xCCCCU ^ (other_key ? 1U : 0U));
        copy[10] = (uint8_t)(keyed >> 8);
        copy[11] = (uint8_t)keyed;
    }
    unpack(copy, bits, sizeof copy);
    send_burst_bits(opts, state, bits, k_ras_reserved, databurst);
}

/* The newest row of lane 0 added since push sequence @p since that names @p needle, or NULL. */
static const Event_History*
v4_row_with(const dsd_state* state, const char* needle, uint64_t since) {
    const uint64_t added = state->event_history_s[0].push_seq - since;
    for (size_t i = 1; i <= added && i < DSD_EVENT_HISTORY_LEN; ++i) {
        const Event_History* row = &state->event_history_s[0].Event_History_Items[i];
        if (strstr(row->event_string, needle) != NULL) {
            return row;
        }
    }
    return NULL;
}

static int
v4_row_ok(const v4_case* c, const Event_History* row) {
    if (c->notice == NULL) {
        return row == NULL;
    }
    if (row == NULL) {
        return 0;
    }
    const int point = row->pos.lat_e7 == 112500000 && row->pos.lon_e7 == 450000000;
    switch (c->pos) {
        case POS_CREDITED:
            return row->pos.valid == 1U && row->pos.anonymous == 0U && point && row->source_id == 2002U
                   && row->crc_invalid == 0U;
        case POS_ANON: return row->pos.valid == 1U && row->pos.anonymous == 1U && point && row->source_id == 0U;
        default: return row->pos.valid == 0U;
    }
}

static int
run_v4_case(dsd_opts* opts, dsd_state* state, const v4_case* c, const char* loc) {
    static const uint8_t k_hdr[12] = {0x43, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0, 0};
    static const uint8_t k_td_lc[12] = {0x30, 0x00, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x08, 0, 0, 0};
    static const uint8_t k_ack[12] = {0x01, 0x40, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x00, 0x0D, 0, 0};
    uint8_t pdu[48];
    v4_build_pdu(c, pdu);
    opts->aggressive_framesync = c->strict ? 1 : 0;
    opts->dmr_crc_relaxed_default = c->strict ? 0 : 1;
    state->currentslot = 0;
    const int rows_before = count_location_rows(loc);
    const uint64_t since = state->event_history_s[0].push_seq;
    if (c->outer_fail) {
        state->event_crc_invalid[0] = DSD_CRC_FAILED;
    }
    v4_send_ras_burst(opts, state, k_hdr, 0x06, c->hdr == V4_OTHER_KEY);
    for (uint8_t b = 0; b < 3U; ++b) {
        send_r34_block(opts, state, b, pdu + ((size_t)b * 16U), 1, c->crc9_fail != (int)b + 1);
    }
    // The enclosing verdict is the enclosing scope's: the packet's dispatch leaves it as it found it.
    int ok_scope = state->event_crc_invalid[0] == (c->outer_fail ? DSD_CRC_FAILED : 0U);
    state->event_crc_invalid[0] = 0U;
    // The position is decided at the packet's end; the terminator and the response change nothing about it.
    const Event_History* at_end = v4_row_with(state, "LRRP", since);
    int ok = ok_scope && v4_row_ok(c, at_end);
    v4_send_ras_burst(opts, state, k_td_lc, 0x02, c->trail == V4_OTHER_KEY);
    const uint64_t before_ack = state->event_history_s[0].push_seq;
    v4_send_ras_burst(opts, state, k_ack, 0x06, c->trail == V4_OTHER_KEY);
    // The response is a notice of its own, judged by its own header: checked when keyed, RAS under -F, none strict.
    const uint64_t ack_rows = state->event_history_s[0].push_seq - before_ack;
    const Event_History* ack = newest_row(state, 0);
    if (c->strict && c->trail == V4_OTHER_KEY) {
        ok = ok && ack_rows == 0U;
    } else {
        ok = ok && ack_rows == 1U && strstr(ack->event_string, "ACK - Success") != NULL
             && ack->crc_invalid == (c->trail == V4_OTHER_KEY ? DSD_CRC_RAS_UNVERIFIED : 0U);
    }
    const Event_History* kept = v4_row_with(state, "LRRP", since);
    ok = ok && v4_row_ok(c, kept);
    const int rows = count_location_rows(loc) - rows_before;
    ok = ok && rows == (c->pos != POS_NONE ? 1 : 0);
    if (c->notice != NULL && kept != NULL) {
        ok = ok && strstr(kept->event_string, c->notice) != NULL;
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "\n#1139 IPv4 LRRP, %s: rows %d row %s pos %u anon %u src %u crc %02X\n %s\n", c->what,
                    rows, kept != NULL ? "kept" : "none", kept != NULL ? kept->pos.valid : 0U,
                    kept != NULL ? kept->pos.anonymous : 0U, kept != NULL ? kept->source_id : 0U,
                    kept != NULL ? kept->crc_invalid : 0U, kept != NULL ? kept->event_string : "");
    }
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    state->dmr_so = 0;
    state->dmr_soR = 0;
    return ok ? 0 : 1;
}

/* A UDT header (DPF 0, 24 to 42) keyed under the default access key, then its continuation through the burst handler
   with its CRC16 right or one bit off (issue #1139): the keyed header is checked content, so a good continuation
   publishes its text clean in strict mode and with -F, and a bad one fails on its own check (a failure under -F,
   nothing in strict mode), never RAS. */
static int
test_keyed_udt_header(dsd_opts* opts, dsd_state* state) {
    static const uint8_t k_udt_hdr[12] = {0x00, 0x04, 0, 0, 42, 0, 0, 24, 0, 0, 0, 0};
    int rc = 0;
    for (int strict = 0; strict <= 1; ++strict) {
        for (int payload_ok = 1; payload_ok >= 0; --payload_ok) {
            opts->aggressive_framesync = strict ? 1 : 0;
            opts->dmr_crc_relaxed_default = strict ? 0 : 1;
            state->currentslot = 0;
            uint8_t udt[12] = {'H', 'E', 'L', 'L', 'O', 0, 0, 0, 0, 0, 0, 0};
            uint8_t bits[96];
            unpack(udt, bits, sizeof udt);
            const uint16_t crc = (uint16_t)dsd_crc_ccitt16_bits(bits, 80);
            udt[10] = (uint8_t)(crc >> 8);
            udt[11] = (uint8_t)(crc ^ (payload_ok ? 0U : 1U));
            const uint64_t before = state->event_history_s[0].push_seq;
            v4_send_ras_burst(opts, state, k_udt_hdr, 0x06, 0);
            unpack(udt, bits, sizeof udt);
            send_burst_bits(opts, state, bits, k_no_reserved, 0x07);
            const uint64_t added = state->event_history_s[0].push_seq - before;
            const Event_History* row = newest_row(state, 0);
            int ok;
            if (payload_ok) {
                ok = added == 1U && strstr(row->text_message, "HELLO") != NULL && row->crc_invalid == 0U;
            } else if (strict) {
                ok = added == 0U;
            } else {
                ok = added == 1U && strstr(row->text_message, "HELLO") != NULL && row->crc_invalid == DSD_CRC_FAILED;
            }
            if (!ok) {
                DSD_FPRINTF(stderr, "\n#1139 keyed UDT header, %s, continuation %s: added %llu crc %02X\n %s\n",
                            strict ? "strict" : "-F", payload_ok ? "good" : "bad", (unsigned long long)added,
                            row->crc_invalid, row->event_string);
                rc = 1;
            }
        }
    }
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    return rc;
}

static const v4_case k_v4_cases[] = {
    {.what = "keyed headers, strict", .strict = 1, .pos = POS_CREDITED, .notice = "LRRP SRC: 2002; ("},
    {.what = "keyed headers, -F", .pos = POS_CREDITED, .notice = "LRRP SRC: 2002; ("},
    {.what = "keyed headers, the IPv4 source another radio", .ip_src = 2003, .pos = POS_ANON, .notice = "LRRP"},
    {.what = "another system's key, -F",
     .hdr = V4_OTHER_KEY,
     .trail = V4_OTHER_KEY,
     .notice = "Position suppressed (RAS)"},
    {.what = "another system's key, strict", .strict = 1, .hdr = V4_OTHER_KEY, .trail = V4_OTHER_KEY},
    {.what = "keyed header, another key's terminator and response, -F",
     .trail = V4_OTHER_KEY,
     .pos = POS_CREDITED,
     .notice = "LRRP SRC: 2002; ("},
    {.what = "keyed header, another key's terminator and response, strict",
     .strict = 1,
     .trail = V4_OTHER_KEY,
     .pos = POS_CREDITED,
     .notice = "LRRP SRC: 2002; ("},
    {.what = "another key's header, keyed terminator and response, -F",
     .hdr = V4_OTHER_KEY,
     .notice = "Position suppressed (RAS)"},
    {.what = "keyed headers, the second CRC-9 failed", .crc9_fail = 2, .notice = "Position suppressed (CRC ERR)"},
    {.what = "keyed headers, the CRC-32 failed", .crc32_fail = 1, .notice = "Position suppressed (CRC ERR)"},
    {.what = "keyed headers inside a failed enclosing scope, -F",
     .outer_fail = 1,
     .notice = "Position suppressed (CRC ERR)"},
    {.what = "keyed headers inside a failed enclosing scope, strict",
     .strict = 1,
     .outer_fail = 1,
     .notice = "Position suppressed (CRC ERR)"},
};

static int
test_ipv4_lrrp_keyed_headers(dsd_opts* opts, dsd_state* state) {
    char loc[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(loc, sizeof loc, "dmr-1139-ipv4");
    assert(fd >= 0 && dsd_close(fd) == 0);
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", loc);
    opts->lrrp_file_output = 1;
    opts->payload = 0;
    int rc = 0;
    for (size_t i = 0; i < sizeof k_v4_cases / sizeof k_v4_cases[0]; ++i) {
        rc |= run_v4_case(opts, state, &k_v4_cases[i], loc);
    }
    opts->lrrp_file_output = 0;
    if (dsd_remove_file(loc) != 0) {
        rc = 1;
    }
    return rc;
}

/* A data header's group qualifier counts as checked only when the header's own check passed: under -F a RAS-accepted
   or failed group header leaves none, and a clean proprietary extension keeps the one its standard header set. */
static int
test_checked_group_needs_checked_header(dsd_opts* opts, dsd_state* state) {
    const uint8_t group_hdr[12] = {0x82, 0x90, 0, 0, 0x64, 0, 0x04, 0x42, 0x82, 0, 0, 0};
    const uint8_t ext[12] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32, 0, 0, 0, 0, 0};
    opts->aggressive_framesync = 0;
    opts->dmr_crc_relaxed_default = 1;
    state->currentslot = 0;
    int rc = 0;
    for (int how = 0; how < 3; ++how) {
        send_header_as(opts, state, group_hdr, HDR_CHECKED);
        const uint8_t clean = state->dmr_data_checked_group[0];
        send_header_as(opts, state, ext, HDR_CHECKED);
        const uint8_t after_ext = state->dmr_data_checked_group[0];
        if (how == 0) {
            if (clean != 1U || after_ext != 1U) {
                DSD_FPRINTF(stderr, "\nchecked group: clean header %u, after its extension %u\n", clean, after_ext);
                rc = 1;
            }
            continue;
        }
        send_header_as(opts, state, group_hdr, how == 1 ? HDR_RAS : HDR_FAILED);
        if (state->dmr_data_target_is_group[0] != 1U || state->dmr_data_checked_group[0] != 0U) {
            DSD_FPRINTF(stderr, "\nchecked group after a %s group header: %u (G/I %u)\n", how == 1 ? "RAS" : "failed",
                        state->dmr_data_checked_group[0], state->dmr_data_target_is_group[0]);
            rc = 1;
        }
    }
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 0;
    return rc;
}

int
main(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    state->event_history_s = calloc(2, sizeof(Event_History_I));
    assert(state->event_history_s);
    for (int slot = 0; slot < 2; ++slot) {
        init_event_history(&state->event_history_s[slot], 0, 255);
    }
    state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "dmr-event-crc");
    assert(fd >= 0);
    assert(dsd_close(fd) == 0);
    DSD_SNPRINTF(opts->event_out_file, sizeof opts->event_out_file, "%s", path);

    opts->aggressive_framesync = 1;
    uint64_t before = state->event_history_s[0].push_seq;
    send_udt(opts, state, 1, 0);
    expect_event(state, 0, before, 0, 0, "");
    send_mnis(opts, state, 1, 1, 0);
    expect_event(state, 0, before, 0, 0, "");
    send_unknown(opts, state, 1, 0, 1);
    expect_event(state, 0, before, 0, 0, "");

    /* A CRC-valid next packet remains usable after strict rejection. */
    send_udt(opts, state, 1, 1);
    expect_event(state, 0, before, 1, 0, "HELLO");
    before++;
    send_mnis(opts, state, 1, 1, 1);
    expect_event(state, 0, before, 1, 0, "IP ID: 5501");
    before++;
    send_captured_mnis(opts, state, 0);
    expect_event(state, 0, before++, 1, 0, "IP ID: F732");
    send_captured_mnis(opts, state, 1);
    expect_event(state, 0, before, 0, 0, "");

    opts->aggressive_framesync = 0;
    send_udt(opts, state, 1, 0);
    expect_event(state, 0, before++, 1, 1, "HELLO");
    send_mnis(opts, state, 1, 1, 0);
    expect_event(state, 0, before++, 1, 1, "IP ID: 5501");
    send_mnis(opts, state, 0, 1, 1);
    expect_event(state, 0, before++, 1, 1, "IP ID: 5501");
    send_mnis(opts, state, 1, 0, 1);
    expect_event(state, 0, before++, 1, 1, "IP ID: 5501");
    send_udt(opts, state, 0, 1);
    expect_event(state, 0, before++, 1, 1, "HELLO");
    send_unknown(opts, state, 0, 1, 0);
    expect_event(state, 0, before++, 1, 1, "Unknown PDU");
    send_unknown(opts, state, 1, 0, 1);
    expect_event(state, 0, before++, 1, 1, "ENC PDU");
    send_udt(opts, state, 1, 1);
    expect_event(state, 0, before++, 1, 0, "HELLO");

    // Fully BPTC-encoded header 025000002A00001881000000, with reserved R bits = 4.
    // Its ordinary header CRC fails, but no FEC error prevents the relaxed RAS heuristic.
    // The following packet CRC passes: only the original header verdict can mark this event.
    static const uint8_t ras_burst[25] = {0x48, 0x14, 0x82, 0x24, 0x24, 0x3A, 0x08, 0xA8, 0x01, 0x60, 0x11, 0x21, 0x01,
                                          0x52, 0x8B, 0x85, 0x08, 0x60, 0x0C, 0x40, 0x19, 0x20, 0x46, 0x0C, 0xA0};
    uint8_t info[200];
    uint8_t block[12] = {0};
    InitAllFecFunction();
    assert(dmr_test_check_reference_burst());
    unpack(ras_burst, info, sizeof ras_burst);
    state->symbol_clock += 288U;
    dmr_data_burst_handler(opts, state, info, 0x06, NULL);
    assemble(opts, state, block, 12, 0x07, 1);
    expect_event(state, 0, before++, 1, DSD_CRC_RAS_UNVERIFIED, "Unknown PDU");
    send_unknown(opts, state, 1, 1, 0);
    expect_event(state, 0, before++, 1, 0, "Unknown PDU");

    // A rejected replacement header must disarm an older, still-armed assembly.
    opts->aggressive_framesync = 1;
    uint8_t hdr[12] = {0x02, 0x50, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    header(opts, state, hdr, 1);
    header(opts, state, hdr, 0);
    assemble(opts, state, block, 12, 0x07, 1);
    expect_event(state, 0, before, 0, 0, "");
    opts->aggressive_framesync = 0;

    // Preserve RAS MBC decoding only with a checked continuation, without laundering its header.
    // This BPTC codeword carries an MBC header with CSBKO 25 (190000000000000000000000), reserved bits = 4. The PDU is
    // decoded when the control channel heartbeat runs; its header's LB is clear, so it is never read as a C_ALOHA.
    static const uint8_t ras_mbc[25] = {0x40, 0x10, 0x00, 0x25, 0x00, 0x04, 0x00, 0x20, 0x00, 0x38, 0x01, 0x10, 0x01,
                                        0x80, 0x08, 0x80, 0x0D, 0x00, 0x04, 0x00, 0x28, 0x00, 0x24, 0x00, 0x40};
    for (int mode = 0; mode < 3; mode++) {
        opts->aggressive_framesync = mode == 1;
        state->dmr_t3_syscode = 0xFFFF;
        state->last_cc_sync_time = 0;
        unpack(ras_mbc, info, sizeof ras_mbc);
        dmr_data_burst_handler(opts, state, info, 0x04, NULL);
        DSD_MEMSET(block, 0, sizeof block);
        block[0] = 0x80; // Last continuation.
        uint8_t bits[96];
        unpack(block, bits, sizeof block);
        const uint16_t crc = (uint16_t)dsd_crc_ccitt16_bits(bits, 80);
        block[10] = (uint8_t)(crc >> 8);
        block[11] = (uint8_t)(crc ^ (mode == 2));
        // The continuation goes through the real burst handler: it has no CRC of its own and must not classify
        // itself, so the header's RAS provenance and the continuation's CRC16 decide.
        unpack(block, bits, sizeof block);
        send_burst_bits(opts, state, bits, k_no_reserved, 0x05);
        assert((state->last_cc_sync_time != 0) == (mode == 0));
        assert(state->dmr_t3_syscode == 0xFFFF);
    }
    opts->aggressive_framesync = 0;

    state->currentslot = 1;
    send_udt(opts, state, 1, 1);
    expect_event(state, 1, 0, 1, 0, "HELLO");
    /* The separately configured DMR relaxation has the same publication policy as -F. */
    opts->aggressive_framesync = 1;
    opts->dmr_crc_relaxed_default = 1;
    send_udt(opts, state, 1, 0);
    expect_event(state, 1, 1, 1, 1, "HELLO");

    FILE* log = dsd_fopen_private(path, "rb");
    assert(log);
    char line[4096];
    unsigned marked = 0;
    unsigned ras = 0;
    unsigned clean = 0;
    unsigned marked_text = 0;
    while (fgets(line, sizeof line, log)) {
        if (strstr(line, "[CRC ERR]")) {
            marked++;
            marked_text += strstr(line, "Text:") != NULL && strstr(line, "HELLO") != NULL;
        } else if (strstr(line, "[RAS]")) {
            ras++;
        } else {
            clean++;
        }
    }
    fclose(log);
    // The RAS-accepted header's event is [RAS] in -J, not [CRC ERR]. The clean captured LRRP report's notice carries
    // its admitted position, so it adds its GPS line (issue #800).
    assert(marked + ras + clean > 0U);
    assert(marked == 11 && ras == 1 && clean == 10 && marked_text == 3);
    assert(dsd_remove_file(path) == 0);
    opts->event_out_file[0] = '\0';
    test_ras_data_provenance(opts, state);
    test_ras_voice_row();
    int rc = test_mnis_location_file(opts, state);
    rc |= test_sap3_ars_real_path(opts, state);
    rc |= test_sap3_lrrp_location_rows(opts, state);
    rc |= test_position_origin_across_retune(opts, state);
    rc |= test_position_group_from_checked_header(opts, state);
    rc |= test_failed_locn_prints_no_content(opts, state);
    rc |= test_mnis_unchecked_trailer(opts, state);
    rc |= test_mnis_locn_text_needs_admission(opts, state);
    rc |= test_mnis_long_lrrp_document(opts, state);
    rc |= test_impossible_padding_gives_no_position(opts, state);
    rc |= test_lrrp_summary_motion(opts, state);
    rc |= test_mnis_lrrp_ras_header_anonymous(opts, state);
    rc |= test_ras_refused_report_details(opts, state);
    rc |= test_checked_group_needs_checked_header(opts, state);
    rc |= test_ras_lrrp_outside_the_exception(opts, state);
    rc |= test_ras_wire_mnis(opts, state);
    rc |= test_ras_wire_mnis_strict(opts, state);
    rc |= test_ipv4_lrrp_keyed_headers(opts, state);
    rc |= test_keyed_udt_header(opts, state);
    rc |= test_bp_wrong_key_keeps_no_response();
    rc |= test_confirmed_127_blocks(opts, state);
    rc |= test_t3_mbc_grant_channel_provenance(opts, state);
    rc |= test_t3_cmove_appended_block(opts, state);
    rc |= test_t3_mbc_header_only_reads_no_stale_block(opts, state);
    rc |= test_t3_mbc_header_only_disarms_the_assembly(opts, state);
    rc |= test_t3_mbc_grant_reads_only_one_block(opts, state);
    rc |= test_t3_foreign_block_check_only_where_repeated(opts, state);
    rc |= test_off_code_block_drops_packet(opts, state);
    rc |= test_off_code_confirmed_block_keeps_other_slot(opts, state);
    rc |= test_orphan_off_code_continuation_touches_nothing(opts, state);
    rc |= test_off_code_block_after_zero_bf_confirmed_header(opts, state);
    rc |= test_orphan_off_code_continuation_keeps_p_head(opts, state);
    rc |= test_off_code_udt_block_ends_the_format(opts, state);
    rc |= test_interrupted_header_keeps_other_slot(opts, state);
    rc |= test_off_code_hytera_header_does_not_rekey(opts, state);
    rc |= test_keyed_grant_follow(opts, state);
    dsd_state_ext_free_all(state);
    free(state->event_history_s);
    free(state);
    free(opts);
    if (rc == 0) {
        puts("DMR_EVENT_CRC: PASS");
    }
    return rc;
}
