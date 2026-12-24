// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 Phase 1 response packets (TIA-102.BAAA-A 6.5), received whole: processMPDU() reads trellis-coded blocks with
 * their status symbols, and the real header and data decoders run behind it. Only the dibit reader and the event and
 * payload sinks are replaced.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/fec/trellis34.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/position.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

void dsd_neo_config_init(void);

enum {
    BLOCK_BYTES = 12,
    BLOCK_DIBITS = 98,
    MAX_BLOCKS = 3,
    PDU_BYTES = BLOCK_BYTES * MAX_BLOCKS,
    STREAM_DIBITS = MAX_BLOCKS * 101,
};

static uint8_t g_stream[STREAM_DIBITS];
static int g_stream_len;
static int g_stream_pos;

static int g_notices;
static uint64_t g_notice_source;
static uint64_t g_notice_target;
static dsd_event_category g_notice_category;
static char g_notice_text[256];
static int g_payload_calls;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    (void)state;
    const uint8_t dibit = g_stream_pos < g_stream_len ? g_stream[g_stream_pos] : 0U;
    g_stream_pos++;
    if (out_soft != NULL) {
        out_soft->reliability = 255;
        out_soft->llr[0] = (dibit & 2U) ? 220 : -220;
        out_soft->llr[1] = (dibit & 1U) ? 220 : -220;
    }
    return dibit;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_emit_data_notice_classified(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                      const dsd_call_observation* observation, dsd_event_category category,
                                      const char* notice) {
    (void)opts;
    (void)state;
    (void)slot;
    g_notices++;
    g_notice_source = observation->ota_source_id;
    g_notice_target = observation->ota_target_id;
    g_notice_category = category;
    DSD_SNPRINTF(g_notice_text, sizeof(g_notice_text), "%s", notice != NULL ? notice : "");
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    return dsd_event_emit_data_notice_classified(opts, state, slot, observation, DSD_EVENT_CATEGORY_DATA, notice);
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
watchdog_event_history(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
watchdog_event_current(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
utf8_to_text_labelled(dsd_state* state, uint8_t wr, uint16_t len, const uint8_t* input, const char* label) {
    (void)state;
    (void)wr;
    (void)len;
    (void)input;
    (void)label;
    g_payload_calls++;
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
    g_payload_calls++;
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_payload_framed(const uint8_t* input, int len_bytes) {
    (void)input;
    (void)len_bytes;
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
decode_ip_pdu(dsd_opts* opts, dsd_state* state, uint16_t len, uint8_t* input) {
    (void)opts;
    (void)state;
    (void)len;
    (void)input;
    g_payload_calls++;
    return 0;
}

/* No packet here is a trunking control one. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_decode_pdu_trunking(dsd_opts* opts, dsd_state* state, const uint8_t* mpdu_byte, size_t mpdu_len) {
    (void)opts;
    (void)state;
    (void)mpdu_byte;
    (void)mpdu_len;
    g_payload_calls++;
    return 0;
}

static int
expect_int(const char* tag, const char* what, long got, long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: %s: got %ld want %ld\n", tag, what, got, want);
        return 1;
    }
    return 0;
}

static int
expect_text(const char* tag, const char* hay, const char* needle, int present) {
    if ((strstr(hay, needle) != NULL) != (present != 0)) {
        DSD_FPRINTF(stderr, "%s: '%s' %s in '%s'\n", tag, needle, present ? "missing" : "unexpected", hay);
        return 1;
    }
    return 0;
}

/* The header CRC (BAAA-A 6.2: x16 + x12 + x5 + 1, inverted) over octets 0-9, into octets 10 and 11. */
static void
seal_header(uint8_t* header) {
    uint32_t crc = 0U;
    for (int i = 0; i < 80; i++) {
        const uint32_t bit = (uint32_t)(header[i / 8] >> (7 - (i % 8))) & 1U;
        const uint32_t top = (crc >> 15) & 1U;
        crc = (crc << 1) & 0xFFFFU;
        if (top != bit) {
            crc ^= 0x1021U;
        }
    }
    crc ^= 0xFFFFU;
    header[10] = (uint8_t)(crc >> 8);
    header[11] = (uint8_t)crc;
}

/* The packet CRC (BAAA-A 6.3.3) over the data blocks less their last four octets, into those octets. */
static void
seal_blocks(uint8_t* blocks, int count) {
    const int len = (count * BLOCK_BYTES) - 4;
    uint32_t crc = 0U;
    for (int i = 0; i < len * 8; i++) {
        const uint32_t bit = (uint32_t)(blocks[i / 8] >> (7 - (i % 8))) & 1U;
        const uint32_t top = crc >> 31;
        crc <<= 1;
        if (top != bit) {
            crc ^= 0x04C11DB7U;
        }
    }
    crc ^= 0xFFFFFFFFU;
    for (int i = 0; i < 4; i++) {
        blocks[len + i] = (uint8_t)(crc >> (24 - (8 * i)));
    }
}

/* Rate-1/2 trellis code and interleave one block (BAAA-A 7): the next state is each data dibit, from state 0 and closed
   by a zero dibit. */
static void
encode_block(const uint8_t bytes[], uint8_t out[]) {
    static const uint8_t transition[16] = {2, 12, 1, 15, 14, 0, 13, 3, 9, 7, 10, 4, 5, 11, 6, 8};
    uint8_t coded[BLOCK_DIBITS];
    unsigned int from = 0U;
    for (size_t i = 0; i < 49U; i++) {
        const unsigned int next = i < 48U ? ((unsigned int)bytes[i / 4U] >> (6U - (2U * (i % 4U)))) & 3U : 0U;
        const uint8_t pair = transition[(from << 2) | next];
        coded[2U * i] = (uint8_t)(pair >> 2);
        coded[(2U * i) + 1U] = (uint8_t)(pair & 3U);
        from = next;
    }
    for (int i = 0; i < BLOCK_DIBITS; i++) {
        out[i] = coded[dsd_trellis_interleave_98[i]];
    }
}

/* The packet's dibits after its NID: a status symbol after the first 14 dibits, then after every 35. */
static void
load_packet(const uint8_t* pdu, int blocks) {
    g_stream_len = 0;
    g_stream_pos = 0;
    for (int b = 0; b < blocks; b++) {
        uint8_t dibits[BLOCK_DIBITS];
        encode_block(pdu + ((size_t)b * BLOCK_BYTES), dibits);
        for (int i = 0; i < BLOCK_DIBITS; i++) {
            if (g_stream_len % 36 == 14) {
                g_stream[g_stream_len++] = 2U;
            }
            g_stream[g_stream_len++] = dibits[i];
        }
    }
}

typedef struct {
    int relaxed; /* -F */
    int payload; /* -Z */
} run_options;

/* Receives @p pdu, a header and @p data_blocks blocks: what it printed in @p out, its text in @p text. */
static int
receive_packet(const uint8_t* pdu, int data_blocks, run_options run, char* out, size_t out_size, char* text,
               size_t text_size) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(state);
        free(opts);
        return 1;
    }
    opts->aggressive_framesync = run.relaxed ? 0 : 1;
    opts->payload = run.payload;
    state->lastsynctype = DSD_SYNC_P25P1_POS;
    g_notices = 0;
    g_notice_source = 0U;
    g_notice_target = 0U;
    g_notice_category = DSD_EVENT_CATEGORY_UNKNOWN;
    g_notice_text[0] = '\0';
    g_payload_calls = 0;
    load_packet(pdu, data_blocks + 1);

    dsd_test_capture_stderr cap;
    int rc = dsd_test_capture_stderr_begin(&cap, "p25_p1_response_packet") != 0;
    if (!rc) {
        processMPDU(opts, state);
        rc |= dsd_test_capture_stderr_end(&cap) != 0;
        rc |= dsd_test_capture_stderr_read(&cap, out, out_size) != 0;
        rc |= expect_int("packet", "header CRC passed", (long)state->p25_p1_fec_ok, 1);
        DSD_SNPRINTF(text, text_size, "%s", state->dmr_lrrp_gps[0]);
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* One selective retry response (class %10, type %000, status @p nr) with X = 1 and @p blocks flag blocks. */
static void
build_retry_response(uint8_t* pdu, int outbound, int nr, int blocks, int bad_block) {
    DSD_MEMSET(pdu, 0, PDU_BYTES);
    pdu[0] = outbound ? 0x23U : 0x03U;
    pdu[1] = (uint8_t)(0x80 | nr);
    pdu[3] = 0x01;
    pdu[4] = 0x23;
    pdu[5] = 0x45;
    pdu[6] = (uint8_t)(0x80 | blocks);
    seal_header(pdu);
    /* Every block received but 2: unused flags are 1. */
    DSD_MEMSET(pdu + BLOCK_BYTES, 0xFF, (size_t)blocks * BLOCK_BYTES);
    pdu[BLOCK_BYTES] = 0xFB;
    seal_blocks(pdu + BLOCK_BYTES, blocks);
    if (bad_block) {
        pdu[BLOCK_BYTES + 1] ^= 0x10U;
    }
}

/* A response's blocks are selective retry flags (BAAA-A 6.5, Figure 6-6), and octet 1 of its header holds the class,
   type and status where a data packet has its SAP: N(R) 4 read as SAP 4 would decode the flags as packet data, N(R) 0
   as an IP datagram. The packet gives its header line and one notice, whatever its N(R), its blocks and their CRC; the
   blocks' CRC verdict and the -Z dump stay. */
static int
test_retry_blocks_are_not_user_data(void) {
    static char out[8192];
    char text[256];
    int rc = 0;
    for (int run = 0; run < 8 * 2 * 2 * 2 * 2; run++) {
        const int nr = run & 7;
        const int blocks = 1 + ((run >> 3) & 1);
        const int bad_block = (run >> 4) & 1;
        const run_options options = {(run >> 5) & 1, (run >> 6) & 1};
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "N(R)=%d blocks=%d bad=%d relaxed=%d payload=%d", nr, blocks, bad_block,
                     options.relaxed, options.payload);
        uint8_t pdu[PDU_BYTES];
        build_retry_response(pdu, 1, nr, blocks, bad_block);
        rc |= receive_packet(pdu, blocks, options, out, sizeof(out), text, sizeof(text));

        rc |= expect_int(tag, "notices", g_notices, 1);
        rc |= expect_int(tag, "notice category", (long)g_notice_category, (long)DSD_EVENT_CATEGORY_DATA);
        rc |= expect_int(tag, "notice target", (long)g_notice_target, 0x012345);
        rc |= expect_int(tag, "payload decoders", g_payload_calls, 0);
        rc |= expect_text(tag, g_notice_text, "Data Call Response:", 1);
        rc |= expect_text(tag, g_notice_text, "SACK", 1);
        rc |= expect_text(tag, text, "Data Call Response:", 1);
        rc |= expect_text(tag, out, " P25 Data - AN: 0; IO: 1; FMT: 03;", 1);
        rc |= expect_text(tag, out, "PDU Len", 0);
        rc |= expect_text(tag, out, "SNDCP", 0);
        rc |= expect_text(tag, out, "\"proto\":\"p25\"", 0);
        rc |= expect_text(tag, out, "(MPDU CRC32 ERR)", bad_block);
        rc |= expect_text(tag, out, "P25 MPDU Rate 12 Payload:", options.payload);
        rc |= expect_text(tag, out, bad_block ? "\n  FBEFFFFF" : "\n  FBFFFFFF", options.payload);
    }
    return rc;
}

/* Who a response names (BAAA-A 6.5). With X (octet 6 bit 7) = 1 it answers an ordinary packet and has one address, the
   sender's inbound and the destination's outbound. With X = 0 it answers an Enhanced Addressing packet (6.7): octets 3-5
   are the destination and 7-9 the responding source, whichever way it goes, and neither is a pad count, a sequence
   number or an offset. A special source address names no radio (issue #1041); the header line prints it as sent. */
static int
test_response_addresses(void) {
    static const struct {
        const char* tag;
        uint8_t header[10];
        uint32_t source;
        uint32_t target;
        const char* text;
        const char* line;
    } cases[] = {
        {"X=1 inbound",
         {0x03, 0x08, 0x00, 0x01, 0x23, 0x45, 0x80, 0x00, 0x00, 0x00},
         0x012345,
         0,
         " LLID: 74565; ",
         "\n F: 1; Blocks: 00; Pad: 0; NS: 0; FSNF: 0; Offset: 0; MFID: 00; SRC LLID: 74565;"},
        {"X=1 outbound",
         {0x23, 0x08, 0x00, 0x01, 0x23, 0x45, 0x80, 0x00, 0x00, 0x00},
         0,
         0x012345,
         " LLID: 74565; ",
         "\n F: 1; Blocks: 00; Pad: 0; NS: 0; FSNF: 0; Offset: 0; MFID: 00; DST LLID: 74565;"},
        {"X=0 inbound",
         {0x03, 0x08, 0x00, 0x01, 0x23, 0x45, 0x00, 0x06, 0x78, 0x9A},
         0x06789A,
         0x012345,
         " SRC: 424090; DST: 74565; ",
         "\n X: 0; Blocks: 00; MFID: 00; SRC LLID: 424090; DST LLID: 74565;"},
        {"X=0 outbound",
         {0x23, 0x08, 0x00, 0x01, 0x23, 0x45, 0x00, 0x06, 0x78, 0x9A},
         0x06789A,
         0x012345,
         " SRC: 424090; DST: 74565; ",
         "\n X: 0; Blocks: 00; MFID: 00; SRC LLID: 424090; DST LLID: 74565;"},
        {"X=0 special source",
         {0x03, 0x08, 0x00, 0x01, 0x23, 0x45, 0x00, 0xFF, 0xFF, 0xFD},
         0,
         0x012345,
         " DST: 74565; ",
         "\n X: 0; Blocks: 00; MFID: 00; SRC LLID: 16777213; DST LLID: 74565;"},
        {"X=0 no source",
         {0x03, 0x08, 0x00, 0x01, 0x23, 0x45, 0x00, 0x00, 0x00, 0x00},
         0,
         0x012345,
         " DST: 74565; ",
         "\n X: 0; Blocks: 00; MFID: 00; SRC LLID: 0; DST LLID: 74565;"},
        /* Type %111 status %101 is octet 1 of SAP 61 (trunking control), which a response has none of. */
        {"X=1 undefined type",
         {0x03, 0x7D, 0x00, 0x01, 0x23, 0x45, 0x80, 0x00, 0x00, 0x00},
         0x012345,
         0,
         " LLID: 74565; ",
         "MFID: 00; SRC LLID: 74565;"},
    };

    static char out[8192];
    char text[256];
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const run_options options = {0, 0};
        uint8_t pdu[PDU_BYTES] = {0};
        DSD_MEMCPY(pdu, cases[i].header, sizeof(cases[i].header));
        seal_header(pdu);
        rc |= receive_packet(pdu, 0, options, out, sizeof(out), text, sizeof(text));
        rc |= expect_int(cases[i].tag, "notices", g_notices, 1);
        rc |= expect_int(cases[i].tag, "source", (long)g_notice_source, (long)cases[i].source);
        rc |= expect_int(cases[i].tag, "target", (long)g_notice_target, (long)cases[i].target);
        rc |= expect_text(cases[i].tag, g_notice_text, "Data Call Response:", 1);
        rc |= expect_text(cases[i].tag, g_notice_text, cases[i].text, 1);
        rc |= expect_text(cases[i].tag, g_notice_text, "16777213", 0);
        rc |= expect_text(cases[i].tag, g_notice_text, "SRC: 0", 0);
        rc |= expect_int(cases[i].tag, "text is the notice's", strcmp(text, g_notice_text), 0);
        rc |= expect_text(cases[i].tag, out, cases[i].line, 1);
    }
    return rc;
}

/* An unconfirmed data packet (format 0x15) decodes its blocks as before: a registration (SAP 32) gives its JSON line
   and its one notice; with a failed packet CRC, only under -F. */
static int
test_unconfirmed_data_still_decodes(void) {
    static char out[8192];
    char text[256];
    int rc = 0;
    for (int run = 0; run < 4; run++) {
        const int bad_block = run & 1;
        const run_options options = {run >> 1, 0};
        const int decoded = !bad_block || options.relaxed;
        char tag[64];
        DSD_SNPRINTF(tag, sizeof tag, "format 0x15 bad=%d relaxed=%d", bad_block, options.relaxed);
        uint8_t pdu[PDU_BYTES] = {0x35, 0xE0, 0x00, 0x01, 0x23, 0x45, 0x81};
        seal_header(pdu);
        pdu[BLOCK_BYTES] = 0x42;
        seal_blocks(pdu + BLOCK_BYTES, 1);
        if (bad_block) {
            pdu[BLOCK_BYTES + 1] ^= 0x10U;
        }
        rc |= receive_packet(pdu, 1, options, out, sizeof(out), text, sizeof(text));
        rc |= expect_int(tag, "notices", g_notices, decoded);
        rc |= expect_text(tag, out, "\"sap\":32,", decoded);
        rc |= expect_text(tag, out, "RegAuth subtype:66", decoded);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= dsd_test_setenv("DSD_NEO_PDU_JSON", "1", 1) != 0;
    dsd_neo_config_init();
    rc |= test_retry_blocks_are_not_user_data();
    rc |= test_response_addresses();
    rc |= test_unconfirmed_data_still_decodes();
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
