// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/* DMR packet-data assembly: which bursts may join the packet a data header armed. Each case feeds headers through
 * dmr_dheader() and data blocks through the real burst handler (dmr_data_burst_handler(): BPTC rate-1/2 blocks and
 * uncoded rate-1 blocks; a rate-3/4 block goes straight to the assembler, as the handler routes it), advancing the
 * slot's symbol clock one TDMA frame for every burst. It then reads the notices the packet published and the slot's
 * arming. Every case runs a clean control first. Radio IDs are made up. */
#include <assert.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/rc4.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_test_encoder.h"
#include "dsd-neo/core/bit_packing.h"

/* One TDMA frame: a slot's next burst (TS 102 361-1 4.2). */
#define NEXT_BURST 288U

static const uint8_t k_no_reserved[3] = {0, 0, 0};

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} rig;

static rig
rig_new(int relaxed) {
    rig r;
    r.opts = calloc(1, sizeof(*r.opts));
    r.state = calloc(1, sizeof(*r.state));
    assert(r.opts && r.state);
    r.state->event_history_s = calloc(2, sizeof(Event_History_I));
    assert(r.state->event_history_s);
    for (int slot = 0; slot < 2; ++slot) {
        init_event_history(&r.state->event_history_s[slot], 0, 255);
    }
    r.state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    r.state->currentslot = 0;
    dsd_opts_set_relaxed_crc(r.opts, relaxed);
    return r;
}

static void
rig_free(rig* r) {
    dsd_state_ext_free_all(r->state);
    free(r->state->event_history_s);
    free(r->state);
    free(r->opts);
}

static void
unpack(const uint8_t* bytes, uint8_t* bits, size_t count) {
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8U] >> (7U - i % 8U)) & 1U);
    }
}

/* A data header whose CRC passed, one burst after the slot's last. */
static void
header(const rig* r, const uint8_t bytes[12]) {
    uint8_t copy[12];
    uint8_t bits[96];
    DSD_MEMCPY(copy, bytes, sizeof copy);
    unpack(copy, bits, sizeof copy);
    r->state->symbol_clock += NEXT_BURST;
    dmr_dheader(r->opts, r->state, copy, bits, 1U, 0U);
}

// The packet CRC32 over `count` octets, in the last four (TS 102 361-1 B.3.9 word order).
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
send_bptc(const rig* r, const uint8_t bits[96], uint8_t databurst) {
    uint8_t info[196];
    r->state->symbol_clock += NEXT_BURST;
    dmr_test_encode_bptc_196x96(bits, k_no_reserved, info);
    dmr_data_burst_handler(r->opts, r->state, info, databurst, NULL);
}

// One unconfirmed rate-1/2 block (data type 7) of twelve octets.
static void
send_r12_unconfirmed(const rig* r, const uint8_t data[12]) {
    uint8_t bits[96];
    unpack(data, bits, 12);
    send_bptc(r, bits, 0x07);
}

// One confirmed rate-1/2 block: DBSN and CRC9 (mask 0x0F0) ahead of ten data octets.
static void
send_r12_confirmed(const rig* r, uint8_t dbsn, const uint8_t data[10]) {
    uint8_t bytes[12] = {0};
    uint8_t bits[96];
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
    const uint16_t crc = (uint16_t)((ComputeCrc9Bit(conf, 87) ^ 0x0F0U) & 0x1FFU);
    for (unsigned i = 0; i < 9U; ++i) {
        bits[7U + i] = (uint8_t)((crc >> (8U - i)) & 1U);
    }
    send_bptc(r, bits, 0x07);
}

// One uncoded rate-1 block (data type 10), laid out as dmr_dburst_handle_full() reads it: info bits 0-95 and 100-195.
// Unconfirmed it carries 24 octets; confirmed, DBSN and CRC9 (mask 0x10F) ahead of 22 octets.
static void
send_r1(const rig* r, const uint8_t* data, int confirmed, uint8_t dbsn) {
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
        const uint16_t crc = (uint16_t)((ComputeCrc9Bit(conf, 183) ^ 0x10FU) & 0x1FFU);
        for (unsigned i = 0; i < 9U; ++i) {
            info[7U + i] = (uint8_t)((crc >> (8U - i)) & 1U);
        }
    }
    r->state->symbol_clock += NEXT_BURST;
    dmr_data_burst_handler(r->opts, r->state, info, 0x0A, NULL);
}

// One unconfirmed rate-3/4 block (data type 8) of eighteen octets, handed to the assembler as the burst handler routes
// a decoded one (dmr_dburst_dispatch_by_type()).
static void
send_r34(const rig* r, const uint8_t data[18]) {
    uint8_t copy[18];
    DSD_MEMCPY(copy, data, sizeof copy);
    r->state->symbol_clock += NEXT_BURST;
    dmr_block_assembler(r->opts, r->state, copy, 18, 0x08, 1);
}

/* Notices the slot published since `before`: how many, how many carry `needle`, and how many are marked failed. */
typedef struct {
    int rows;
    int matching;
    int failed;
} notice_count;

static notice_count
notices(const rig* r, uint8_t slot, uint64_t before, const char* needle) {
    notice_count out = {0, 0, 0};
    const Event_History_I* hist = &r->state->event_history_s[slot];
    const uint64_t pushed = hist->push_seq - before;
    for (uint64_t i = 1; i <= pushed && i < DSD_EVENT_HISTORY_LEN; ++i) {
        const Event_History* row = &hist->Event_History_Items[i];
        out.rows++;
        if (needle != NULL
            && (strstr(row->event_string, needle) != NULL || strstr(row->text_message, needle) != NULL)) {
            out.matching++;
        }
        if (dsd_crc_is_failed(row->crc_invalid)) {
            out.failed++;
        }
    }
    return out;
}

static void
dump_notices(const rig* r, uint8_t slot, uint64_t before) {
    const Event_History_I* hist = &r->state->event_history_s[slot];
    const uint64_t pushed = hist->push_seq - before;
    for (uint64_t i = 1; i <= pushed && i < DSD_EVENT_HISTORY_LEN; ++i) {
        const Event_History* row = &hist->Event_History_Items[i];
        DSD_FPRINTF(stderr, "\n    notice: crc_invalid=%u event=\"%s\" text=\"%s\"", (unsigned)row->crc_invalid,
                    row->event_string, row->text_message);
    }
}

static uint64_t
mark(const rig* r) {
    return r->state->event_history_s[0].push_seq;
}

/* The case's verdict: 0 when @p ok, else 1 with what the slot published. */
static int
verdict(const rig* r, uint64_t before, int ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "\n%s; slot armed %u", what, (unsigned)r->state->data_header_valid[0]);
        dump_notices(r, 0, before);
    }
    return ok ? 0 : 1;
}

// The UDT of DMR_EVENT_CRC: ISO8 text "HELLO" from 24 to 42 in one appended block, its CRC16 in the last two octets.
static const uint8_t k_udt_header[12] = {0x00, 0x04, 0, 0, 42, 0, 0, 24, 0, 0, 0, 0};

