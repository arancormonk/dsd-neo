// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/events.h>

#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/hytera_ota.h>
#include <dsd-neo/fec/bptc.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/protocol/dmr/r34_viterbi.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_abs_params.h"
#include "dmr_crc_provenance.h"
#include "dmr_dburst_profile.h"
#include "dmr_hytera.h"
#include "dmr_r34_internal.h"
#include "dmr_ras_mac.h"
#include "dsd-neo/core/safe_api.h"
#include "test_support.h"

static int g_pi_calls;
static int g_flco_calls;
static uint8_t g_flco_last_type;
static uint32_t g_flco_last_crc_correct;
static int g_cspdu_calls;
static uint32_t g_cspdu_last_crc_correct;
static int g_dheader_calls;
static uint8_t g_dheader_last_crc_flags;
static uint8_t g_dheader_last_scope;
static int g_block_assembler_calls;
static uint8_t g_block_assembler_last_len;
static uint8_t g_block_assembler_last_burst;
static uint8_t g_block_assembler_last_type;
static uint8_t g_block_assembler_last_bytes[25];
static int g_lip_calls;
static int g_lip_writes_gps;
static int g_notice_calls;
static int g_notice_protocol;
static uint64_t g_notice_source;
static char g_notice_text[128];
static dmr_burst_origin g_capture_origin;
static int g_reset_blocks_calls;
static uint16_t g_crc9_value; // what the ComputeCrc9Bit() stub returns
static uint32_t g_bptc_extract_errors;
static uint8_t g_bptc_reserved[3];
static uint8_t g_bptc_bits[96];
static int g_bptc_codeword_status;
static uint32_t g_bptc_codeword_distance;
static int g_r34_soft_status;
static int g_r34_hard_status;
static int g_r34_list_status;
static int g_r34_list_count;
static int g_r34_list_calls;
static int g_r34_hard_metric;
static int g_r34_soft_metric;
static uint8_t g_r34_soft_bytes[18];
static uint8_t g_r34_hard_bytes[18];
static dmr_r34_candidate g_r34_candidates[4];
static uint32_t g_lc_check;    // what the ComputeAndCorrectFullLinkControlCrc() stub returns
static uint32_t g_exact_check; // what the CheckFullLinkControlCrc() stub returns
static int g_hota_calls;       // dsd_hytera_ota_decrypt96() calls
static int g_evidence_calls;

static void
reset_handler_counters(void) {
    g_pi_calls = 0;
    g_flco_calls = 0;
    g_flco_last_type = 0;
    g_flco_last_crc_correct = 0;
    g_cspdu_calls = 0;
    g_cspdu_last_crc_correct = 0;
    g_dheader_calls = 0;
    g_dheader_last_crc_flags = 0;
    g_dheader_last_scope = 0;
    g_block_assembler_calls = 0;
    g_block_assembler_last_len = 0;
    g_block_assembler_last_burst = 0;
    g_block_assembler_last_type = 0;
    DSD_MEMSET(g_block_assembler_last_bytes, 0, sizeof(g_block_assembler_last_bytes));
    g_lip_calls = 0;
    g_lip_writes_gps = 0;
    g_notice_calls = 0;
    g_notice_protocol = -1;
    g_notice_source = UINT64_MAX;
    g_notice_text[0] = '\0';
    g_capture_origin = DMR_BURST_ORIGIN_UNKNOWN;
    g_reset_blocks_calls = 0;
    g_crc9_value = 0;
    g_bptc_extract_errors = 0;
    DSD_MEMSET(g_bptc_reserved, 0, sizeof(g_bptc_reserved));
    DSD_MEMSET(g_bptc_bits, 0, sizeof(g_bptc_bits));
    g_bptc_codeword_status = 1;
    g_bptc_codeword_distance = 0;
    g_r34_soft_status = 0;
    g_r34_hard_status = 0;
    g_r34_list_status = -1;
    g_r34_list_count = 0;
    g_r34_list_calls = 0;
    g_r34_hard_metric = 100;
    g_r34_soft_metric = 50;
    DSD_MEMSET(g_r34_soft_bytes, 0, sizeof(g_r34_soft_bytes));
    DSD_MEMSET(g_r34_hard_bytes, 0, sizeof(g_r34_hard_bytes));
    DSD_MEMSET(g_r34_candidates, 0, sizeof(g_r34_candidates));
    g_lc_check = 1U;
    g_exact_check = 0U;
    g_hota_calls = 0;
    g_evidence_calls = 0;
}

uint16_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
ComputeCrc9Bit(const uint8_t* bits, uint32_t len) {
    (void)bits;
    (void)len;
    return g_crc9_value;
}

uint16_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
ComputeCrcCCITT(const uint8_t* bits) {
    (void)bits;
    return 0;
}

uint8_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
ComputeCrc5Bit(const uint8_t* bits) {
    (void)bits;
    return 0;
}

uint32_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
ComputeAndCorrectFullLinkControlCrc(uint8_t* bytes, uint32_t* computed, uint32_t mask) {
    (void)bytes;
    (void)mask;
    if (computed != NULL) {
        *computed = 0;
    }
    return g_lc_check;
}

