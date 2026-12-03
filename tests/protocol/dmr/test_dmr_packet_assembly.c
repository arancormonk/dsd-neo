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