/* A UDT's appended blocks: @p count blocks of ISO8 text from @p text, the UDT CRC16 over all of them in the last two
   octets (TS 102 361-1 B.3.12). */
static void
udt_blocks(uint8_t* blocks, size_t count, const char* text) {
    uint8_t bits[96 * 4];
    assert(count >= 1U && count <= 4U);
    DSD_MEMSET(blocks, 0, count * 12U);
    DSD_MEMCPY(blocks, text, strlen(text) < count * 12U - 2U ? strlen(text) : count * 12U - 2U);
    unpack(blocks, bits, count * 12U);
    const uint16_t crc = dsd_crc_ccitt16_bits(bits, count * 96U - 16U);
    blocks[count * 12U - 2U] = (uint8_t)(crc >> 8);
    blocks[count * 12U - 1U] = (uint8_t)crc;
}

static void
udt_hello_block(uint8_t block[12]) {
    udt_blocks(block, 1, "HELLO");
}

/* E4, strict CRC. TS 102 361-1 8.2.2.5: a UDT's data blocks are rate-1/2 coded, so a rate-1 burst is never one of
 * them. Here an unconfirmed rate-1 block of another packet (its own header missed, its CRC32 good) arrives between a
 * checked one-block UDT header and the UDT's block. The rate-1 block ends the UDT before it reaches the type-1
 * assembler: neither it nor the UDT's own block, which then joins nothing, is published, and the slot is disarmed.
 * (Before, it was published clean under the UDT's checked addresses as "DATA TGT: 42; SRC: 24; Unknown PDU Format;".) */
static int
test_udt_rate1_block_strict(void) {
    rig r = rig_new(0);
    uint64_t before = mark(&r);
    uint8_t foreign[24];
    for (size_t i = 0; i < sizeof foreign; ++i) {
        foreign[i] = (uint8_t)(0xA0U + i);
    }
    crc32(foreign, sizeof foreign);
    uint8_t block[12];
    udt_hello_block(block);

    // Control: the same UDT without the foreign block decodes.
    header(&r, k_udt_header);
    send_r12_unconfirmed(&r, block);
    assert(notices(&r, 0, before, "HELLO").matching == 1);
    before = mark(&r);

    header(&r, k_udt_header);
    send_r1(&r, foreign, 0, 0);
    const int disarmed = r.state->data_header_valid[0] == 0U;
    send_r12_unconfirmed(&r, block);

    const notice_count all = notices(&r, 0, before, NULL);
    const int ok = disarmed && all.rows == 0 && r.state->data_header_valid[0] == 0U;
    const int rc = verdict(&r, before, ok, "E4 strict: expected the rate-1 block to end the UDT and nothing published");
    rig_free(&r);
    return rc;
}

/* E4, relaxed CRC (-F). A two-block UDT header, then a rate-1 block whose first twelve octets read as a UDT header from
 * 777 to 888 (another transmission's bytes), then a UDT block. The rate-1 block ends the UDT before it can overwrite the
 * stored UDT header: nothing is published, so no notice names 777 or 888. (Before, the UDT block completed the count
 * and the decoder reread the header from the overwritten buffer: "UDT SRC: 777; TGT: 888; ISO8 Text;".) */
static int
test_udt_header_overwritten_relaxed(void) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    uint8_t udt2[12];
    DSD_MEMCPY(udt2, k_udt_header, sizeof udt2);
    udt2[8] = 0x01; // two appended blocks (UAB 1, TS 102 361-4 Table 6.31)
    uint8_t foreign[24] = {0x00, 0x04, 0x00, 0x03, 0x78, 0x00, 0x03, 0x09, 0x01, 0x00, 0, 0,
                           'W',  'R',  'O',  'N',  'G',  0,    0,    0,    0,    0,    0, 0};
    uint8_t blocks[24];
    udt_blocks(blocks, 2, "HELLO WORLD!ABCDEFGHIJ");

    // Control: the two-block UDT decodes clean, its text running across both blocks.
    header(&r, udt2);
    send_r12_unconfirmed(&r, blocks);
    send_r12_unconfirmed(&r, blocks + 12);
    {
        const notice_count clean = notices(&r, 0, before, "WORLD!ABCD");
        assert(clean.matching == 1 && clean.failed == 0 && clean.rows == 1);
    }
    before = mark(&r);

    header(&r, udt2);
    send_r1(&r, foreign, 0, 0);
    send_r12_unconfirmed(&r, blocks + 12);

    const notice_count all = notices(&r, 0, before, NULL);
    const int ok = all.rows == 0 && r.state->data_header_valid[0] == 0U;
    const int rc =
        verdict(&r, before, ok, "E4 relaxed: expected the rate-1 block to end the UDT and nothing published");
    rig_free(&r);
    return rc;
}

/* A rate-3/4 block (data type 8) is no UDT block either (TS 102 361-1 8.2.2.5): it ends the UDT, under strict and
   relaxed CRC alike. */
static int
test_udt_rate34_block(int relaxed) {
    rig r = rig_new(relaxed);
    uint64_t before = mark(&r);
    uint8_t foreign[18];
    for (size_t i = 0; i < sizeof foreign; ++i) {
        foreign[i] = (uint8_t)(0x30U + i);
    }
    uint8_t block[12];
    udt_hello_block(block);

    header(&r, k_udt_header);
    send_r34(&r, foreign);
    const int disarmed = r.state->data_header_valid[0] == 0U;
    send_r12_unconfirmed(&r, block);

    const notice_count all = notices(&r, 0, before, NULL);
    const int ok = disarmed && all.rows == 0;
    const int rc = verdict(&r, before, ok, "UDT + rate-3/4 block: expected the UDT ended and nothing published");
    rig_free(&r);
    return rc;
}

/* DPF 1, SAP 4, to 42 from 24, BF 1, class 2 type 0 (SACK), and its one C_RDATA block asking for block 1 again. */
static const uint8_t k_sack[12] = {0x01, 0x40, 0, 0, 42, 0, 0, 24, 0x01, 0x80, 0, 0};