/* The Hytera OTA decryption entry: counted; its candidate is all zero, which the CheckFullLinkControlCrc() stub judges
   as g_exact_check says. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_hytera_ota_decrypt96(const uint8_t key[DSD_HYTERA_OTA_KEY_BYTES], uint8_t data_type, const uint8_t in[12],
                         uint8_t out[12]) {
    (void)key;
    (void)data_type;
    (void)in;
    g_hota_calls++;
    DSD_MEMSET(out, 0, 12U);
    return 0;
}

/* The syndrome-only check a voice LC with its reserved bits set gets: the stub parity never checks. */
uint32_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
CheckFullLinkControlCrc(const uint8_t* bytes, uint32_t mask) {
    (void)bytes;
    (void)mask;
    return g_exact_check;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
BPTCDeInterleaveDMRData(const uint8_t* input, uint8_t* output) {
    (void)input;
    if (output != NULL) {
        DSD_MEMSET(output, 0, 196U);
    }
}

uint32_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
BPTC_196x96_Extract_Data(uint8_t input[196], uint8_t output[96], uint8_t reserved[3]) {
    (void)input;
    if (output != NULL) {
        DSD_MEMCPY(output, g_bptc_bits, 96U);
    }
    if (reserved != NULL) {
        DSD_MEMCPY(reserved, g_bptc_reserved, 3U);
    }
    return g_bptc_extract_errors;
}

/* The codeword decoder reports the extractor's payload and R as a valid codeword at the configured distance. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
BPTC_196x96_Decode_Codeword(const uint8_t* input, uint8_t* out96, uint8_t* r3, uint32_t* distance) {
    (void)input;
    if (out96 == NULL || r3 == NULL || distance == NULL) {
        return 0;
    }
    if (g_bptc_codeword_status == 0) {
        DSD_MEMSET(out96, 0, 96U);
        DSD_MEMSET(r3, 0, 3U);
        *distance = 0;
        return 0;
    }
    DSD_MEMCPY(out96, g_bptc_bits, 96U);
    DSD_MEMCPY(r3, g_bptc_reserved, 3U);
    *distance = g_bptc_codeword_distance;
    return 1;
}

uint32_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
BPTC_128x77_Extract_Data(uint8_t input[8][16], uint8_t output[77]) {
    (void)input;
    if (output != NULL) {
        DSD_MEMSET(output, 0, 77U);
    }
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_r34_viterbi_decode(const uint8_t* dibits, uint8_t bytes18[18]) {
    (void)dibits;
    DSD_MEMCPY(bytes18, g_r34_hard_bytes, 18U);
    return g_r34_hard_status;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_r34_viterbi_decode_soft(const uint8_t* dibits, const uint8_t* reliab, uint8_t bytes18[18]) {
    (void)dibits;
    (void)reliab;
    DSD_MEMCPY(bytes18, g_r34_soft_bytes, 18U);
    return g_r34_soft_status;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_r34_viterbi_decode_list(const uint8_t* dibits, const uint8_t* reliab, dmr_r34_candidate* out, int max_candidates,
                            int* out_count) {
    (void)dibits;
    (void)reliab;
    g_r34_list_calls++;
    if (out != NULL && max_candidates > 0) {
        int count = g_r34_list_count;
        if (count > max_candidates) {
            count = max_candidates;
        }
        DSD_MEMCPY(out, g_r34_candidates, (size_t)count * sizeof(out[0]));
    }
    if (out_count != NULL) {
        *out_count = g_r34_list_count;
    }
    return g_r34_list_status;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_r34_candidate_metric(const uint8_t* dibits, const uint8_t* reliab, const uint8_t bytes18[18], int* out_metric) {
    (void)dibits;
    (void)reliab;
    if (bytes18 == NULL || out_metric == NULL) {
        return -1;
    }
    if (memcmp(bytes18, g_r34_hard_bytes, 18U) == 0) {
        *out_metric = g_r34_hard_metric;
        return 0;
    }
    if (memcmp(bytes18, g_r34_soft_bytes, 18U) == 0) {
        *out_metric = g_r34_soft_metric;
        return 0;
    }
    for (int i = 0; i < g_r34_list_count; i++) {
        if (memcmp(bytes18, g_r34_candidates[i].bytes18, 18U) == 0) {
            *out_metric = g_r34_candidates[i].metric;
            return 0;
        }
    }
    *out_metric = 1000;
    return 0;
}

void
dmr_pi(dsd_opts* opts, dsd_state* state, uint8_t PI_BYTE[], uint32_t CRCCorrect, uint32_t IrrecoverableErrors) {
    (void)opts;
    (void)state;
    (void)PI_BYTE;
    (void)CRCCorrect;
    (void)IrrecoverableErrors;
    g_pi_calls++;
}

void
dmr_flco(dsd_opts* opts, dsd_state* state, uint8_t lc_bits[], uint32_t CRCCorrect, uint32_t* IrrecoverableErrors,
         uint8_t type) {
    (void)opts;
    (void)state;
    (void)lc_bits;
    (void)IrrecoverableErrors;
    g_flco_calls++;
    g_flco_last_type = type;
    g_flco_last_crc_correct = CRCCorrect;
}

void
dmr_cspdu_ex(dsd_opts* opts, dsd_state* state, uint8_t cs_pdu_bits[], uint8_t cs_pdu[], uint32_t CRCCorrect,
             uint32_t IrrecoverableErrors, const dmr_cspdu_shape* shape) {
    (void)opts;
    (void)state;
    (void)cs_pdu_bits;
    (void)cs_pdu;
    (void)IrrecoverableErrors;
    (void)shape;
    g_cspdu_calls++;
    g_cspdu_last_crc_correct = CRCCorrect;
}

void
dmr_dheader_classified(dsd_opts* opts, dsd_state* state, uint8_t* dheader, uint8_t* dheader_bits, uint8_t crc_flags,
                       uint32_t IrrecoverableErrors) {
    (void)opts;
    (void)dheader;
    (void)dheader_bits;
    (void)IrrecoverableErrors;
    g_dheader_calls++;
    g_dheader_last_crc_flags = crc_flags;
    g_dheader_last_scope = state->event_crc_invalid[state->currentslot & 1];
}

void
dmr_block_assembler(dsd_opts* opts, dsd_state* state, uint8_t block_bytes[], uint8_t block_len, uint8_t databurst,
                    uint8_t type) {
    (void)opts;
    (void)state;
    g_block_assembler_calls++;
    g_block_assembler_last_len = block_len;
    g_block_assembler_last_burst = databurst;
    g_block_assembler_last_type = type;
    if (block_bytes != NULL) {
        const size_t copy_len =
            block_len < sizeof(g_block_assembler_last_bytes) ? block_len : sizeof(g_block_assembler_last_bytes);
        DSD_MEMCPY(g_block_assembler_last_bytes, block_bytes, copy_len);
    }
}

/* dmr_block.c's predicate without the assembler's admission checks (header binding, timing, pending proprietary header,
   data type), which this fixture has no reception or packet for: the lane's confirmed first try is armed and tracked. */
int
dmr_confirmed_packet_armed(const dsd_state* state, uint8_t slot, uint8_t databurst) {
    (void)databurst;
    const uint8_t lane = slot & 1U;
    return state->data_header_valid[lane] == 1U && state->data_conf_data[lane] == 1U
           && state->data_dbsn_have[lane] != 0U;
}

/* The over-the-air slot of the lane, as the two-slot decoder names it (dmr_air_slot_prefix()). */
void
dsd_receive_identity_current(const dsd_state* state, int protocol, int slot, dsd_receive_identity* out) {
    (void)state;
    (void)protocol;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->slot = (uint8_t)(slot + 1);
}

/* No keyed check matches here: a RAS signature takes the -F path (the real check is tested in DMR_RAS_MAC and
   DMR_RAS_SIGNATURE). */
int
dmr_ras_mac_verifies(uint8_t databurst, const uint8_t* payload, uint32_t received_check) {
    (void)databurst;
    (void)payload;
    (void)received_check;
    return 0;
}

void
dmr_reset_blocks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_reset_blocks_calls++;
}

/* No scan scope here: the configured Relaxed CRC is the pair in dsd_opts. */
int
dsd_scan_mode_configured_relaxed_crc(const dsd_opts* opts, const dsd_state* state) {
    (void)state;
    return dsd_opts_relaxed_crc(opts);
}

void
lip_protocol_decoder(const dsd_opts* opts, dsd_state* state, const uint8_t* lc_bits) {
    (void)opts;
    (void)lc_bits;
    g_lip_calls++;
    // An admitted reply leaves its text for the burst's own notice.
    if (g_lip_writes_gps) {
        DSD_SNPRINTF(state->dmr_embedded_gps[state->currentslot & 1], sizeof state->dmr_embedded_gps[0], "%s",
                     "218; LIP: test");
    }
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    (void)opts;
    (void)state;
    (void)slot;
    g_notice_calls++;
    g_notice_protocol = observation->protocol;
    g_notice_source = observation->ota_source_id;
    DSD_SNPRINTF(g_notice_text, sizeof g_notice_text, "%s", notice);
    return 0;
}

static int
expect_u8(const char* tag, uint8_t got, uint8_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %u want %u\n", tag, (unsigned)got, (unsigned)want);
        return 1;
    }
    return 0;
}