static void
rdata_retry_block1(uint8_t rdata[12]) {
    static const uint8_t flags[8] = {0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    DSD_MEMSET(rdata, 0, 12);
    DSD_MEMCPY(rdata, flags, sizeof flags);
    crc32(rdata, 12);
}

/* TS 102 361-3 5.4.1.3: a confirmed response's C_RDATA is rate 1/2 coded data. A rate-1 or rate-3/4 block after a
   SACK header is another transmission's: it ends the response, so only the response header's own notice is
   published. */
static int
test_rdata_wrong_rate(int rate1, int relaxed) {
    rig r = rig_new(relaxed);
    uint64_t before = mark(&r);
    uint8_t rdata[12];
    rdata_retry_block1(rdata);

    // Control: the C_RDATA block at rate 1/2 is read as the response.
    header(&r, k_sack);
    send_r12_unconfirmed(&r, rdata);
    assert(notices(&r, 0, before, "Response Packet Data; TGT: 42; SRC: 24; Retry DBSN: 1;").matching == 1);
    before = mark(&r);

    uint8_t other[24] = {0};
    DSD_MEMCPY(other, rdata, sizeof rdata);
    header(&r, k_sack);
    if (rate1) {
        crc32(other, sizeof other);
        send_r1(&r, other, 0, 0);
    } else {
        send_r34(&r, other);
    }

    const notice_count all = notices(&r, 0, before, NULL);
    const notice_count resp_header = notices(&r, 0, before, "DATA RESP SAP: 04");
    const int ok = all.rows == 1 && resp_header.matching == 1 && r.state->data_header_valid[0] == 0U;
    const int rc = verdict(&r, before, ok,
                           rate1 ? "SACK + rate-1 block: expected the header's notice only"
                                 : "SACK + rate-3/4 block: expected the header's notice only");
    rig_free(&r);
    return rc;
}

// A confirmed (DPF 3) header, SAP 5, to 42 from 24, F 1, BF 2, a single fragment (FSN 8, TS 102 361-1 table 9.38).
static const uint8_t k_confirmed_bf2[12] = {0x03, 0x50, 0, 0, 42, 0, 0, 24, 0x82, 0x08, 0, 0};

/* TS 102 361-3 5.4.1: "During the data transmission the FEC coding rate and therefore the Data Type of all data blocks
 * shall be the same." A confirmed packet's first block is rate 1/2 (data type 7); the next, DBSN 1 with a good CRC9,
 * is rate 1 (data type 10), so it belongs to another transmission. It ends the packet: nothing is published, under -F
 * as under strict CRC. (Before, 10 + 22 octets joined one packet and -F published "Unknown PDU Format" marked failed.)
 */
static int
test_confirmed_mixed_rates(int relaxed) {
    rig r = rig_new(relaxed);
    uint64_t before = mark(&r);
    uint8_t pdu[20];
    for (size_t i = 0; i < sizeof pdu; ++i) {
        pdu[i] = (uint8_t)(0x11U * (i + 1U));
    }
    crc32(pdu, sizeof pdu);
    uint8_t rate1[22];
    for (size_t i = 0; i < sizeof rate1; ++i) {
        rate1[i] = (uint8_t)(0x40U + i);
    }

    // Control: both blocks at rate 1/2 complete the packet clean.
    header(&r, k_confirmed_bf2);
    send_r12_confirmed(&r, 0, pdu);
    send_r12_confirmed(&r, 1, pdu + 10);
    {
        const notice_count clean = notices(&r, 0, before, "Unknown PDU");
        assert(clean.matching == 1 && clean.failed == 0);
    }
    before = mark(&r);

    header(&r, k_confirmed_bf2);
    send_r12_confirmed(&r, 0, pdu);
    send_r1(&r, rate1, 1, 1);

    const notice_count all = notices(&r, 0, before, NULL);
    const int ok = all.rows == 0 && r.state->data_header_valid[0] == 0U && r.state->data_block_type[0] == 0U;
    const int rc =
        verdict(&r, before, ok, "confirmed rate 1/2 then rate 1: expected the packet ended, nothing published");
    rig_free(&r);
    return rc;
}

/* Only a data block's data type (0x07, 0x08, 0x0A) is one: a block handed over under any other code joins no packet
   and sets no data type, so a later block of another rate cannot become the packet's first. (Before, a code 0 block
   was appended without setting the type, and a rate-1 block then completed the packet as its "first".) */
static int
test_non_data_burst_code(void) {
    rig r = rig_new(1);
    const uint64_t before = mark(&r);
    // DPF 2, SAP 0, to 42 from 24, F 1, BF 2.
    static const uint8_t hdr[12] = {0x02, 0x00, 0, 0, 42, 0, 0, 24, 0x82, 0, 0, 0};
    uint8_t pdu[36];
    for (size_t i = 0; i < sizeof pdu; ++i) {
        pdu[i] = (uint8_t)(0x20U + i);
    }
    crc32(pdu, sizeof pdu);
    header(&r, hdr);
    r.state->symbol_clock += NEXT_BURST;
    dmr_block_assembler(r.opts, r.state, pdu, 12, 0x00, 1);
    const int dropped = r.state->data_header_valid[0] == 0U && r.state->data_block_type[0] == 0U;
    send_r1(&r, pdu + 12, 0, 0);
    const int ok = dropped && notices(&r, 0, before, NULL).rows == 0;
    const int rc = verdict(&r, before, ok, "block of code 0: expected it to end the packet and set no data type");
    rig_free(&r);
    return rc;
}

static int
case_udt_rate34_strict(void) {
    return test_udt_rate34_block(0);
}

static int
case_udt_rate34_relaxed(void) {
    return test_udt_rate34_block(1);
}

static int
case_rdata_rate1_strict(void) {
    return test_rdata_wrong_rate(1, 0);
}

static int
case_rdata_rate1_relaxed(void) {
    return test_rdata_wrong_rate(1, 1);
}

static int
case_rdata_rate34_strict(void) {
    return test_rdata_wrong_rate(0, 0);
}

static int
case_rdata_rate34_relaxed(void) {
    return test_rdata_wrong_rate(0, 1);
}

static int
case_mixed_rates_strict(void) {
    return test_confirmed_mixed_rates(0);
}

static int
case_mixed_rates_relaxed(void) {
    return test_confirmed_mixed_rates(1);
}

/* ---- D2: proprietary headers (DPF 15, P_HEAD) ---- */

// A Motorola MNIS header (DPF 15, SAP 1, MFID 0x10, opcode 0x02), XCMP service, IP ID 0x5501.
static const uint8_t k_ext_mnis[12] = {0x1F, 0x10, 0x02, 0x01, 0x88, 0x55, 0x01, 0, 0, 0, 0, 0};
// A Motorola encryption header (DPF 15, SAP 3, MFID 0x10, ALG 1 RC4, ENC 1, key 0x2A, MI 11223344).
static const uint8_t k_ext_enc[12] = {0x3F, 0x10, 0x11, 0x2A, 0, 0, 0x11, 0x22, 0x33, 0x44, 0, 0};
// Another manufacturer's (MFID 0x58) proprietary header, SAP 0.
static const uint8_t k_ext_other[12] = {0x0F, 0x58, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0, 0};

/* E5, strict CRC. TS 102 361-1 8.2.2.3: the blocks after a response header (DPF 1) are C_RDATA selective-retry flags;
 * a response has a proprietary second header only when its SAP announces one (SAP 9, TS 102 361-3 5.4.1). A checked
 * DPF 15 header after a SAP 4 SACK (BF 1) is therefore refused and ends the response: only the response header's own
 * notice stays, and the flags block joins nothing. (Before, the DPF 15 header replaced data_header_format 1 with 15 and
 * the flags went to the SAP decoders: "DATA TGT: 42; SRC: 24; Unknown PDU Format;".) */
static int
test_dpf15_after_sack_without_announcement(void) {
    rig r = rig_new(0);
    uint64_t before = mark(&r);
    uint8_t rdata[12];
    rdata_retry_block1(rdata);

    // Control: without the DPF 15 header the flags are read as a response.
    header(&r, k_sack);
    send_r12_unconfirmed(&r, rdata);
    assert(notices(&r, 0, before, "Response Packet Data; TGT: 42; SRC: 24; Retry DBSN: 1;").matching == 1);
    before = mark(&r);

    header(&r, k_sack);
    header(&r, k_ext_other);
    const int disarmed = r.state->data_header_valid[0] == 0U;
    send_r12_unconfirmed(&r, rdata);

    const notice_count all = notices(&r, 0, before, NULL);
    const notice_count resp_header = notices(&r, 0, before, "DATA RESP SAP: 04 [IP Based]; TGT: 42; SRC: 24; SACK");
    const int ok = disarmed && all.rows == 1 && resp_header.matching == 1;
    const int rc = verdict(&r, before, ok, "E5 response: expected the response header's notice only");
    rig_free(&r);
    return rc;
}

/* E5, relaxed CRC. A DPF 15 header that arrives after a packet's first data block is no second header (TS 102 361-1
 * 8.2.1.4): it ends the packet, so the block after it joins nothing and nothing is published. The packet is two clean
 * rate-1/2 blocks whose CRC32 passes. (Before, the DPF 15 header wiped block 1 and the counter, block 2 alone
 * "completed" the packet, and -F published "Unknown PDU Format" marked failed.) The DPF 2 header's SAP 0 announces no
 * proprietary header either; the raw short data case below has only the block before it against it. */
static int
test_dpf15_mid_packet_relaxed(void) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    // DPF 2, SAP 0, to 42 from 24, F 1, BF 2.
    static const uint8_t hdr[12] = {0x02, 0x00, 0, 0, 42, 0, 0, 24, 0x82, 0, 0, 0};
    uint8_t pdu[24];
    for (size_t i = 0; i < sizeof pdu; ++i) {
        pdu[i] = (uint8_t)(0x10U + i);
    }
    crc32(pdu, sizeof pdu);

    // Control: without the stray header the packet is published clean.
    header(&r, hdr);
    send_r12_unconfirmed(&r, pdu);
    send_r12_unconfirmed(&r, pdu + 12);
    {
        const notice_count clean = notices(&r, 0, before, "Unknown PDU");
        assert(clean.matching == 1 && clean.failed == 0);
    }
    before = mark(&r);

    header(&r, hdr);
    send_r12_unconfirmed(&r, pdu);
    header(&r, k_ext_other);
    const int disarmed = r.state->data_header_valid[0] == 0U;
    send_r12_unconfirmed(&r, pdu + 12);

    const notice_count all = notices(&r, 0, before, NULL);
    const int ok = disarmed && all.rows == 0;
    const int rc = verdict(&r, before, ok, "E5 mid-packet: expected the packet ended and nothing published");
    rig_free(&r);
    return rc;
}

/* Raw short data (DPF 14, R_HEAD) may take a proprietary header (TS 102 361-3 table 6.4), but only before its blocks:
   one after its first block ends the packet, though the header's three appended blocks would leave it room. */
static int
test_dpf15_after_short_data_block(void) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    // DPF 14, SAP 10, three appended blocks, to 42 from 24, SP 0, DP 0, no bit padding.
    static const uint8_t hdr[12] = {0x0E, 0xA3, 0, 0, 42, 0, 0, 24, 0, 0, 0, 0};
    uint8_t pdu[36];
    for (size_t i = 0; i < sizeof pdu; ++i) {
        pdu[i] = (uint8_t)(0x41U + (i % 26U));
    }
    crc32(pdu, sizeof pdu);

    header(&r, hdr);
    for (size_t b = 0; b < 3U; ++b) {
        send_r12_unconfirmed(&r, pdu + b * 12U);
    }
    {
        const notice_count clean = notices(&r, 0, before, "Short Data SRC: 24; TGT: 42;");
        assert(clean.matching == 1 && clean.failed == 0);
    }
    before = mark(&r);

    header(&r, hdr);
    send_r12_unconfirmed(&r, pdu);
    header(&r, k_ext_other);
    const int disarmed = r.state->data_header_valid[0] == 0U;
    send_r12_unconfirmed(&r, pdu + 12);
    send_r12_unconfirmed(&r, pdu + 24);

    const notice_count all = notices(&r, 0, before, NULL);
    const int ok = disarmed && all.rows == 0;
    const int rc = verdict(&r, before, ok, "R_HEAD, block, P_HEAD: expected the packet ended and nothing published");
    rig_free(&r);
    return rc;
}

// The untouched MNIS LRRP packet of DMR_EVENT_CRC (lwvmobile/dsd-fme#283, wire CRC 0FE81D14): DPF 2, SAP 9, BF 4.
static const uint8_t k_captured_hdr[12] = {0x02, 0x99, 0, 0, 0x64, 0, 0x04, 0x42, 0x84, 0, 0xF4, 0xF0};
static const uint8_t k_captured_ext[12] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32, 0x0D, 0x18, 0x23, 0x8F, 0x80};
static const uint8_t k_captured_blocks[36] = {0x41, 0x34, 0x1F, 0x9A, 0x36, 0x71, 0xCF, 0x51, 0x49, 0x22, 0x23, 0x00,
                                              0x0F, 0xA0, 0x02, 0x0E, 0x21, 0x26, 0x6C, 0x00, 0x25, 0x56, 0x00, 0x00,
                                              0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0xE8, 0x1D, 0x14};

static void
send_captured_blocks(const rig* r, int corrupt) {
    uint8_t blocks[36];
    DSD_MEMCPY(blocks, k_captured_blocks, sizeof blocks);
    blocks[5] ^= (uint8_t)(corrupt ? 1U : 0U);
    for (size_t i = 0; i < sizeof blocks; i += 12U) {
        send_r12_unconfirmed(r, blocks + i);
    }
}

/* The admitted MNIS header (not the first header's format, which stays DPF 2) selects Motorola's compressed CRC span:
   the captured packet passes strict CRC and is decoded as MNIS; with one bit corrupted it fails and gives nothing. */
static int
test_captured_mnis_span(void) {
    rig r = rig_new(0);
    uint64_t before = mark(&r);
    header(&r, k_captured_hdr);
    header(&r, k_captured_ext);
    const int kept_format = r.state->data_header_format[0] == 2U && r.state->data_p_head[0] == 1U;
    send_captured_blocks(&r, 0);
    const notice_count clean = notices(&r, 0, before, "IP ID: F732;");
    int ok = kept_format && clean.matching == 1 && clean.failed == 0;
    int rc = verdict(&r, before, ok, "captured MNIS: expected one clean MNIS notice under strict CRC");
    before = mark(&r);

    header(&r, k_captured_hdr);
    header(&r, k_captured_ext);
    send_captured_blocks(&r, 1);
    ok = notices(&r, 0, before, NULL).rows == 0;
    rc |= verdict(&r, before, ok, "captured MNIS, one bit corrupted: expected nothing under strict CRC");
    rig_free(&r);
    return rc;
}