static int
expect_u32(const char* tag, uint32_t got, uint32_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%08X want 0x%08X\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_true(const char* tag, int got) {
    if (!got) {
        DSD_FPRINTF(stderr, "%s: expected true\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
write_bits_u32(uint8_t* bits, size_t start, size_t count, uint32_t value) {
    for (size_t i = 0; i < count; i++) {
        const size_t shift = count - 1U - i;
        bits[start + i] = (uint8_t)((value >> shift) & 1U);
    }
}

static void
write_byte_bits(uint8_t* bits, size_t start, uint8_t value) {
    write_bits_u32(bits, start, 8U, value);
}

static void
write_confirmed_crc9_payload(uint8_t* bits, uint8_t dbsn, uint16_t crc_mask) {
    write_bits_u32(bits, 0U, 7U, dbsn);
    write_bits_u32(bits, 7U, 9U, crc_mask);
}

static void
write_confirmed_crc9_bytes(uint8_t* bytes, uint8_t dbsn, uint16_t crc_mask) {
    uint8_t bits[144];
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_confirmed_crc9_payload(bits, dbsn, crc_mask);
    dsd_pack_bits_to_bytes(bits, sizeof(bits), bytes, 18U, 18U);
}

static void
prepare_handler_state(dsd_opts* opts, dsd_state* state, uint8_t info[196], uint8_t databurst, uint8_t conf_data,
                      uint8_t header_format, int audio_in_type) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(info, 0, 196U);
    reset_handler_counters();
    opts->audio_in_type = audio_in_type;
    state->currentslot = 1;
    state->dmr_color_code = 16;
    state->data_p_head[1] = 1;
    state->data_conf_data[1] = conf_data;
    state->data_header_format[1] = header_format;
    state->data_header_valid[1] = 1; // a packet is armed on the lane
    if (databurst == 0x0BU) {
        info[4] = 0;
    }
}

typedef struct {
    uint8_t databurst;
    uint8_t confirmed;
    uint8_t header_format;
    const char* subtype;
    uint32_t crcmask;
    uint8_t flags;
    uint8_t crclen;
    uint8_t pdu_len;
    uint8_t pdu_start;
} expected_profile;

static int
test_profile_contracts(void) {
    static const expected_profile expected[] = {
        {0x00U, 0U, 1U, " PI  ", 0x6969U, DMR_DBURST_F_BPTC, 16U, 12U, 0U},
        {0x01U, 0U, 1U, " VLC ", 0x969696U, DMR_DBURST_F_BPTC | DMR_DBURST_F_LC, 24U, 12U, 0U},
        {0x02U, 0U, 1U, " TLC ", 0x999999U, DMR_DBURST_F_BPTC | DMR_DBURST_F_LC, 24U, 12U, 0U},
        {0x03U, 0U, 1U, " CSBK ", 0xA5A5U, DMR_DBURST_F_BPTC, 16U, 12U, 0U},
        {0x04U, 0U, 1U, " MBCH ", 0xAAAAU, DMR_DBURST_F_BPTC, 16U, 12U, 0U},
        {0x05U, 0U, 1U, " MBCC ", 0U, DMR_DBURST_F_BPTC, 0U, 12U, 0U},
        {0x06U, 0U, 1U, " DATA ", 0xCCCCU, DMR_DBURST_F_BPTC, 16U, 12U, 0U},
        {0x07U, 0U, 1U, " R12U ", 0x0F0U, DMR_DBURST_F_BPTC, 9U, 12U, 0U},
        {0x07U, 1U, 1U, " R12C ", 0x0F0U, DMR_DBURST_F_BPTC, 9U, 10U, 2U},
        {0x07U, 0U, 0U, " UDTU ", 0x0F0U, DMR_DBURST_F_BPTC | DMR_DBURST_F_UDT, 9U, 12U, 0U},
        {0x07U, 1U, 0U, " UDTC ", 0x0F0U, DMR_DBURST_F_BPTC | DMR_DBURST_F_UDT, 9U, 10U, 2U},
        {0x08U, 0U, 1U, " R34U ", 0x1FFU, DMR_DBURST_F_TRELLIS, 9U, 18U, 0U},
        {0x08U, 1U, 1U, " R34C ", 0x1FFU, DMR_DBURST_F_TRELLIS, 9U, 16U, 2U},
        {0x09U, 0U, 1U, " IDLE ", 0U, 0U, 0U, 0U, 0U},
        {0x0AU, 0U, 1U, " R_1U ", 0x10FU, DMR_DBURST_F_FULL, 9U, 24U, 0U},
        {0x0AU, 1U, 1U, " R_1C ", 0x10FU, DMR_DBURST_F_FULL, 9U, 22U, 2U},
        {0x0BU, 0U, 1U, " USBD ", 0x3333U, DMR_DBURST_F_BPTC, 16U, 12U, 0U},
        {0xEBU, 0U, 1U, NULL, 0U, DMR_DBURST_F_EMB, 5U, 9U, 0U},
        {0x40U, 0U, 1U, " _UNK ", 0U, DMR_DBURST_F_FULL, 0U, 25U, 0U},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        const expected_profile* want = &expected[i];
        dmr_dburst_profile got;
        dmr_dburst_profile_resolve(want->databurst, want->confirmed, want->header_format, &got);
        char tag[64];
        DSD_SNPRINTF(tag, sizeof(tag), "profile[%zu] flags", i);
        rc |= expect_u8(tag, got.flags, want->flags);
        DSD_SNPRINTF(tag, sizeof(tag), "profile[%zu] crc length", i);
        rc |= expect_u8(tag, got.crclen, want->crclen);
        DSD_SNPRINTF(tag, sizeof(tag), "profile[%zu] crc mask", i);
        rc |= expect_u32(tag, got.crcmask, want->crcmask);
        DSD_SNPRINTF(tag, sizeof(tag), "profile[%zu] PDU length", i);
        rc |= expect_u8(tag, got.pdu_len, want->pdu_len);
        DSD_SNPRINTF(tag, sizeof(tag), "profile[%zu] PDU start", i);
        rc |= expect_u8(tag, got.pdu_start, want->pdu_start);
        if ((got.subtype == NULL) != (want->subtype == NULL)
            || (got.subtype != NULL && strcmp(got.subtype, want->subtype) != 0)) {
            DSD_FPRINTF(stderr, "profile[%zu] subtype: got '%s' want '%s'\n", i, got.subtype ? got.subtype : "(null)",
                        want->subtype ? want->subtype : "(null)");
            rc = 1;
        }
    }
    return rc;
}

static int
test_handler_dispatch_paths(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];
    uint8_t reliab[98];

    prepare_handler_state(&opts, &state, info, 0x03U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x03U, NULL);
    rc |= expect_u8("csbk-call", (uint8_t)g_cspdu_calls, 1U);
    rc |= expect_u8("csbk-clears-head", state.data_p_head[1], 0U);
    rc |= expect_u8("csbk-crc-fails-with-stub-mask", (uint8_t)g_cspdu_last_crc_correct, 0U);
    rc |= expect_str("csbk-subtype", state.fsubtype, " CSBK ");

    prepare_handler_state(&opts, &state, info, 0x04U, 0U, 1U, 0);
    state.data_block_counter[1] = 7;
    dmr_data_burst_handler(&opts, &state, info, 0x04U, NULL);
    rc |= expect_u8("mbch-block-call", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("mbch-block-type", g_block_assembler_last_type, 2U);
    rc |= expect_u8("mbch-counter-reset", state.data_block_counter[1], 0U);

    prepare_handler_state(&opts, &state, info, 0x06U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x06U, NULL);
    rc |= expect_u8("data-header-call", (uint8_t)g_dheader_calls, 1U);
    rc |= expect_u8("data-header-keeps-head", state.data_p_head[1], 1U);
    rc |= expect_u8("data-header-crc-fails-with-stub-mask", g_dheader_last_crc_flags, DSD_CRC_FAILED);

    prepare_handler_state(&opts, &state, info, 0x07U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x07U, NULL);
    rc |= expect_u8("r12u-block-call", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("r12u-block-type", g_block_assembler_last_type, 1U);
    rc |= expect_u8("r12u-block-len", g_block_assembler_last_len, 12U);

    prepare_handler_state(&opts, &state, info, 0x07U, 1U, 0U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x07U, NULL);
    rc |= expect_u8("udtc-block-call", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("udtc-block-type", g_block_assembler_last_type, 3U);
    rc |= expect_u8("udtc-block-len", g_block_assembler_last_len, 10U);

    prepare_handler_state(&opts, &state, info, 0x08U, 0U, 1U, AUDIO_IN_SYMBOL_BIN);
    DSD_MEMSET(reliab, 17, sizeof(reliab));
    g_r34_hard_bytes[0] = 0x42U;
    g_r34_soft_bytes[0] = 0x99U;
    dmr_data_burst_handler(&opts, &state, info, 0x08U, reliab);
    rc |= expect_u8("r34u-block-call", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("r34u-block-burst", g_block_assembler_last_burst, 0x08U);
    rc |= expect_u8("r34u-block-len", g_block_assembler_last_len, 18U);
    rc |= expect_u8("r34u-symbol-replay-uses-unified-soft-candidate", g_block_assembler_last_bytes[0], 0x99U);

    prepare_handler_state(&opts, &state, info, 0x0AU, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x0AU, NULL);
    rc |= expect_u8("full-rate-block-call", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("full-rate-block-burst", g_block_assembler_last_burst, 0x0AU);
    rc |= expect_u8("full-rate-block-len", g_block_assembler_last_len, 24U);

    // An inbound (MS-sourced) USBD is a LIP Poll Response.
    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    dmr_data_burst_handler_origin(&opts, &state, info, 0x0BU, NULL, DMR_BURST_ORIGIN_MS);
    rc |= expect_u8("usbd-lip-call", (uint8_t)g_lip_calls, 1U);
    rc |= expect_str("usbd-subtype", state.fsubtype, " USBD ");

    // The stub CRC fails every USBD: strict mode publishes no failed DMR data, mixed mode follows the data gates.
    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    opts.aggressive_framesync = 1;
    dmr_data_burst_handler_origin(&opts, &state, info, 0x0BU, NULL, DMR_BURST_ORIGIN_MS);
    rc |= expect_u8("usbd-strict-crc-fail-no-lip", (uint8_t)g_lip_calls, 0U);
    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    opts.aggressive_framesync = 1;
    opts.dmr_crc_relaxed_default = 1;
    dmr_data_burst_handler_origin(&opts, &state, info, 0x0BU, NULL, DMR_BURST_ORIGIN_MS);
    rc |= expect_u8("usbd-relaxed-default-lip", (uint8_t)g_lip_calls, 1U);

    prepare_handler_state(&opts, &state, info, 0xEBU, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0xEBU, NULL);
    rc |= expect_u8("embedded-flco-call", (uint8_t)g_flco_calls, 1U);
    rc |= expect_u8("embedded-flco-type", g_flco_last_type, 3U);
    rc |= expect_u8("embedded-crc-correct", (uint8_t)g_flco_last_crc_correct, 1U);
    rc |= expect_u8("embedded-clears-head", state.data_p_head[1], 0U);

    return rc;
}

static int
test_handler_additional_dispatch_paths(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];

    prepare_handler_state(&opts, &state, info, 0x00U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x00U, NULL);
    rc |= expect_u8("pi-call", (uint8_t)g_pi_calls, 1U);
    rc |= expect_u8("pi-clears-head", state.data_p_head[1], 0U);

    prepare_handler_state(&opts, &state, info, 0x01U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x01U, NULL);
    rc |= expect_u8("vlc-flco-call", (uint8_t)g_flco_calls, 1U);
    rc |= expect_u8("vlc-flco-type", g_flco_last_type, 1U);
    rc |= expect_u8("vlc-crc-correct", (uint8_t)g_flco_last_crc_correct, 1U);

    prepare_handler_state(&opts, &state, info, 0x02U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x02U, NULL);
    rc |= expect_u8("tlc-flco-call", (uint8_t)g_flco_calls, 1U);
    rc |= expect_u8("tlc-flco-type", g_flco_last_type, 2U);

    prepare_handler_state(&opts, &state, info, 0x05U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x05U, NULL);
    rc |= expect_u8("mbcc-block-call", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("mbcc-block-type", g_block_assembler_last_type, 2U);
    rc |= expect_u8("mbcc-block-len", g_block_assembler_last_len, 12U);

    prepare_handler_state(&opts, &state, info, 0x40U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x40U, NULL);
    rc |= expect_str("unknown-handler-subtype", state.fsubtype, " _UNK ");
    rc |= expect_u8("unknown-handler-no-assembler", (uint8_t)g_block_assembler_calls, 0U);
    return rc;
}

static int capture_handler_stderr(dsd_opts* opts, dsd_state* state, uint8_t info[196], uint8_t databurst, char* out,
                                  size_t out_size);

static int
test_bptc_ras_and_usbd_services(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];

    prepare_handler_state(&opts, &state, info, 0x06U, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    dmr_data_burst_handler(&opts, &state, info, 0x06U, NULL);
    rc |= expect_u8("ras-data-header-call", (uint8_t)g_dheader_calls, 1U);
    rc |= expect_u8("ras-data-header-classified-ras", g_dheader_last_crc_flags, DSD_CRC_RAS_UNVERIFIED);
    rc |= expect_u8("ras-data-header-scope", g_dheader_last_scope, DSD_CRC_RAS_UNVERIFIED);

    // The header is classified by its own burst, never by an inherited scope, and the outer bit survives dispatch.
    prepare_handler_state(&opts, &state, info, 0x06U, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    state.event_crc_invalid[1] = DSD_CRC_FAILED;
    dmr_data_burst_handler(&opts, &state, info, 0x06U, NULL);
    rc |= expect_u8("ras-header-under-failed-scope-classified-ras", g_dheader_last_crc_flags, DSD_CRC_RAS_UNVERIFIED);
    rc |= expect_u8("ras-header-under-failed-scope-sees-both", g_dheader_last_scope,
                    (uint8_t)(DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED));
    rc |= expect_u8("ras-header-outer-scope-restored", state.event_crc_invalid[1], DSD_CRC_FAILED);

    prepare_handler_state(&opts, &state, info, 0x04U, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    dmr_data_burst_handler(&opts, &state, info, 0x04U, NULL);
    rc |= expect_u8("ras-mbc-header-provenance", state.data_header_crc_invalid[1], DSD_CRC_RAS_UNVERIFIED);
    prepare_handler_state(&opts, &state, info, 0x04U, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x04U, NULL);
    rc |= expect_u8("failed-mbc-header-provenance", state.data_header_crc_invalid[1], DSD_CRC_FAILED);

    // Byte 1 is the MFID only in a proprietary (DPF 15) header: Hytera's 0x68 there is not RAS.
    prepare_handler_state(&opts, &state, info, 0x06U, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    write_byte_bits(g_bptc_bits, 0U, 0x0FU);
    write_byte_bits(g_bptc_bits, 8U, 0x68U);
    dmr_data_burst_handler(&opts, &state, info, 0x06U, NULL);
    rc |= expect_u8("ras-disabled-by-proprietary-header-call", (uint8_t)g_dheader_calls, 1U);
    rc |= expect_u8("ras-disabled-crc-stays-failed", g_dheader_last_crc_flags, DSD_CRC_FAILED);

    // In an ordinary header byte 1 is SAP and pad-octet count, not a FID: 0x68 there stays RAS.
    prepare_handler_state(&opts, &state, info, 0x06U, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    write_byte_bits(g_bptc_bits, 8U, 0x68U);
    dmr_data_burst_handler(&opts, &state, info, 0x06U, NULL);
    rc |= expect_u8("ras-ordinary-header-byte1-0x68-call", (uint8_t)g_dheader_calls, 1U);
    rc |= expect_u8("ras-ordinary-header-byte1-0x68-classified-ras", g_dheader_last_crc_flags, DSD_CRC_RAS_UNVERIFIED);

    // A USBD carries payload in byte 1: 0x68 there stays RAS, and the relaxed path hands an inbound one to LIP.
    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    write_byte_bits(g_bptc_bits, 8U, 0x68U);
    g_capture_origin = DMR_BURST_ORIGIN_MS;
    {
        char out[4096];
        if (capture_handler_stderr(&opts, &state, info, 0x0BU, out, sizeof(out)) != 0) {
            DSD_FPRINTF(stderr, "USBD RAS capture failed\n");
            return 1;
        }
        rc |= expect_true("ras-usbd-byte1-0x68-marked-ras", strstr(out, "-RAS") != NULL);
        rc |= expect_u8("ras-usbd-byte1-0x68-lip", (uint8_t)g_lip_calls, 1U);
    }

    // A RAS burst is accepted only from a codeword within distance 4; one the decoder reaches further away, or none, is
    // a failure.
    prepare_handler_state(&opts, &state, info, 0x06U, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    g_bptc_codeword_distance = 5U;
    dmr_data_burst_handler(&opts, &state, info, 0x06U, NULL);
    rc |= expect_u8("ras-distance-5-crc-fails", g_dheader_last_crc_flags, DSD_CRC_FAILED);
    prepare_handler_state(&opts, &state, info, 0x06U, 0U, 1U, 0);
    g_bptc_reserved[2] = 1U;
    g_bptc_codeword_status = 0;
    dmr_data_burst_handler(&opts, &state, info, 0x06U, NULL);
    rc |= expect_u8("ras-no-codeword-crc-fails", g_dheader_last_crc_flags, DSD_CRC_FAILED);

    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    write_byte_bits(g_bptc_bits, 0U, 0x90U);
    dmr_data_burst_handler_origin(&opts, &state, info, 0x0BU, NULL, DMR_BURST_ORIGIN_MS);
    rc |= expect_u8("usbd-reserved-service-no-lip", (uint8_t)g_lip_calls, 0U);
    rc |= expect_str("usbd-reserved-service-subtype", state.fsubtype, " USBD ");
    return rc;
}

/* TS 102 361-1 9.3.26: on a first try (data_dbsn_have) every confirmed block takes the next zero-based data position
   (data_dbsn_expected); only one whose own CRC9 passed is checked against it. */
static int
test_confirmed_sequence_paths(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];

    // B2: a block whose CRC9 failed seeds no expected DBSN, under -F as under strict CRC: with no first try armed by a
    // header, nothing is tracked.
    prepare_handler_state(&opts, &state, info, 0x07U, 1U, 1U, 0);
    state.data_block_counter[1] = 4U;
    write_confirmed_crc9_payload(g_bptc_bits, 12U, 0U);
    dmr_data_burst_handler(&opts, &state, info, 0x07U, NULL);
    rc |= expect_u8("r12c-crc-records-failure", state.data_block_crc_valid[1][4], 0U);
    rc |= expect_u8("r12c-failed-block-seeds-nothing", state.data_dbsn_have[1], 0U);
    rc |= expect_u8("r12c-failed-block-no-expected", state.data_dbsn_expected[1], 0U);
    rc |= expect_u8("r12c-dispatched-untracked", (uint8_t)g_block_assembler_calls, 1U);

    // On a first try a failed block takes its position (3) whatever DBSN it reads as, and the packet goes on.
    prepare_handler_state(&opts, &state, info, 0x07U, 1U, 1U, 0);
    state.data_dbsn_have[1] = 1U;
    state.data_dbsn_expected[1] = 3U;
    state.data_block_counter[1] = 4U;
    write_confirmed_crc9_payload(g_bptc_bits, 12U, 0U);
    dmr_data_burst_handler(&opts, &state, info, 0x07U, NULL);
    rc |= expect_u8("r12c-failed-block-takes-position", state.data_dbsn_expected[1], 4U);
    rc |= expect_u8("r12c-failed-block-dispatched", (uint8_t)g_block_assembler_calls, 1U);

    // B3: a CRC9-good block at the wrong position drops its own slot's packet and nothing else: not the other slot's
    // assembly, MBC, CACH fragments or Capacity Plus CSBK state (no dmr_reset_blocks()). Strict CRC and -F alike.
    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        prepare_handler_state(&opts, &state, info, 0x0AU, 1U, 1U, 0);
        dsd_opts_set_relaxed_crc(&opts, relaxed);
        state.data_header_valid[1] = 1U;
        state.data_dbsn_have[1] = 1U;
        state.data_dbsn_expected[1] = 7U;
        state.data_block_counter[1] = 8U;
        state.data_header_valid[0] = 1U;
        state.data_conf_data[0] = 1U;
        state.data_block_counter[0] = 3U;
        state.data_byte_ctr[0] = 20U;
        state.dmr_pdu_sf[0][0] = 0x5AU;
        state.dmr_mbc_armed[0] = 1U;
        state.cap_plus_block_num[0] = 2U;
        write_confirmed_crc9_payload(info, 5U, 0x10FU);
        dmr_data_burst_handler(&opts, &state, info, 0x0AU, NULL);
        rc |= expect_u8("full-confirmed-seq-no-global-reset", (uint8_t)g_reset_blocks_calls, 0U);
        rc |= expect_u8("full-confirmed-seq-suppresses-dispatch", (uint8_t)g_block_assembler_calls, 0U);
        rc |= expect_u8("full-confirmed-seq-disarms-slot", state.data_header_valid[1], 0U);
        rc |= expect_u8("full-confirmed-seq-ends-confirmed", state.data_conf_data[1], 0U);
        rc |= expect_u8("full-confirmed-seq-ends-sequence", state.data_dbsn_have[1], 0U);
        rc |= expect_u8("full-confirmed-seq-keeps-other-header", state.data_header_valid[0], 1U);
        rc |= expect_u8("full-confirmed-seq-keeps-other-conf", state.data_conf_data[0], 1U);
        rc |= expect_u8("full-confirmed-seq-keeps-other-counter", (uint8_t)state.data_block_counter[0], 3U);
        rc |= expect_u8("full-confirmed-seq-keeps-other-bytes", (uint8_t)state.data_byte_ctr[0], 20U);
        rc |= expect_u8("full-confirmed-seq-keeps-other-sf", state.dmr_pdu_sf[0][0], 0x5AU);
        rc |= expect_u8("full-confirmed-seq-keeps-other-mbc", state.dmr_mbc_armed[0], 1U);
        rc |= expect_u8("full-confirmed-seq-keeps-cap-plus", state.cap_plus_block_num[0], 2U);
    }

    // The same block at its position joins and moves the position on.
    prepare_handler_state(&opts, &state, info, 0x0AU, 1U, 1U, 0);
    opts.aggressive_framesync = 1;
    state.data_dbsn_have[1] = 1U;
    state.data_dbsn_expected[1] = 5U;
    state.data_block_counter[1] = 6U;
    write_confirmed_crc9_payload(info, 5U, 0x10FU);
    dmr_data_burst_handler(&opts, &state, info, 0x0AU, NULL);
    rc |= expect_u8("full-confirmed-in-position-dispatched", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("full-confirmed-in-position-crc-records-pass", state.data_block_crc_valid[1][6], 1U);
    rc |= expect_u8("full-confirmed-in-position-advances", state.data_dbsn_expected[1], 6U);

    // No packet armed (a header with no blocks to follow, or one a later header disarmed): a stray CRC9-valid block at
    // the wrong position drops nothing and moves no position.
    prepare_handler_state(&opts, &state, info, 0x0AU, 1U, 1U, 0);
    opts.aggressive_framesync = 1;
    state.data_header_valid[1] = 0U;
    state.data_dbsn_have[1] = 1U;
    state.data_dbsn_expected[1] = 0U;
    state.dmr_lrrp_source[1] = 24U;
    write_confirmed_crc9_payload(info, 3U, 0x10FU);
    dmr_data_burst_handler(&opts, &state, info, 0x0AU, NULL);
    rc |= expect_u8("full-confirmed-disarmed-no-drop", state.data_dbsn_have[1], 1U);
    rc |= expect_u8("full-confirmed-disarmed-keeps-source", (uint8_t)state.dmr_lrrp_source[1], 24U);
    rc |= expect_u8("full-confirmed-disarmed-no-position", state.data_dbsn_expected[1], 0U);

    // A subsequent attempt (F 0: no sequence armed) may carry any DBSN.
    prepare_handler_state(&opts, &state, info, 0x0AU, 1U, 1U, 0);
    opts.aggressive_framesync = 1;
    state.data_block_counter[1] = 1U;
    write_confirmed_crc9_payload(info, 5U, 0x10FU);
    dmr_data_burst_handler(&opts, &state, info, 0x0AU, NULL);
    rc |= expect_u8("full-confirmed-retry-dispatched", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("full-confirmed-retry-untracked", state.data_dbsn_have[1], 0U);
    return rc;
}

/* B8: the rate-3/4 candidate selection prefers the DBSN of the block's data position, the same one the sequence check
   uses: after good block 0 and a failed block 1 it is 2, not the stale 1. CRC9 validity keeps priority, and a
   subsequent attempt (F 0) has no position to prefer. */
static int
test_trellis_position_preference(void) {
    int rc = 0;
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        return 1;
    }
    uint8_t info[196];
    uint8_t reliab[98];

    prepare_handler_state(opts, state, info, 0x08U, 1U, 1U, 0);
    opts->aggressive_framesync = 1;
    state->data_dbsn_have[1] = 1U;
    DSD_MEMSET(reliab, 7, sizeof(reliab));
    write_confirmed_crc9_bytes(g_r34_hard_bytes, 0U, 0x1FFU);
    g_r34_soft_status = -1;
    dmr_data_burst_handler(opts, state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-position-0-joins", (uint8_t)g_block_assembler_calls, 1U);

    write_confirmed_crc9_bytes(g_r34_hard_bytes, 1U, 0U);
    dmr_data_burst_handler(opts, state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-failed-block-joins", (uint8_t)g_block_assembler_calls, 2U);
    rc |= expect_u8("r34c-failed-block-takes-position", state->data_dbsn_expected[1], 2U);

    // Two CRC9-valid candidates: DBSN 1 with the better metric, DBSN 2 (the position) with the worse.
    write_confirmed_crc9_bytes(g_r34_hard_bytes, 1U, 0x1FFU);
    g_r34_hard_bytes[2] = 0xE1U;
    g_r34_hard_metric = 1;
    write_confirmed_crc9_bytes(g_r34_soft_bytes, 2U, 0x1FFU);
    g_r34_soft_bytes[2] = 0xE2U;
    g_r34_soft_metric = 50;
    g_r34_soft_status = 0;
    dmr_data_burst_handler(opts, state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-prefers-position", g_block_assembler_last_bytes[0], 0xE2U);
    rc |= expect_u8("r34c-position-2-joins", (uint8_t)g_block_assembler_calls, 3U);
    rc |= expect_u8("r34c-position-3-next", state->data_dbsn_expected[1], 3U);

    // F 0: a retry's DBSN 1, then two CRC9-valid candidates, DBSN 2 (the next serial) with the worse metric and DBSN 7
    // with the better: there is no position to prefer, so the lower metric wins.
    prepare_handler_state(opts, state, info, 0x08U, 1U, 1U, 0);
    opts->aggressive_framesync = 1;
    write_confirmed_crc9_bytes(g_r34_hard_bytes, 1U, 0x1FFU);
    g_r34_soft_status = -1;
    dmr_data_burst_handler(opts, state, info, 0x08U, reliab);
    write_confirmed_crc9_bytes(g_r34_hard_bytes, 7U, 0x1FFU);
    g_r34_hard_bytes[2] = 0xE1U;
    g_r34_hard_metric = 1;
    write_confirmed_crc9_bytes(g_r34_soft_bytes, 2U, 0x1FFU);
    g_r34_soft_bytes[2] = 0xE2U;
    g_r34_soft_metric = 50;
    g_r34_soft_status = 0;
    dmr_data_burst_handler(opts, state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-retry-lowest-metric", g_block_assembler_last_bytes[0], 0xE1U);

    // A disarmed packet (an MBC header or a later header took the lane) keeps no position to prefer, whatever its
    // stale expected DBSN says: of two CRC9-valid candidates the lower metric wins.
    prepare_handler_state(opts, state, info, 0x08U, 1U, 1U, 0);
    opts->aggressive_framesync = 1;
    state->data_header_valid[1] = 0U;
    state->data_dbsn_have[1] = 1U;
    state->data_dbsn_expected[1] = 2U;
    write_confirmed_crc9_bytes(g_r34_hard_bytes, 7U, 0x1FFU);
    g_r34_hard_bytes[2] = 0xE1U;
    g_r34_hard_metric = 1;
    write_confirmed_crc9_bytes(g_r34_soft_bytes, 2U, 0x1FFU);
    g_r34_soft_bytes[2] = 0xE2U;
    g_r34_soft_metric = 50;
    g_r34_soft_status = 0;
    dmr_data_burst_handler(opts, state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-disarmed-lowest-metric", g_block_assembler_last_bytes[0], 0xE1U);

    // No decoder gave a candidate: the zeroed block is no decode, so its CRC9 (here made to match) neither passes nor
    // is DBSN evidence: DBSN 0 at position 5 drops nothing, and the block takes its position with a failed verdict.
    prepare_handler_state(opts, state, info, 0x08U, 1U, 1U, 0);
    opts->aggressive_framesync = 1;
    state->data_dbsn_have[1] = 1U;
    state->data_dbsn_expected[1] = 5U;
    state->data_block_counter[1] = 6U;
    state->data_block_crc_valid[1][6] = 1U;
    g_r34_hard_status = -1;
    g_r34_soft_status = -1;
    g_r34_list_status = -1;
    g_crc9_value = 0x1FFU;
    dmr_data_burst_handler(opts, state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-no-candidate-dispatched", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("r34c-no-candidate-no-drop", state->data_dbsn_have[1], 1U);
    rc |= expect_u8("r34c-no-candidate-takes-position", state->data_dbsn_expected[1], 6U);
    rc |= expect_u8("r34c-no-candidate-verdict-failed", state->data_block_crc_valid[1][6], 0U);
    free(state);
    free(opts);
    return rc;
}

static int
test_trellis_candidate_and_fallback_paths(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];
    uint8_t reliab[98];

    prepare_handler_state(&opts, &state, info, 0x08U, 1U, 1U, 0);
    state.data_dbsn_have[1] = 1U;
    state.data_dbsn_expected[1] = 9U;
    state.data_block_counter[1] = 6U;
    DSD_MEMSET(reliab, 7, sizeof(reliab));
    g_r34_list_status = 0;
    g_r34_list_count = 2;
    write_confirmed_crc9_bytes(g_r34_candidates[0].bytes18, 3U, 0U);
    write_confirmed_crc9_bytes(g_r34_candidates[1].bytes18, 9U, 0x1FFU);
    dmr_data_burst_handler(&opts, &state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-list-crc-records-pass", state.data_block_crc_valid[1][6], 1U);
    rc |= expect_u8("r34c-list-decoder-used", (uint8_t)g_r34_list_calls, 1U);
    rc |= expect_u8("r34c-list-updates-dbsn", state.data_dbsn_expected[1], 10U);
    rc |= expect_u8("r34c-list-dispatches", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("r34c-list-block-len", g_block_assembler_last_len, 16U);

    prepare_handler_state(&opts, &state, info, 0x08U, 0U, 1U, 0);
    DSD_MEMSET(reliab, 13, sizeof(reliab));
    g_r34_soft_bytes[2] = 0xA5U;
    dmr_data_burst_handler(&opts, &state, info, 0x08U, reliab);
    rc |= expect_u8("r34u-soft-skips-list-decoder", (uint8_t)g_r34_list_calls, 0U);
    rc |= expect_u8("r34u-soft-fallback-dispatches", (uint8_t)g_block_assembler_calls, 1U);
    rc |= expect_u8("r34u-soft-fallback-len", g_block_assembler_last_len, 18U);
    rc |= expect_u8("r34u-soft-fallback-payload", g_block_assembler_last_bytes[2], 0xA5U);

    prepare_handler_state(&opts, &state, info, 0x08U, 1U, 1U, 0);
    state.data_dbsn_have[1] = 1U;
    state.data_dbsn_expected[1] = 9U;
    state.data_block_counter[1] = 7U;
    DSD_MEMSET(reliab, 19, sizeof(reliab));
    write_confirmed_crc9_bytes(g_r34_hard_bytes, 9U, 0x1FFU);
    g_r34_hard_bytes[2] = 0xA1U;
    g_r34_hard_metric = 120;
    write_confirmed_crc9_bytes(g_r34_soft_bytes, 9U, 0U);
    g_r34_soft_bytes[2] = 0xB2U;
    g_r34_soft_metric = 1;
    g_r34_list_status = 0;
    g_r34_list_count = 1;
    write_confirmed_crc9_bytes(g_r34_candidates[0].bytes18, 9U, 0U);
    g_r34_candidates[0].bytes18[2] = 0xC3U;
    g_r34_candidates[0].metric = 0;
    dmr_data_burst_handler(&opts, &state, info, 0x08U, reliab);
    rc |= expect_u8("r34c-valid-hard-candidate-crc", state.data_block_crc_valid[1][7], 1U);
    rc |= expect_u8("r34c-valid-hard-candidate-retained", g_block_assembler_last_bytes[0], 0xA1U);

    prepare_handler_state(&opts, &state, info, 0x08U, 1U, 1U, 0);
    state.data_dbsn_have[1] = 1U;
    state.data_dbsn_expected[1] = 9U;
    state.data_block_counter[1] = 8U;
    DSD_MEMSET(reliab, 23, sizeof(reliab));
    write_confirmed_crc9_bytes(g_r34_hard_bytes, 9U, 0U);
    g_r34_hard_bytes[2] = 0xD1U;
    g_r34_hard_metric = 1;
    write_confirmed_crc9_bytes(g_r34_soft_bytes, 3U, 0x1FFU);
    g_r34_soft_bytes[2] = 0xD2U;
    g_r34_soft_metric = 200;
    dmr_data_burst_handler(&opts, &state, info, 0x08U, reliab);
    // CRC9 validity outranks the position's DBSN: the valid candidate is chosen, and since it carries DBSN 3 at data
    // position 9 it is evidence that the block is not this packet's, so the packet is dropped (the failed candidate
    // with the expected DBSN would have joined).
    rc |= expect_u8("r34c-crc-valid-outranks-expected-dbsn", (uint8_t)g_block_assembler_calls, 0U);
    rc |= expect_u8("r34c-nonexpected-valid-crc-drops-packet", state.data_dbsn_have[1], 0U);
    rc |= expect_u8("r34c-nonexpected-valid-crc-ends-confirmed", state.data_conf_data[1], 0U);
    return rc;
}

static int
slurp_file(const char* path, char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return 1;
    }
    out[0] = '\0';

    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        return 1;
    }
    const size_t nread = fread(out, 1U, out_size - 1U, fp);
    out[nread] = '\0';
    (void)fclose(fp);
    return 0;
}

static int
capture_handler_stderr(dsd_opts* opts, dsd_state* state, uint8_t info[196], uint8_t databurst, char* out,
                       size_t out_size) {
    dsd_test_capture_stderr cap;

    if (out == NULL || out_size == 0U) {
        return 1;
    }
    out[0] = '\0';
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_dmr_dburst") != 0) {
        return 1;
    }

    dmr_data_burst_handler_origin(opts, state, info, databurst, NULL, g_capture_origin);

    if (dsd_test_capture_stderr_end(&cap) != 0) {
        (void)remove(cap.path);
        return 1;
    }

    const int rc = slurp_file(cap.path, out, out_size);
    (void)remove(cap.path);
    return rc;
}

/* Regression guard for #343: these format strings once carried an escaped backslash, so the
   dumps emitted a literal "\n" and were glued onto the tail of the sync banner. */
static int
test_console_dumps_use_real_newlines(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];
    char out[4096];

    prepare_handler_state(&opts, &state, info, 0x07U, 0U, 1U, 0);
    opts.payload = 1;
    if (capture_handler_stderr(&opts, &state, info, 0x07U, out, sizeof(out)) != 0) {
        DSD_FPRINTF(stderr, "payload dump capture failed\n");
        return 1;
    }
    rc |= expect_true("payload-dump-emits-no-escape", strstr(out, "\\n") == NULL);
    const char* payload = strstr(out, " DMR PDU Payload ");
    if (payload == NULL) {
        DSD_FPRINTF(stderr, "payload dump missing from output: '%s'\n", out);
        return 1;
    }
    rc |= expect_true("payload-dump-starts-on-own-line", memchr(out, '\n', (size_t)(payload - out)) != NULL);

    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    if (capture_handler_stderr(&opts, &state, info, 0x0BU, out, sizeof(out)) != 0) {
        DSD_FPRINTF(stderr, "USBD banner capture failed\n");
        return 1;
    }
    rc |= expect_true("usbd-banner-emits-no-escape", strstr(out, "\\n") == NULL);
    const char* usbd = strstr(out, " USBD - Service: ");
    if (usbd == NULL) {
        DSD_FPRINTF(stderr, "USBD banner missing from output: '%s'\n", out);
        return 1;
    }
    rc |= expect_true("usbd-banner-starts-on-own-line", memchr(out, '\n', (size_t)(usbd - out)) != NULL);
    return rc;
}

/* A USBD's raw payload can hold a LIP position and is printed before its CRC gate: like every raw dump it prints only
   with -Z (opts->payload); the service banner prints either way. */
static int
test_usbd_payload_needs_payload_option(void) {
    int rc = 0;
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        return 1;
    }
    uint8_t info[196];
    char out[4096];
    for (int payload = 0; payload <= 1 && rc == 0; ++payload) {
        prepare_handler_state(opts, state, info, 0x0BU, 0U, 1U, 0);
        opts->payload = payload;
        if (capture_handler_stderr(opts, state, info, 0x0BU, out, sizeof(out)) != 0) {
            DSD_FPRINTF(stderr, "USBD capture failed\n");
            rc = 1;
            break;
        }
        rc |= expect_true("usbd-banner-printed", strstr(out, " USBD - Service: ") != NULL);
        rc |= expect_true(payload ? "usbd-payload-with-Z" : "usbd-payload-not-without-Z",
                          (strstr(out, " - Payload: ") != NULL) == (payload == 1));
    }
    free(state);
    free(opts);
    return rc;
}

/* Structured DSP output is line oriented; every record must begin its own line so downstream
   parsers can split it, and so it stays consistent with the voice/SBRC writers. */
static int
test_dsp_structured_output_records_are_line_separated(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];
    char out[4096];
    char dsp_path[DSD_TEST_PATH_MAX];

    const int fd = dsd_test_mkstemp(dsp_path, sizeof(dsp_path), "dsdneo_dmr_dsp_out");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "DSP output temp file creation failed\n");
        return 1;
    }
    (void)dsd_close(fd);

    prepare_handler_state(&opts, &state, info, 0x07U, 0U, 1U, 0);
    opts.use_dsp_output = 1;
    DSD_SNPRINTF(opts.dsp_out_file, sizeof(opts.dsp_out_file), "%s", dsp_path);

    dmr_data_burst_handler(&opts, &state, info, 0x07U, NULL);

    const int read_rc = slurp_file(dsp_path, out, sizeof(out));
    (void)remove(dsp_path);
    if (read_rc != 0) {
        DSD_FPRINTF(stderr, "DSP output read back failed\n");
        return 1;
    }

    rc |= expect_true("dsp-output-emits-no-escape", strstr(out, "\\n") == NULL);
    rc |= expect_true("dsp-output-cach-record-on-own-line", strstr(out, "\n2 98 ") != NULL);
    rc |= expect_true("dsp-output-burst-record-on-own-line", strstr(out, "\n2 07 ") != NULL);
    return rc;
}

/* Spec 2.13: a LIP Poll Request (outbound, BS-sourced sync) and a Poll Response (inbound, MS-sourced sync) share USBD
   service 0 (TS 102 361-4 Tables 6.77 / 6.79). Only an inbound burst reaches the reply decoder; a request prints its
   polled radio; a direct-mode or unknown sync is undirected and never a position. A decoded reply is its own anonymous
   data notice with the hash shown as a hash. */
static int
test_usbd_direction(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t info[196];
    char out[4096];

    static const struct {
        dmr_burst_origin origin;
        int lip_calls;
        const char* printed;
        const char* tag;
    } cases[] = {
        {DMR_BURST_ORIGIN_MS, 1, "", "usbd-ms-reply"},
        {DMR_BURST_ORIGIN_BS, 0, "LIP Poll Request; TGT: 1193046; Response Delay: 1; PC: 0;", "usbd-bs-request"},
        {DMR_BURST_ORIGIN_DIRECT_TS1, 0, "undirected USBD", "usbd-direct-ts1"},
        {DMR_BURST_ORIGIN_DIRECT_TS2, 0, "undirected USBD", "usbd-direct-ts2"},
        {DMR_BURST_ORIGIN_UNKNOWN, 0, "undirected USBD", "usbd-unknown-origin"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
        g_capture_origin = cases[i].origin;
        g_lip_writes_gps = 1;
        // Poll Request layout: service 0, response delay 01, PC 0, payload 0, polled radio 0x123456 at bit 56.
        write_byte_bits(g_bptc_bits, 0U, 0x04U);
        write_byte_bits(g_bptc_bits, 56U, 0x12U);
        write_byte_bits(g_bptc_bits, 64U, 0x34U);
        write_byte_bits(g_bptc_bits, 72U, 0x56U);
        if (capture_handler_stderr(&opts, &state, info, 0x0BU, out, sizeof(out)) != 0) {
            DSD_FPRINTF(stderr, "%s: capture failed\n", cases[i].tag);
            return 1;
        }
        rc |= expect_u8(cases[i].tag, (uint8_t)g_lip_calls, (uint8_t)cases[i].lip_calls);
        rc |= expect_true(cases[i].tag, strstr(out, cases[i].printed) != NULL);
        if (cases[i].lip_calls != 0) {
            rc |= expect_u8("usbd-reply-notice", (uint8_t)g_notice_calls, 1U);
            rc |= expect_true("usbd-reply-notice-anonymous", g_notice_source == 0U);
            rc |= expect_true("usbd-reply-notice-inbound", g_notice_protocol == DSD_SYNC_DMR_MS_DATA);
            rc |= expect_true("usbd-reply-notice-hash", strstr(g_notice_text, "SRC(Hash): 086;") != NULL);
        } else {
            rc |= expect_u8("usbd-no-reply-no-notice", (uint8_t)g_notice_calls, 0U);
            rc |= expect_true("usbd-no-reply-no-gps", state.dmr_embedded_gps[1][0] == '\0');
        }
    }
    // A reply the decoder did not admit (no text) is no notice, and the slot keeps the text it had.
    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    DSD_SNPRINTF(state.dmr_embedded_gps[1], sizeof state.dmr_embedded_gps[1], "%s", "earlier fix");
    dmr_data_burst_handler_origin(&opts, &state, info, 0x0BU, NULL, DMR_BURST_ORIGIN_MS);
    rc |= expect_u8("usbd-refused-reply-no-notice", (uint8_t)g_notice_calls, 0U);
    rc |= expect_str("usbd-refused-reply-keeps-text", state.dmr_embedded_gps[1], "earlier fix");
    // The plain handler names no origin: never a reply.
    prepare_handler_state(&opts, &state, info, 0x0BU, 0U, 1U, 0);
    dmr_data_burst_handler(&opts, &state, info, 0x0BU, NULL);
    rc |= expect_u8("usbd-plain-handler-no-reply", (uint8_t)g_lip_calls, 0U);
    return rc;
}

static void
count_content_evidence(dsd_state* state, int level, uint32_t hold_ms) {
    (void)state;
    (void)level;
    (void)hold_ms;
    g_evidence_calls++;
}

/* What a burst left: the decryption calls, the LC dispatch and its verdict, the TDMA carrier and the scan activity
   evidence (the -Y content count and the quiet-check hook, with the setting on). */
typedef struct {
    int hota_calls;
    int flco_calls;
    uint32_t flco_crc_correct;
    uint8_t tdma;
    uint32_t content_seq;
    int evidence;
    char subtype[16];
} burst_outcome;

/* The 12 octets @p b sent as data type @p type through the handler, with or without a Hytera OTA key, the RS
   correction stub answering @p lc_check and the exact check stub @p exact_check. */
static burst_outcome
send_octets(uint8_t type, const uint8_t b[12], int key_loaded, uint32_t lc_check, uint32_t exact_check) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    burst_outcome d;
    DSD_MEMSET(&d, 0, sizeof d);
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        d.hota_calls = -1;
        return d;
    }
    uint8_t info[196];
    prepare_handler_state(opts, state, info, type, 0U, 1U, 0);
    opts->scan_skip_silent = 1;
    state->dmr_hytera_ota_key_present = (uint8_t)key_loaded;
    dsd_unpack_bytes_to_bits(b, 12U, g_bptc_bits, sizeof g_bptc_bits, 12U);
    g_lc_check = lc_check;
    g_exact_check = exact_check;
    const dsd_frame_sync_hooks hooks = {.content_evidence = count_content_evidence};
    dsd_frame_sync_hooks_set(&hooks);
    dmr_data_burst_handler_origin(opts, state, info, type, NULL, DMR_BURST_ORIGIN_BS);
    dsd_frame_sync_hooks_set(NULL);
    d.hota_calls = g_hota_calls;
    d.flco_calls = g_flco_calls;
    d.flco_crc_correct = g_flco_last_crc_correct;
    d.tdma = state->tdma_carrier;
    d.content_seq = state->scan_y_content_seq;
    d.evidence = g_evidence_calls;
    DSD_SNPRINTF(d.subtype, sizeof d.subtype, "%s", state->fsubtype);
    free(opts);
    free(state);
    return d;
}

static int
same_outcome(const burst_outcome* a, const burst_outcome* b) {
    return a->flco_calls == b->flco_calls && a->flco_crc_correct == b->flco_crc_correct && a->tdma == b->tdma
           && a->content_seq == b->content_seq && a->evidence == b->evidence && strcmp(a->subtype, b->subtype) == 0;
}

/* Only a voice LC header or terminator whose every clear reading failed is a decryption candidate. None is attempted
   for a clear LC whose RS check (or one-symbol correction) passed, for a header the Hytera Enhanced handler reads by its
   vendor checksum (ALG octet 0x42: PF 0, FLCO 0x02; FID 0x68), or for any other burst type, key or not. The same header
   with its vendor checksum corrupted is one, with a key only, and so is one with a valid checksum but another FID or
   another FLCO. A terminator has no vendor reading, so the same Enhanced
   word is one; its candidate fails the exact check and the burst dispatches as without a key: verdict, TDMA carrier
   and scan evidence, which a checked LC does count (the positive control). A failed clear reading whose candidate
   passes the exact check is adopted as a checked LC, with the same verdict, carrier and evidence. */
static int
test_hytera_ota_candidates(void) {
    int rc = 0;
    uint8_t enh[12] = {0x42, 0x68, 0x05, 0x12, 0x34, 0x56, 0x78, 0x9A, 0x00, 0x11, 0x22, 0x33};
    enh[8] = dmr_hytera_checksum(enh, 8U);
    static const uint8_t other[12] = {0x5A, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B};

    const burst_outcome header_none = send_octets(0x01U, enh, 0, 0U, 0U);
    const burst_outcome header_key = send_octets(0x01U, enh, 1, 0U, 0U);
    rc |= expect_u8("ota-enhanced-header-no-key-calls", (uint8_t)header_none.hota_calls, 0U);
    rc |= expect_u8("ota-enhanced-header-key-calls", (uint8_t)header_key.hota_calls, 0U);
    rc |= expect_u8("ota-enhanced-header-dispatch", (uint8_t)same_outcome(&header_none, &header_key), 1U);
    rc |= expect_u8("ota-enhanced-header-flco", (uint8_t)header_key.flco_calls, 1U);

    uint8_t enh_bad[12];
    DSD_MEMCPY(enh_bad, enh, sizeof enh_bad);
    enh_bad[8] ^= 0x01U;
    rc |= expect_u8("ota-enhanced-bad-checksum-no-key-calls",
                    (uint8_t)send_octets(0x01U, enh_bad, 0, 0U, 0U).hota_calls, 0U);
    rc |= expect_u8("ota-enhanced-bad-checksum-key-calls", (uint8_t)send_octets(0x01U, enh_bad, 1, 0U, 0U).hota_calls,
                    1U);
    /* A valid vendor checksum is not enough: another FID, or another FLCO, makes it a candidate again. */
    uint8_t enh_fid[12];
    uint8_t enh_flco[12];
    DSD_MEMCPY(enh_fid, enh, sizeof enh_fid);
    DSD_MEMCPY(enh_flco, enh, sizeof enh_flco);
    enh_fid[1] = 0x10U;
    enh_fid[8] = dmr_hytera_checksum(enh_fid, 8U);
    enh_flco[0] = 0x40U;
    enh_flco[8] = dmr_hytera_checksum(enh_flco, 8U);
    rc |= expect_u8("ota-enhanced-other-fid-key-calls", (uint8_t)send_octets(0x01U, enh_fid, 1, 0U, 0U).hota_calls, 1U);
    rc |=
        expect_u8("ota-enhanced-other-flco-key-calls", (uint8_t)send_octets(0x01U, enh_flco, 1, 0U, 0U).hota_calls, 1U);

    const burst_outcome term_none = send_octets(0x02U, enh, 0, 0U, 0U);
    const burst_outcome term_key = send_octets(0x02U, enh, 1, 0U, 0U);
    rc |= expect_u8("ota-terminator-no-key-calls", (uint8_t)term_none.hota_calls, 0U);
    rc |= expect_u8("ota-terminator-key-calls", (uint8_t)term_key.hota_calls, 1U);
    rc |= expect_u8("ota-terminator-failed-candidate-dispatch", (uint8_t)same_outcome(&term_none, &term_key), 1U);
    rc |= expect_u32("ota-terminator-verdict", term_key.flco_crc_correct, 0U);
    rc |= expect_u8("ota-terminator-failed-candidate-no-evidence", (uint8_t)(term_key.content_seq + term_key.tdma), 0U);

    for (uint8_t type = 0x01U; type <= 0x02U; type++) {
        const burst_outcome checked = send_octets(type, other, 1, 1U, 0U);
        rc |= expect_u8("ota-clear-rs-pass-calls", (uint8_t)checked.hota_calls, 0U);
        rc |= expect_u32("ota-clear-rs-pass-verdict", checked.flco_crc_correct, 1U);
        rc |= expect_u8("ota-clear-rs-pass-tdma", checked.tdma, 1U);
        rc |= expect_u32("ota-clear-rs-pass-content", checked.content_seq, 1U);
        rc |= expect_u8("ota-clear-rs-pass-hook", (uint8_t)checked.evidence, 1U);
    }

    for (uint8_t type = 0x01U; type <= 0x02U; type++) {
        const burst_outcome adopted = send_octets(type, other, 1, 0U, 1U);
        rc |= expect_u8("ota-adopted-calls", (uint8_t)adopted.hota_calls, 1U);
        rc |= expect_u8("ota-adopted-flco", (uint8_t)adopted.flco_calls, 1U);
        rc |= expect_u32("ota-adopted-verdict", adopted.flco_crc_correct, 1U);
        rc |= expect_u8("ota-adopted-tdma", adopted.tdma, 1U);
        rc |= expect_u32("ota-adopted-content", adopted.content_seq, 1U);
        rc |= expect_u8("ota-adopted-hook", (uint8_t)adopted.evidence, 1U);
        const burst_outcome unkeyed = send_octets(type, other, 0, 0U, 1U);
        rc |= expect_u8("ota-unkeyed-calls", (uint8_t)unkeyed.hota_calls, 0U);
        rc |= expect_u32("ota-unkeyed-verdict", unkeyed.flco_crc_correct, 0U);
        rc |=
            expect_u8("ota-unkeyed-no-evidence", (uint8_t)(unkeyed.content_seq + unkeyed.tdma + unkeyed.evidence), 0U);
    }

    static const uint8_t out_of_scope[] = {0x00U, 0x03U, 0x04U, 0x06U, 0x0BU};
    for (size_t i = 0; i < sizeof out_of_scope; i++) {
        const burst_outcome o = send_octets(out_of_scope[i], other, 1, 0U, 0U);
        rc |= expect_u8("ota-out-of-scope-type-calls", (uint8_t)o.hota_calls, 0U);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_hytera_ota_candidates();
    rc |= test_profile_contracts();
    rc |= test_handler_dispatch_paths();
    rc |= test_handler_additional_dispatch_paths();
    rc |= test_bptc_ras_and_usbd_services();
    rc |= test_confirmed_sequence_paths();
    rc |= test_trellis_position_preference();
    rc |= test_trellis_candidate_and_fallback_paths();
    rc |= test_console_dumps_use_real_newlines();
    rc |= test_dsp_structured_output_records_are_line_separated();
    rc |= test_usbd_direction();
    rc |= test_usbd_payload_needs_payload_option();
    if (rc == 0) {
        printf("DMR_DBURST_PROFILE: OK\n");
    }
    return rc;
}