/* E5, MNIS then encryption. The two Motorola orders the decoder knows are an encryption header followed by the MNIS
 * header and an encryption header alone; the reverse (MNIS header, then encryption header) has no known sender. It is
 * refused: the packet ends at the encryption header, and its blocks reach no decoder (not the MNIS one, not the
 * encrypted or compressed-UDP path the later header's SAP 3 would select). (Before, the encryption header cleared the
 * stored MNIS octets and set SAP 3.) */
static int
test_mnis_then_encryption_refused(void) {
    rig r = rig_new(0);
    uint64_t before = mark(&r);
    header(&r, k_captured_hdr);
    header(&r, k_captured_ext);
    header(&r, k_ext_enc);
    const int disarmed = r.state->data_header_valid[0] == 0U && r.state->data_p_head[0] == 0U;
    send_captured_blocks(&r, 0);
    const int ok = disarmed && notices(&r, 0, before, NULL).rows == 0;
    const int rc = verdict(&r, before, ok, "MNIS then encryption header: expected the packet refused");
    rig_free(&r);
    return rc;
}

/* A packet admits one proprietary header (two only for encryption then MNIS): a second of the same kind ends it. */
static int
test_repeated_extension_refused(const uint8_t ext[12]) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    header(&r, k_captured_hdr);
    header(&r, ext);
    const int admitted = r.state->data_header_valid[0] == 1U && r.state->data_ext_count[0] == 1U;
    header(&r, ext);
    const int disarmed = r.state->data_header_valid[0] == 0U;
    send_captured_blocks(&r, 0);
    const int ok = admitted && disarmed && notices(&r, 0, before, NULL).rows == 0;
    const int rc = verdict(&r, before, ok, "repeated proprietary header: expected the second refused");
    rig_free(&r);
    return rc;
}

/* An announced proprietary header comes before any block (TS 102 361-1 8.2.1.4): a block first ends the packet, even
   one whose own CRC would pass at exactly the next burst. */
static int
test_announced_extension_missing(void) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    // DPF 2, SAP 9, BF 1: the proprietary header and nothing else would be the whole packet.
    static const uint8_t hdr[12] = {0x02, 0x90, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    uint8_t block[12] = {0x01, 0x02, 0x03};
    crc32(block, sizeof block);
    header(&r, hdr);
    send_r12_unconfirmed(&r, block);
    const int ok = r.state->data_header_valid[0] == 0U && notices(&r, 0, before, NULL).rows == 0;
    const int rc = verdict(&r, before, ok, "SAP 9 header, block first: expected the packet ended");
    rig_free(&r);
    return rc;
}

/* B5: a proprietary header takes one Blocks to Follow entry, and when it takes the last no block may complete the
   packet. Here Motorola's encryption header after a SAP 3 header with BF 1, then a clean block. (Before, the non-MNIS
   handler left BF at one and the block completed the packet, published under -F.) */
static int
test_extension_exhausts_blocks(void) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    // DPF 2, SAP 3, BF 1.
    static const uint8_t hdr[12] = {0x02, 0x30, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    // Motorola encryption header, not encrypted (ENC 0).
    static const uint8_t ext[12] = {0x3F, 0x10, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t block[12] = {0};
    crc32(block, sizeof block);
    header(&r, hdr);
    header(&r, ext);
    const int disarmed = r.state->data_header_valid[0] == 0U;
    send_r12_unconfirmed(&r, block);
    const int ok = disarmed && notices(&r, 0, before, NULL).rows == 0;
    const int rc = verdict(&r, before, ok, "SAP 3 BF 1 + encryption header: expected nothing to follow");
    rig_free(&r);
    return rc;
}

/* A SACK with SAP 9 announces a proprietary header (TS 102 361-3 5.4.1, table 6.4: C_RHEAD, P_HEAD, C_RDATA), so with
 * BF 2 one C_RDATA follows it. The P_HEAD is counted, not stored: its octets are no retry flags and its encryption
 * fields encrypt nothing of the response. Both Motorola shapes (MNIS, encryption) leave the response path intact.
 * (Before, the MNIS shape turned the flags into an MNIS packet and the encryption shape into an encrypted notice.) */
static int
test_sack_with_announced_extension(const uint8_t ext[12]) {
    rig r = rig_new(0);
    uint64_t before = mark(&r);
    static const uint8_t sack9[12] = {0x01, 0x90, 0, 0, 42, 0, 0, 24, 0x02, 0x80, 0, 0};
    uint8_t rdata[12];
    rdata_retry_block1(rdata);
    header(&r, sack9);
    header(&r, ext);
    send_r12_unconfirmed(&r, rdata);
    const notice_count all = notices(&r, 0, before, NULL);
    const notice_count resp = notices(&r, 0, before, "Response Packet Data; TGT: 42; SRC: 24; Retry DBSN: 1;");
    const int ok = all.rows == 2 && resp.matching == 1 && resp.failed == 0 && r.state->dmr_so == 0U
                   && r.state->payload_algid == 0 && r.state->data_header_valid[0] == 0U;
    const int rc = verdict(&r, before, ok, "SAP 9 SACK + P_HEAD + C_RDATA: expected the retry flags as a response");
    rig_free(&r);
    return rc;
}

/* An ACK or NACK carries no C_RDATA (TS 102 361-3 5.4.1). With SAP 9 and BF 1 it announced one proprietary header: the
   response stays armed for that header alone, counts it as its own without applying its fields (an encryption header's
   ALG, key ID and MI leave the slot's crypto alone), and finishes there, so a stray block after it is no C_RDATA.
   (Before, the response disarmed at once and the announced header took the standalone path, overwriting the slot's
   data crypto; earlier still, an ACK with BF 1 read the block as flags.) */
static int
test_ack_nack_announced_extension(int nack) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    // DPF 1, SAP 9, BF 1; class 0 type 1 (ACK) or class 1 type 1 (NACK, packet CRC error).
    const uint8_t resp[12] = {0x01, 0x90, 0, 0, 42, 0, 0, 24, 0x01, nack ? 0x48 : 0x08, 0, 0};
    uint8_t rdata[12];
    rdata_retry_block1(rdata);
    header(&r, resp);
    const int pending = r.state->data_header_valid[0] == 1U && r.state->data_ext_pending[0] == 1U;
    header(&r, k_ext_enc);
    const int crypto_untouched = r.state->dmr_so == 0U && r.state->payload_algid == 0 && r.state->payload_keyid == 0
                                 && r.state->payload_mi == 0ULL;
    const int finished = r.state->data_header_valid[0] == 0U;
    send_r12_unconfirmed(&r, rdata);
    const notice_count all = notices(&r, 0, before, NULL);
    const int ok = pending && crypto_untouched && finished && all.rows == 1
                   && notices(&r, 0, before, nack ? "NACK - Packet CRC ERR" : "ACK - Success").matching == 1;
    const int rc = verdict(&r, before, ok,
                           nack ? "NACK with an announced P_HEAD: expected the header counted, its fields not applied"
                                : "ACK with an announced P_HEAD: expected the header counted, its fields not applied");
    rig_free(&r);
    return rc;
}

/* Class 1 type 7 is no response TS 102 361-1 table 8.3 defines (NACK types run 0-6): with SAP 9 and BF 1 it arms
   nothing and announces nothing, so the encryption-shaped P_HEAD after it joins no packet and takes the standalone path,
   its fields going to the slot's data crypto as heard. */
static int
test_undefined_nack_type_arms_nothing(void) {
    rig r = rig_new(1);
    const uint64_t before = mark(&r);
    // DPF 1, SAP 9, BF 1, class 1 type 7.
    static const uint8_t resp[12] = {0x01, 0x90, 0, 0, 42, 0, 0, 24, 0x01, 0x78, 0, 0};
    header(&r, resp);
    const int unarmed = r.state->data_header_valid[0] == 0U && r.state->data_ext_pending[0] == 0U;
    header(&r, k_ext_enc);
    const int standalone = r.state->dmr_so == 0x100U && r.state->payload_algid == 1 && r.state->payload_keyid == 0x2A
                           && r.state->payload_mi == 0x11223344ULL;
    const int ok = unarmed && standalone && notices(&r, 0, before, NULL).rows == 1
                   && notices(&r, 0, before, "UNKNOWN - Class 1 Type 7").matching == 1;
    const int rc = verdict(&r, before, ok, "class 1 type 7 + P_HEAD: expected nothing armed and the header standalone");
    rig_free(&r);
    return rc;
}

static int
case_ack_announced_extension(void) {
    return test_ack_nack_announced_extension(0);
}

static int
case_nack_announced_extension(void) {
    return test_ack_nack_announced_extension(1);
}

/* Two C_RDATA PDUs (TS 102 361-1 table 9.14), each checked by its own CRC32: 64 flags each, 127 in all. The retry is
 * in the second (DBSN 70). Each CRC corrupted in turn: strict CRC publishes no response, -F publishes it marked. With
 * @p with_ext the SACK announced (SAP 9) and carries a proprietary header first. (Before, one CRC32 was checked over
 * both PDUs, so a clean pair failed, and the first PDU's CRC was read as flags 64-95.) */
static int
test_sack_two_rdata_pdus(int with_ext) {
    rig r = rig_new(0);
    const uint8_t sack[12] = {0x01, with_ext ? 0x90 : 0x40, 0, 0, 42, 0, 0, 24, with_ext ? 0x03 : 0x02, 0x80, 0, 0};
    uint8_t rdata[24];
    DSD_MEMSET(rdata, 0xFF, sizeof rdata);
    rdata[12] = 0xBF; // flag 64 + 6 cleared: DBSN 70
    crc32(rdata, 12);
    crc32(rdata + 12, 12);
    int rc = 0;

    for (int corrupt = -1; corrupt < 2; ++corrupt) {
        for (int relaxed = 0; relaxed < 2; ++relaxed) {
            uint8_t sent[24];
            DSD_MEMCPY(sent, rdata, sizeof sent);
            if (corrupt >= 0) {
                sent[corrupt * 12 + 11] ^= 1U;
            }
            dsd_opts_set_relaxed_crc(r.opts, relaxed);
            const uint64_t before = mark(&r);
            header(&r, sack);
            if (with_ext) {
                header(&r, k_ext_mnis);
            }
            send_r12_unconfirmed(&r, sent);
            send_r12_unconfirmed(&r, sent + 12);
            const notice_count resp = notices(&r, 0, before, "Response Packet Data; TGT: 42; SRC: 24; Retry DBSN: 70;");
            const notice_count any_resp = notices(&r, 0, before, "Response Packet Data");
            int ok;
            if (corrupt < 0) {
                ok = resp.matching == 1 && resp.failed == 0;
            } else if (!relaxed) {
                ok = any_resp.matching == 0;
            } else {
                ok = resp.matching == 1 && resp.failed == 1;
            }
            char what[160];
            DSD_SNPRINTF(what, sizeof what, "two C_RDATA PDUs%s, corrupt %d, relaxed %d: unexpected response notices",
                         with_ext ? " after a P_HEAD" : "", corrupt, relaxed);
            rc |= verdict(&r, before, ok, what);
        }
    }
    rig_free(&r);
    return rc;
}

/* Motorola's encryption header followed by its MNIS header (a supported order): the MNIS payload is decrypted from the
 * MNIS opcode's keystream start (octet 3) and decoded. Here an RC4-encrypted ARS registration (the issue #337 vector,
 * device "1234"), its CRC32 over the encrypted octets of Motorola's compressed span. */
static int
test_encryption_then_mnis(void) {
    rig r = rig_new(0);
    const uint64_t before = mark(&r);
    static const unsigned long long rc4_r = 0x0123456789ULL; // dsd_state::R, a made-up test value
    static const uint32_t mi = 0x11223344U;
    r.state->R = rc4_r;
    // DPF 2, SAP 9, BF 4: the encryption header, the MNIS header and two blocks.
    static const uint8_t hdr[12] = {0x02, 0x90, 0, 0, 42, 0, 0, 24, 0x84, 0, 0, 0};

    // MNIS header (opcode 0x02, ARS service 0x33, IP ID 84D4) and the ARS record; the rest zero up to the octet before
    // the CRC32 and the CRC32 itself.
    enum { TOTAL = 34, KS_START = 3 };

    uint8_t pdu[TOTAL] = {0x1F, 0x10, 0x02, 0x01, 0x33, 0x84, 0xD4, 0x00, 0x09,
                          0xF0, 0x20, 0x04, 0x31, 0x32, 0x33, 0x34, 0x00, 0x00};
    const uint8_t iv[9] = {(uint8_t)(rc4_r >> 32), (uint8_t)(rc4_r >> 24), (uint8_t)(rc4_r >> 16),
                           (uint8_t)(rc4_r >> 8),  (uint8_t)rc4_r,         (uint8_t)(mi >> 24),
                           (uint8_t)(mi >> 16),    (uint8_t)(mi >> 8),     (uint8_t)mi};
    // The ciphertext runs from the keystream start to the CRC32 (no pad octets).
    uint8_t stream[64] = {0};
    rc4_block_output(256, 9, TOTAL - 4 - KS_START, iv, stream);
    for (size_t i = 0; i < (size_t)(TOTAL - 4 - KS_START); ++i) {
        pdu[KS_START + i] ^= stream[i];
    }
    // Motorola's span: octets 3 up to the octet before the CRC32 (DMR_EVENT_CRC's send_mnis_packet()).
    uint8_t span[TOTAL - 4] = {0};
    DSD_MEMCPY(span, pdu + 3, TOTAL - 8);
    crc32(span, sizeof span);
    DSD_MEMCPY(pdu + TOTAL - 4, span + TOTAL - 8, 4);
    // Motorola encryption header: SAP 9, ALG 1 (RC4), ENC 1, key 0x2A, MI 11223344.
    static const uint8_t enc_hdr[12] = {0x9F, 0x10, 0x11, 0x2A, 0, 0, 0x11, 0x22, 0x33, 0x44, 0, 0};
    uint8_t mnis_hdr[12] = {0};
    DSD_MEMCPY(mnis_hdr, pdu, 10);

    header(&r, hdr);
    header(&r, enc_hdr);
    header(&r, mnis_hdr);
    send_r12_unconfirmed(&r, pdu + 10);
    send_r12_unconfirmed(&r, pdu + 22);
    const notice_count ars = notices(&r, 0, before, "ARS Reg: 1234; Initial;");
    const int ok = ars.matching == 1 && ars.failed == 0;
    const int rc = verdict(&r, before, ok, "encryption then MNIS header: expected the decrypted ARS registration");
    rig_free(&r);
    return rc;
}

/* B6: ordinary MNIS dispatch needs an admitted MNIS header. A SAP 1 packet whose payload octet 1 is 0x10 is no MNIS
   packet without one: its payload stays an unknown PDU. */
static int
test_mnis_needs_admitted_header(void) {
    rig r = rig_new(0);
    const uint64_t before = mark(&r);
    // DPF 2, SAP 1, BF 1.
    static const uint8_t hdr[12] = {0x02, 0x10, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    uint8_t block[12] = {0x1F, 0x10, 0x02, 0x01, 0x88, 0x55, 0x01, 0};
    crc32(block, sizeof block);
    header(&r, hdr);
    send_r12_unconfirmed(&r, block);
    const int ok =
        notices(&r, 0, before, "Unknown PDU Format").matching == 1 && notices(&r, 0, before, "MNIS").matching == 0;
    const int rc = verdict(&r, before, ok, "SAP 1 without an MNIS header: expected an unknown PDU, not MNIS");
    rig_free(&r);
    return rc;
}

/* Defined short data (DPF 13, DD_HEAD) behind an admitted proprietary header (TS 102 361-3 table 6.4) keeps its
   encoding and bit padding: UTF-8 "HELLO" in a block of eight data octets, 24 bits of padding. (Before, the DPF 15
   header reset both and replaced format 13, so no text was decoded.) */
static int
test_short_data_keeps_encoding_across_extension(void) {
    rig r = rig_new(0);
    const uint64_t before = mark(&r);
    // DPF 13, SAP 10, AB 2 (the proprietary header and one block), DD format 0x12 (UTF-8), 24 pad bits.
    static const uint8_t hdr[12] = {0x0D, 0xA2, 0, 0, 42, 0, 0, 24, 0x48, 24, 0, 0};
    // Motorola encryption header, SAP 10, not encrypted.
    static const uint8_t ext[12] = {0xAF, 0x10, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t block[12] = {'H', 'E', 'L', 'L', 'O', 0, 0, 0};
    crc32(block, sizeof block);
    header(&r, hdr);
    header(&r, ext);
    const int kept = r.state->data_header_format[0] == 13U && r.state->data_header_dd_format[0] == 0x12U
                     && r.state->data_header_bit_padding[0] == 24U;
    send_r12_unconfirmed(&r, block);
    const notice_count text = notices(&r, 0, before, "Text: HELLO;");
    const int ok = kept && text.matching == 1 && text.failed == 0;
    const int rc = verdict(&r, before, ok, "DD_HEAD + P_HEAD: expected the UTF-8 text decoded");
    rig_free(&r);
    return rc;
}

static int
case_repeated_mnis(void) {
    return test_repeated_extension_refused(k_ext_mnis);
}

static int
case_repeated_other(void) {
    return test_repeated_extension_refused(k_ext_other);
}

static int
case_sack_mnis_shape(void) {
    return test_sack_with_announced_extension(k_ext_mnis);
}

static int
case_sack_encryption_shape(void) {
    return test_sack_with_announced_extension(k_ext_enc);
}

static int
case_sack_two_pdus(void) {
    return test_sack_two_rdata_pdus(0);
}

static int
case_sack_two_pdus_after_ext(void) {
    return test_sack_two_rdata_pdus(1);
}

/* ---- D4: a packet's bursts are consecutive on its slot ---- */

/* An idle burst on the slot (data type 9), one frame after the slot's last. */
static void
send_idle(const rig* r) {
    uint8_t info[196] = {0};
    r->state->symbol_clock += NEXT_BURST;
    dmr_data_burst_handler(r->opts, r->state, info, 0x09, NULL);
}

/* How a two-block unconfirmed packet is interrupted between its blocks. */
enum gap_kind {
    GAP_NONE,    /* control: the second block is the slot's next burst */
    GAP_MISSED,  /* a burst the decoder never saw: the second block comes a frame late */
    GAP_IDLE,    /* an idle burst on the slot between them */
    GAP_EPOCH,   /* the symbol timeline restarted (a flush, an input switch) */
    GAP_CARRIER, /* the receiver changed carrier */
    GAP_EARLY,   /* the second block half a frame early: the other slot's burst */
};

/* TS 102 361-1 5.1.3.1 and TS 102 361-3 5.3.3 send a packet's header and blocks as one run on its slot. A block that is
   not the slot's next burst after the packet's last is not shown to be this packet's (its own header may have been
   missed, as between two back-to-back packets): the packet is dropped, under -F too. */
static int
test_type1_gap(enum gap_kind gap) {
    rig r = rig_new(1);
    uint64_t before = mark(&r);
    // DPF 2, SAP 0, to 42 from 24, F 1, BF 2.
    static const uint8_t hdr[12] = {0x02, 0x00, 0, 0, 42, 0, 0, 24, 0x82, 0, 0, 0};
    uint8_t pdu[24];
    for (size_t i = 0; i < sizeof pdu; ++i) {
        pdu[i] = (uint8_t)(0x60U + i);
    }
    crc32(pdu, sizeof pdu);

    header(&r, hdr);
    send_r12_unconfirmed(&r, pdu);
    switch (gap) {
        case GAP_MISSED: r.state->symbol_clock += NEXT_BURST; break;
        case GAP_IDLE: send_idle(&r); break;
        case GAP_EPOCH: r.state->symbol_clock_epoch++; break;
        case GAP_CARRIER: r.state->carrier_seq++; break;
        case GAP_EARLY: r.state->symbol_clock -= NEXT_BURST / 2U; break;
        case GAP_NONE:
        default: break;
    }
    send_r12_unconfirmed(&r, pdu + 12);

    const notice_count all = notices(&r, 0, before, NULL);
    const int ok =
        gap == GAP_NONE ? (all.rows == 1 && all.failed == 0) : (all.rows == 0 && r.state->data_header_valid[0] == 0U);
    char what[96];
    DSD_SNPRINTF(what, sizeof what, "type-1 packet, interruption %d: unexpected notices", (int)gap);
    const int rc = verdict(&r, before, ok, what);
    rig_free(&r);
    return rc;
}

/* A proprietary header joins too only as the slot's next burst after its standard header: one a frame late is refused
   and ends the packet. */
static int
test_late_extension(void) {
    rig r = rig_new(0);
    uint64_t before = mark(&r);
    header(&r, k_captured_hdr);
    r.state->symbol_clock += NEXT_BURST;
    header(&r, k_captured_ext);
    const int refused = r.state->data_header_valid[0] == 0U && r.state->data_p_head[0] == 0U;
    send_captured_blocks(&r, 0);
    const int ok = refused && notices(&r, 0, before, NULL).rows == 0;
    const int rc = verdict(&r, before, ok, "MNIS header a frame late: expected it refused");
    rig_free(&r);
    return rc;
}

/* A UDT's appended blocks are transmitted consecutively (TS 102 361-4 6.5.0): a burst missed between its header and its
   block ends it. */
static int
test_udt_gap(void) {
    rig r = rig_new(0);
    uint64_t before = mark(&r);
    uint8_t block[12];
    udt_hello_block(block);
    header(&r, k_udt_header);
    r.state->symbol_clock += NEXT_BURST;
    send_r12_unconfirmed(&r, block);
    const int ok = notices(&r, 0, before, NULL).rows == 0 && r.state->data_header_valid[0] == 0U;
    const int rc = verdict(&r, before, ok, "UDT block a frame late: expected nothing published");
    rig_free(&r);
    return rc;
}

/* The slot's next burst is 288 symbols on, give or take 12 for grid slips: a block 276 or 300 symbols after its header
   joins, one 275 or 301 symbols after it does not (same carrier, timeline and colour code). */
static int
test_next_burst_window_edges(void) {
    static const struct {
        unsigned since;
        int joins;
    } edges[] = {{276U, 1}, {300U, 1}, {275U, 0}, {301U, 0}};

    // DPF 2, SAP 0, to 42 from 24, F 1, BF 1.
    static const uint8_t hdr[12] = {0x02, 0x00, 0, 0, 42, 0, 0, 24, 0x81, 0, 0, 0};
    uint8_t block[12] = {0x51, 0x52, 0x53};
    crc32(block, sizeof block);
    int rc = 0;
    for (size_t i = 0; i < sizeof edges / sizeof edges[0]; ++i) {
        rig r = rig_new(0);
        const uint64_t before = mark(&r);
        header(&r, hdr);
        // send_r12_unconfirmed() moves the clock one frame on; the block lands `since` symbols after the header.
        r.state->symbol_clock = r.state->symbol_clock + edges[i].since - NEXT_BURST;
        send_r12_unconfirmed(&r, block);
        const notice_count all = notices(&r, 0, before, NULL);
        const int ok = edges[i].joins ? (all.rows == 1 && all.failed == 0) : all.rows == 0;
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "block %u symbols after its header: expected it %s", edges[i].since,
                     edges[i].joins ? "to join" : "refused");
        rc |= verdict(&r, before, ok, what);
        rig_free(&r);
    }
    return rc;
}

static int
case_gap_none(void) {
    return test_type1_gap(GAP_NONE);
}

static int
case_gap_missed(void) {
    return test_type1_gap(GAP_MISSED);
}

static int
case_gap_idle(void) {
    return test_type1_gap(GAP_IDLE);
}

static int
case_gap_epoch(void) {
    return test_type1_gap(GAP_EPOCH);
}

static int
case_gap_carrier(void) {
    return test_type1_gap(GAP_CARRIER);
}

static int
case_gap_early(void) {
    return test_type1_gap(GAP_EARLY);
}

int
main(void) {
    InitAllFecFunction();
    assert(dmr_test_check_reference_burst());
    int failures = 0;

    struct {
        const char* name;
        int (*fn)(void);
    } cases[] = {
        {"E4 UDT + rate-1 block, strict", test_udt_rate1_block_strict},
        {"E4 UDT header overwritten, relaxed", test_udt_header_overwritten_relaxed},
        {"UDT + rate-3/4 block, strict", case_udt_rate34_strict},
        {"UDT + rate-3/4 block, relaxed", case_udt_rate34_relaxed},
        {"SACK + rate-1 block, strict", case_rdata_rate1_strict},
        {"SACK + rate-1 block, relaxed", case_rdata_rate1_relaxed},
        {"SACK + rate-3/4 block, strict", case_rdata_rate34_strict},
        {"SACK + rate-3/4 block, relaxed", case_rdata_rate34_relaxed},
        {"confirmed mixed coding rates, strict", case_mixed_rates_strict},
        {"confirmed mixed coding rates, relaxed", case_mixed_rates_relaxed},
        {"block of a non-data burst code", test_non_data_burst_code},
        {"E5 DPF 15 after a SACK that announced none", test_dpf15_after_sack_without_announcement},
        {"E5 DPF 15 mid-packet, relaxed", test_dpf15_mid_packet_relaxed},
        {"DPF 15 after a raw short data block", test_dpf15_after_short_data_block},
        {"captured MNIS: span from the admitted header", test_captured_mnis_span},
        {"E5 MNIS then encryption header refused", test_mnis_then_encryption_refused},
        {"repeated MNIS header refused", case_repeated_mnis},
        {"repeated proprietary header refused", case_repeated_other},
        {"announced proprietary header missing", test_announced_extension_missing},
        {"proprietary header takes the last block", test_extension_exhausts_blocks},
        {"SAP 9 SACK + MNIS-shaped P_HEAD", case_sack_mnis_shape},
        {"SAP 9 SACK + encryption-shaped P_HEAD", case_sack_encryption_shape},
        {"ACK with an announced encryption-shaped P_HEAD", case_ack_announced_extension},
        {"NACK with an announced encryption-shaped P_HEAD", case_nack_announced_extension},
        {"class 1 type 7 (no NACK) with a P_HEAD after it", test_undefined_nack_type_arms_nothing},
        {"SACK with two C_RDATA PDUs", case_sack_two_pdus},
        {"SACK with two C_RDATA PDUs after a P_HEAD", case_sack_two_pdus_after_ext},
        {"encryption then MNIS header", test_encryption_then_mnis},
        {"MNIS needs an admitted MNIS header", test_mnis_needs_admitted_header},
        {"DD_HEAD keeps its encoding across a P_HEAD", test_short_data_keeps_encoding_across_extension},
        {"type-1 packet, consecutive blocks", case_gap_none},
        {"type-1 packet, a burst missed between blocks", case_gap_missed},
        {"type-1 packet, an idle burst between blocks", case_gap_idle},
        {"type-1 packet, a new symbol timeline between blocks", case_gap_epoch},
        {"type-1 packet, a new carrier between blocks", case_gap_carrier},
        {"type-1 packet, a block half a frame early", case_gap_early},
        {"next-burst window edges (276/300 join, 275/301 refused)", test_next_burst_window_edges},
        {"MNIS header a frame late", test_late_extension},
        {"UDT block a frame late", test_udt_gap},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        const int rc = cases[i].fn();
        DSD_FPRINTF(stderr, "\n[%s] %s\n", rc == 0 ? "PASS" : "FAIL", cases[i].name);
        failures += rc;
    }
    if (failures == 0) {
        puts("DMR_PACKET_ASSEMBLY: PASS");
    }
    return failures == 0 ? 0 : 1;
}
