// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/* DMR confirmed packet data: which packets are decoded as a whole message. A first try (Full Message Flag 1) carries its
 * blocks' DBSNs 0 .. M-1 in order (TS 102 361-1 9.3.20, 9.3.26); a subsequent attempt (F 0) may resend any of them
 * (TS 102 361-3 5.4.1); a packet may be one fragment of a longer message (TS 102 361-1 9.3.25, table 9.38).
 *
 * Headers go through dmr_dheader() and data blocks through the real burst handler (dmr_data_burst_handler(), BPTC rate
 * 1/2). Every case runs on TS1 beside a clean unconfirmed packet on TS2 whose bursts alternate with it, one burst (144
 * symbols) apart; that packet must still be published whatever happens to TS1's. Radio IDs are made up. */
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
#include <dsd-neo/fec/bptc.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_test_encoder.h"
#include "test_support.h"

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int last_slot;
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
    r.last_slot = -1;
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

/* What the decoder writes to stderr between log_begin() and log_end(), kept in @p log (always terminated). */
static dsd_test_capture_stderr g_capture;
static int g_capturing;

static void
log_begin(void) {
    (void)fflush(stderr);
    g_capturing = dsd_test_capture_stderr_begin(&g_capture, "dmr_confirmed") == 0;
    assert(g_capturing);
}

static void
log_end(char* log, size_t log_size) {
    log[0] = '\0';
    if (g_capturing) {
        (void)dsd_test_capture_stderr_end(&g_capture);
        (void)dsd_test_capture_stderr_read(&g_capture, log, log_size);
        g_capturing = 0;
    }
}

static int
expect_log(const char* log, const char* needle, int present, const char* label) {
    const int found = strstr(log, needle) != NULL;
    if (found != present) {
        DSD_FPRINTF(stderr, "\n%s: expected the console %s \"%s\"; it %s", label, present ? "to show" : "not to show",
                    needle, found ? "does" : "does not");
        return 0;
    }
    return 1;
}

// The next burst on @p slot: one burst (144 symbols) after the other slot's, one TDMA frame (288) after its own.
static void
at_slot(rig* r, uint8_t slot) {
    r->state->symbol_clock += (r->last_slot == (int)slot) ? 288U : 144U;
    r->last_slot = slot;
    r->state->currentslot = slot;
}

static void
unpack(const uint8_t* bytes, uint8_t* bits, size_t count) {
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8U] >> (7U - i % 8U)) & 1U);
    }
}

static void
header(rig* r, uint8_t slot, const uint8_t bytes[12]) {
    uint8_t copy[12];
    uint8_t bits[96];
    DSD_MEMCPY(copy, bytes, sizeof copy);
    unpack(copy, bits, sizeof copy);
    at_slot(r, slot);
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

/* Corrupts an encoded burst so that the BPTC decoder reaches no codeword, yet the best-effort payload it extracts is
 * still @p payload (and R zero): errors only in parity positions (matrix rows 9-12 and columns 11-14), heavy enough to
 * leave rows or columns off the code. A deterministic search, so every run sends the same burst. */
static void
corrupt_bptc_keep_payload(uint8_t info[196], const uint8_t payload[96]) {
    int interleaved_of[196] = {0};
    for (int i = 0; i < 196; ++i) {
        uint8_t unit[196] = {0};
        uint8_t de[196] = {0};
        unit[i] = 1;
        BPTCDeInterleaveDMRData(unit, de);
        for (int d = 0; d < 196; ++d) {
            if (de[d] != 0U) {
                interleaved_of[d] = i;
            }
        }
    }
    int parity[196];
    int parity_count = 0;
    for (int d = 1; d < 196; ++d) {
        const int row = (d - 1) / 15;
        const int col = (d - 1) % 15;
        if (row >= 9 || col >= 11) {
            parity[parity_count++] = d;
        }
    }
    uint32_t seed = 0x2545F491U;
    for (int trial = 0; trial < 200000; ++trial) {
        uint8_t candidate[196];
        DSD_MEMCPY(candidate, info, sizeof candidate);
        for (int k = 0; k < 8; ++k) {
            seed = seed * 1664525U + 1013904223U;
            candidate[interleaved_of[parity[(seed >> 8) % (uint32_t)parity_count]]] ^= 1U;
        }
        uint8_t de[196];
        uint8_t out[96];
        uint8_t r_bits[3];
        BPTCDeInterleaveDMRData(candidate, de);
        if (BPTC_196x96_Extract_Data(de, out, r_bits) != 0U && memcmp(out, payload, sizeof out) == 0
            && (r_bits[0] | r_bits[1] | r_bits[2]) == 0U) {
            DSD_MEMCPY(info, candidate, sizeof candidate);
            return;
        }
    }
    assert(0 && "no BPTC error pattern found that keeps the payload");
}

static void
send_bptc_fec(rig* r, uint8_t slot, const uint8_t bits[96], const uint8_t reserved[3], int fec_failed) {
    uint8_t info[196];
    at_slot(r, slot);
    dmr_test_encode_bptc_196x96(bits, reserved, info);
    if (fec_failed) {
        corrupt_bptc_keep_payload(info, bits);
    }
    dmr_data_burst_handler(r->opts, r->state, info, 0x07, NULL);
}

static void
send_bptc(rig* r, uint8_t slot, const uint8_t bits[96], const uint8_t reserved[3]) {
    send_bptc_fec(r, slot, bits, reserved, 0);
}

static const uint8_t k_no_reserved[3] = {0, 0, 0};
static const uint8_t k_ras_reserved[3] = {1, 0, 0};

// One unconfirmed rate-1/2 block (data type 7) of twelve octets.
static void
send_r12(rig* r, uint8_t slot, const uint8_t data[12]) {
    uint8_t bits[96];
    unpack(data, bits, 12);
    send_bptc(r, slot, bits, k_no_reserved);
}

typedef enum {
    BLOCK_GOOD,       // its CRC9 passes
    BLOCK_BAD_CRC9,   // its CRC9 fails
    BLOCK_RAS,        // its CRC9 fails and its reserved bits are set: -F accepts it as RAS
    BLOCK_FEC_FAILED, // its BPTC decode reaches no codeword, but the bits it extracts pass their CRC9
} block_kind;

// One confirmed rate-1/2 block: DBSN and CRC9 (mask 0x0F0) ahead of ten data octets.
static void
send_r12c(rig* r, uint8_t slot, uint8_t dbsn, const uint8_t data[10], block_kind kind) {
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
    uint16_t crc = (uint16_t)((ComputeCrc9Bit(conf, 87) ^ 0x0F0U) & 0x1FFU);
    if (kind == BLOCK_BAD_CRC9 || kind == BLOCK_RAS) {
        crc ^= 0x001U;
    }
    for (unsigned i = 0; i < 9U; ++i) {
        bits[7U + i] = (uint8_t)((crc >> (8U - i)) & 1U);
    }
    send_bptc_fec(r, slot, bits, kind == BLOCK_RAS ? k_ras_reserved : k_no_reserved, kind == BLOCK_FEC_FAILED);
}

/* Notices the slot published since `before`: how many, how many carry `needle`, and how many are marked failed or
 * RAS. */
typedef struct {
    int rows;
    int matching;
    int failed;
    int ras;
} notice_count;

static notice_count
notices(const rig* r, uint8_t slot, uint64_t before, const char* needle) {
    notice_count out = {0, 0, 0, 0};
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
        if ((row->crc_invalid & DSD_CRC_RAS_UNVERIFIED) != 0U) {
            out.ras++;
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
        DSD_FPRINTF(stderr, "\n    TS%u notice: crc_invalid=%u event=\"%s\" text=\"%s\"", (unsigned)slot + 1U,
                    (unsigned)row->crc_invalid, row->event_string, row->text_message);
    }
}

/* ---- The companion packet on TS2 ---- */

// DPF 2 (unconfirmed), SAP 5, to 77 from 66, F 1, BF 3, FSN 0 (an unconfirmed single fragment): three clean blocks.
static const uint8_t k_companion_header[12] = {0x02, 0x50, 0, 0, 77, 0, 0, 66, 0x83, 0x00, 0, 0};
static const char k_companion_notice[] = "DATA TGT: 77; SRC: 66; Unknown PDU Format;";

typedef struct {
    uint8_t blocks[36];
    int sent;
    uint64_t before;
} companion;

static companion
companion_start(rig* r) {
    companion c;
    for (size_t i = 0; i < sizeof c.blocks; ++i) {
        c.blocks[i] = (uint8_t)(0x60U + i);
    }
    crc32(c.blocks, sizeof c.blocks);
    c.sent = 0;
    c.before = r->state->event_history_s[1].push_seq;
    header(r, 1, k_companion_header);
    return c;
}

static void
companion_next(rig* r, companion* c) {
    assert(c->sent < 3);
    send_r12(r, 1, c->blocks + (size_t)c->sent * 12U);
    c->sent++;
}

// Sends what is left of the companion packet and reports whether TS2 published it, clean, and nothing else.
static int
companion_finish(rig* r, companion* c, const char* label) {
    while (c->sent < 3) {
        companion_next(r, c);
    }
    const notice_count got = notices(r, 1, c->before, k_companion_notice);
    const int ok = got.rows == 1 && got.matching == 1 && got.failed == 0 && got.ras == 0;
    if (!ok) {
        DSD_FPRINTF(stderr, "\n%s: the TS2 packet was not published clean (%d rows, %d matching, %d failed, %d RAS)",
                    label, got.rows, got.matching, got.failed, got.ras);
        dump_notices(r, 1, c->before);
    }
    return ok;
}

/* ---- TS1 packets ---- */

// DPF 3 (confirmed), SAP 5, to 42 from 24; F and BF in octet 8, FSN in octet 9.
static void
confirmed_header(uint8_t out[12], int full, uint8_t bf, uint8_t fsn) {
    const uint8_t h[12] = {0x03, 0x50, 0, 0, 42, 0, 0, 24, (uint8_t)((full ? 0x80U : 0U) | bf), fsn, 0, 0};
    DSD_MEMCPY(out, h, 12);
}

// The ten-octet blocks of a confirmed packet of `blocks` blocks whose last four octets are its packet CRC32.
static void
confirmed_payload(uint8_t* out, uint8_t blocks) {
    const size_t len = (size_t)blocks * 10U;
    for (size_t i = 0; i < len; ++i) {
        out[i] = (uint8_t)(0x11U + i);
    }
    crc32(out, len);
}

static const char k_ts1_notice[] = "DATA TGT: 42; SRC: 24; Unknown PDU Format;";

typedef struct {
    uint8_t dbsn;
    block_kind kind;
} block_spec;

/* A confirmed packet on TS1: its header, then `count` blocks carrying `spec`'s DBSNs and CRC9 verdicts over `data`, or
 * when that is NULL over a payload whose packet CRC32 checks. Its bursts alternate with the TS2 companion's. Returns
 * whether the companion survived. */
static int
run_confirmed(rig* r, const uint8_t hdr[12], const block_spec* spec, uint8_t count, const uint8_t* data,
              const char* label) {
    uint8_t payload[10 * 4];
    assert(count >= 1 && count <= 3);
    if (data != NULL) {
        DSD_MEMCPY(payload, data, (size_t)count * 10U);
    } else {
        confirmed_payload(payload, count);
    }
    header(r, 0, hdr);
    companion c = companion_start(r);
    for (uint8_t b = 0; b < count; ++b) {
        send_r12c(r, 0, spec[b].dbsn, payload + (size_t)b * 10U, spec[b].kind);
        companion_next(r, &c);
    }
    return companion_finish(r, &c, label);
}

static int
expect_ts1(const rig* r, uint64_t before, const char* needle, int rows, int matching, int failed, int ras,
           const char* label) {
    const notice_count got = notices(r, 0, before, needle);
    const int ok = got.rows == rows && got.matching == matching && got.failed == failed && got.ras == ras;
    if (!ok) {
        DSD_FPRINTF(
            stderr,
            "\n%s: TS1 expected %d rows, %d with \"%s\", %d failed, %d RAS; got %d, %d, %d, %d (header disarmed "
            "%d)",
            label, rows, matching, needle != NULL ? needle : "", failed, ras, got.rows, got.matching, got.failed,
            got.ras, r->state->data_header_valid[0] == 0);
        dump_notices(r, 0, before);
    }
    return ok;
}

/* E7 (TS 102 361-1 9.3.26): on a first try the DBSNs run 0 .. M-1. Block 0 is followed by a block whose CRC9 passes but
 * whose DBSN is 5: it is not this packet's next block. Strict CRC and -F both drop the packet, TS1's alone; with DBSN 1
 * the same blocks are published clean. */
static int
test_verified_gap_dropped(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "gap -F" : "gap strict";
    uint8_t hdr[12];
    confirmed_header(hdr, 1, 2, 8);
    int ok = 1;

    uint64_t before = r.state->event_history_s[0].push_seq;
    const block_spec in_order[2] = {{0, BLOCK_GOOD}, {1, BLOCK_GOOD}};
    ok &= run_confirmed(&r, hdr, in_order, 2, NULL, label);
    ok &= expect_ts1(&r, before, k_ts1_notice, 1, 1, 0, 0, label);

    before = r.state->event_history_s[0].push_seq;
    const block_spec gap[2] = {{0, BLOCK_GOOD}, {5, BLOCK_GOOD}};
    ok &= run_confirmed(&r, hdr, gap, 2, NULL, label);
    ok &= expect_ts1(&r, before, NULL, 0, 0, 0, 0, label);
    ok &= r.state->data_header_valid[0] == 0;
    rig_free(&r);
    return ok ? 0 : 1;
}

/* A block that is not its packet's next burst on the slot (one burst missed in between) has no position in the packet,
 * whatever its DBSN: a CRC9-valid block with DBSN 1 after the header alone is the packet's discontinuity, so the
 * assembler drops the packet and keeps the slot's source and target; the DBSN check, which would reset the slot, never
 * runs (dmr_confirmed_packet_armed()). */
static int
test_late_block_has_no_position(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "late block -F" : "late block strict";
    uint8_t hdr[12];
    uint8_t payload[20];
    char log[16384];
    confirmed_header(hdr, 1, 2, 8);
    confirmed_payload(payload, 2);
    log_begin();
    header(&r, 0, hdr);
    r.state->symbol_clock += 288U; // the slot's next burst went by undecoded
    send_r12c(&r, 0, 1, payload + 10, BLOCK_GOOD);
    log_end(log, sizeof log);
    int ok = 1;
    if (r.state->dmr_lrrp_source[0] != 24U || r.state->dmr_lrrp_target[0] != 42U
        || r.state->data_header_valid[0] != 0U) {
        DSD_FPRINTF(stderr, "\n%s: source %llu, target %llu, armed %u", label,
                    (unsigned long long)r.state->dmr_lrrp_source[0], (unsigned long long)r.state->dmr_lrrp_target[0],
                    (unsigned)r.state->data_header_valid[0]);
        ok = 0;
    }
    ok &= expect_log(log, "Confirmed data block DBSN", 0, label);
    ok &= expect_log(log, "Data block not the next burst of its packet on its slot; packet dropped;", 1, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* A block the assembler refuses for anything but its timing has no position either: after a confirmed SAP 9 header
 * that announced a proprietary header, a CRC9-valid block with DBSN 1 comes first (@p case_kind 0); after a rate-1
 * block took position 0, a rate-1/2 block with DBSN 0 comes (1). Either is refused by the assembler, which keeps the
 * slot's source and target; the DBSN check, which would reset the slot, never runs. */
static int
test_refused_block_has_no_position(int case_kind) {
    rig r = rig_new(0);
    const char* label = case_kind ? "block of another data type" : "block before the announced P_HEAD";
    uint8_t hdr[12];
    uint8_t payload[20];
    char log[16384];
    confirmed_header(hdr, 1, 2, 8);
    if (case_kind == 0) {
        hdr[1] = 0x90U; // SAP 9: a proprietary header follows (TS 102 361-1 8.2.1.4)
    }
    confirmed_payload(payload, 2);
    log_begin();
    header(&r, 0, hdr);
    if (case_kind == 1) {
        // As if a rate-1 block had taken data position 0.
        r.state->data_block_type[0] = 0x0AU;
        r.state->data_dbsn_expected[0] = 1U;
    }
    send_r12c(&r, 0, case_kind ? 0U : 1U, payload, BLOCK_GOOD);
    log_end(log, sizeof log);
    int ok = 1;
    if (r.state->dmr_lrrp_source[0] != 24U || r.state->dmr_lrrp_target[0] != 42U
        || r.state->data_header_valid[0] != 0U) {
        DSD_FPRINTF(stderr, "\n%s: source %llu, target %llu, armed %u", label,
                    (unsigned long long)r.state->dmr_lrrp_source[0], (unsigned long long)r.state->dmr_lrrp_target[0],
                    (unsigned)r.state->data_header_valid[0]);
        ok = 0;
    }
    ok &= expect_log(log, "Confirmed data block DBSN", 0, label);
    ok &= expect_log(log,
                     case_kind ? "Data block of data type 7 in a packet of data type A; packet dropped;"
                               : "Data block before the proprietary header its header announced; packet dropped;",
                     1, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* A block whose CRC9 failed takes its position but is no evidence (TS 102 361-1 9.3.26): good DBSN 0, a failed block
 * (its DBSN read as 9), good DBSN 2 is one complete packet. After the failed block the slot is still armed at data
 * position 2, and nothing is dropped. Strict CRC suppresses the packet (a block failed); -F publishes it marked. The
 * same holds for a block whose BPTC decode failed while its best-effort bits pass their CRC9. */
static int
test_failed_block_keeps_position(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "good/failed/good -F" : "good/failed/good strict";
    uint8_t hdr[12];
    uint8_t payload[30];
    char log[16384];
    int ok = 1;
    confirmed_header(hdr, 1, 3, 8);
    confirmed_payload(payload, 3);
    static const block_kind middle[2] = {BLOCK_BAD_CRC9, BLOCK_FEC_FAILED};
    for (size_t m = 0; m < 2; ++m) {
        const uint64_t before = r.state->event_history_s[0].push_seq;
        log_begin();
        header(&r, 0, hdr);
        companion c = companion_start(&r);
        send_r12c(&r, 0, 0, payload, BLOCK_GOOD);
        companion_next(&r, &c);
        send_r12c(&r, 0, 9, payload + 10, middle[m]);
        const int armed = r.state->data_header_valid[0] == 1U && r.state->data_dbsn_have[0] == 1U
                          && r.state->data_dbsn_expected[0] == 2U;
        companion_next(&r, &c);
        send_r12c(&r, 0, 2, payload + 20, BLOCK_GOOD);
        log_end(log, sizeof log);
        ok &= companion_finish(&r, &c, label);
        if (!armed) {
            DSD_FPRINTF(stderr, "\n%s: TS1 not armed at data position 2 after the failed block (%zu)", label, m);
            ok = 0;
        }
        ok &= expect_log(log, "packet dropped", 0, label);
        if (relaxed) {
            ok &= expect_ts1(&r, before, k_ts1_notice, 1, 1, 1, 0, label);
        } else {
            ok &= expect_ts1(&r, before, NULL, 0, 0, 0, 0, label);
        }
        ok &= r.state->data_header_valid[0] == 0;
    }
    rig_free(&r);
    return ok ? 0 : 1;
}

/* B2: the expected DBSN never comes from a block whose CRC9 failed. A failed first block (its DBSN read as 9), then good
 * DBSN 1, completes: -F publishes it marked, strict CRC suppresses it. */
static int
test_failed_first_block_seeds_nothing(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "failed/good -F" : "failed/good strict";
    uint8_t hdr[12];
    confirmed_header(hdr, 1, 2, 8);
    const uint64_t before = r.state->event_history_s[0].push_seq;
    const block_spec spec[2] = {{9, BLOCK_BAD_CRC9}, {1, BLOCK_GOOD}};
    int ok = run_confirmed(&r, hdr, spec, 2, NULL, label);
    ok &= expect_ts1(&r, before, relaxed ? k_ts1_notice : NULL, relaxed, relaxed, relaxed, 0, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* B4: a block -F accepts as RAS failed its CRC9, so its DBSN is no evidence either. Good DBSN 0, a RAS block (its DBSN
 * read as 9), good DBSN 2 is published, marked RAS. */
static int
test_ras_block_is_no_evidence(void) {
    rig r = rig_new(1);
    const char* label = "good/RAS/good -F";
    uint8_t hdr[12];
    confirmed_header(hdr, 1, 3, 8);
    const uint64_t before = r.state->event_history_s[0].push_seq;
    const block_spec spec[3] = {{0, BLOCK_GOOD}, {9, BLOCK_RAS}, {2, BLOCK_GOOD}};
    int ok = run_confirmed(&r, hdr, spec, 3, NULL, label);
    ok &= expect_ts1(&r, before, k_ts1_notice, 1, 1, 0, 1, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* TS 102 361-3 5.4.1: a selective retry (F 0) resends only the blocks the receiver asked for, here DBSN 5 alone, which
 * ends in user octets rather than a packet CRC32. It is reported, its block's CRC9 verdict with it, and never decoded
 * as a whole message or logged as a packet CRC error. With F 1 the same block is not block 0, so the packet is
 * dropped. */
static int
test_lone_retry_block_reported(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "retry DBSN 5 -F" : "retry DBSN 5 strict";
    uint8_t hdr[12];
    int ok = 1;

    // Middle-of-message user octets: whatever their last four hold, they are no packet CRC32.
    static const uint8_t user[10] = {'M', 'I', 'D', 'D', 'L', 'E', ' ', 'B', 'L', 'K'};
    char log[16384];
    confirmed_header(hdr, 0, 1, 8);
    uint64_t before = r.state->event_history_s[0].push_seq;
    const block_spec retry[1] = {{5, BLOCK_GOOD}};
    log_begin();
    ok &= run_confirmed(&r, hdr, retry, 1, user, label);
    log_end(log, sizeof log);
    ok &= expect_ts1(&r, before,
                     "DATA TGT: 42; SRC: 24; Confirmed Data Retry (F 0); Block CRC9 OK; completeness unknown; not "
                     "decoded;",
                     1, 1, 0, 0, label);
    ok &= expect_ts1(&r, before, "Unknown PDU", 1, 0, 0, 0, label);
    ok &= expect_log(log, "Block CRC9 OK", 1, label);
    ok &= expect_log(log, "CRC32", 0, label);

    // The retry's block failed its CRC9, or its FEC while its bits pass their CRC9: -F reports it marked, strict CRC
    // not at all.
    static const block_kind failures[2] = {BLOCK_BAD_CRC9, BLOCK_FEC_FAILED};
    for (size_t k = 0; k < 2; ++k) {
        before = r.state->event_history_s[0].push_seq;
        const block_spec failed[1] = {{5, failures[k]}};
        log_begin();
        ok &= run_confirmed(&r, hdr, failed, 1, user, label);
        log_end(log, sizeof log);
        ok &=
            expect_ts1(&r, before, "Confirmed Data Retry (F 0); Block CRC9 ERR;", relaxed, relaxed, relaxed, 0, label);
        ok &= expect_log(log, "Block CRC9 ERR", 1, label);
        ok &= expect_log(log, "CRC32", 0, label);
    }

    confirmed_header(hdr, 1, 1, 8);
    before = r.state->event_history_s[0].push_seq;
    ok &= run_confirmed(&r, hdr, retry, 1, NULL, label);
    ok &= expect_ts1(&r, before, NULL, 0, 0, 0, 0, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* TS 102 361-1 table 9.38: a confirmed packet that is a whole message has FSN 1000; FSN 0 marks the first fragment of a
 * longer one, 1001 the last fragment numbered 1. Each fragment is reported, not decoded as a whole message. */
static int
test_confirmed_fragment_reported(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "confirmed fragment -F" : "confirmed fragment strict";
    uint8_t hdr[12];
    const block_spec spec[2] = {{0, BLOCK_GOOD}, {1, BLOCK_GOOD}};
    int ok = 1;
    static const uint8_t fsns[2] = {0x0, 0x9};
    for (size_t i = 0; i < 2; ++i) {
        char needle[64];
        DSD_SNPRINTF(needle, sizeof needle, "DATA TGT: 42; SRC: 24; Fragment (FSN %u)", (unsigned)fsns[i]);
        confirmed_header(hdr, 1, 2, fsns[i]);
        const uint64_t before = r.state->event_history_s[0].push_seq;
        ok &= run_confirmed(&r, hdr, spec, 2, NULL, label);
        ok &= expect_ts1(&r, before, needle, 1, 1, 0, 0, label);
        ok &= expect_ts1(&r, before, "Unknown PDU", 1, 0, 0, 0, label);
    }

    // A fragment whose CRC32 fails while every block's CRC9 passes: strict CRC publishes nothing, -F one marked report.
    uint8_t payload[20];
    confirmed_payload(payload, 2);
    payload[19] ^= 0x01U;
    confirmed_header(hdr, 1, 2, 0);
    const uint64_t before = r.state->event_history_s[0].push_seq;
    ok &= run_confirmed(&r, hdr, spec, 2, payload, label);
    ok &= expect_ts1(&r, before, "DATA TGT: 42; SRC: 24; Fragment (FSN 0)", relaxed, relaxed, relaxed, 0, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* TS 102 361-1 9.3.26: DBSNs number the data blocks only. A standard header (SAP 9, a proprietary header to follow,
 * 8.2.1.4) and a P_HEAD, then DBSN 0 and 1, decode; the same with a CRC9-valid DBSN 1 as the first data block drops the
 * packet on TS1 only. */
static int
test_proprietary_header_takes_no_position(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "P_HEAD then DBSN 0 -F" : "P_HEAD then DBSN 0 strict";
    // DPF 3, SAP 9, to 42 from 24, F 1, BF 3 (the P_HEAD and two data blocks), FSN 1000.
    static const uint8_t hdr[12] = {0x03, 0x90, 0, 0, 42, 0, 0, 24, 0x83, 0x08, 0, 0};
    // DPF 15, SAP 5, a made-up MFID 0x58 (not Motorola, so neither MNIS nor encryption).
    static const uint8_t ext[12] = {0x5F, 0x58, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0, 0};
    uint8_t payload[20];
    confirmed_payload(payload, 2);
    char log[16384];
    int ok = 1;
    for (int first = 0; first <= 1; ++first) {
        const uint64_t before = r.state->event_history_s[0].push_seq;
        log_begin();
        header(&r, 0, hdr);
        companion c = companion_start(&r);
        header(&r, 0, ext);
        companion_next(&r, &c);
        send_r12c(&r, 0, (uint8_t)first, payload, BLOCK_GOOD);
        companion_next(&r, &c);
        send_r12c(&r, 0, (uint8_t)(first + 1), payload + 10, BLOCK_GOOD);
        log_end(log, sizeof log);
        ok &= companion_finish(&r, &c, label);
        if (first == 0) {
            ok &= expect_ts1(&r, before, "DATA TGT: 42; SRC: 24; Unknown PDU Format;", 1, 1, 0, 0, label);
            ok &= expect_log(log, "packet dropped", 0, label);
        } else {
            ok &= expect_ts1(&r, before, NULL, 0, 0, 0, 0, label);
            ok &= expect_log(log, "DBSN 1 at data block 0; packet dropped;", 1, label);
        }
    }
    rig_free(&r);
    return ok ? 0 : 1;
}

/* TS 102 361-1 9.3.25: only confirmed data is fragmented. An unconfirmed packet's FSN should be 0000 (the TS2 companion
 * is one), but a sender that sets another value still sends one whole packet: it is decoded, not reported as a
 * fragment. */
static int
test_unconfirmed_fsn_ignored(void) {
    rig r = rig_new(0);
    const char* label = "unconfirmed FSN 8";
    // DPF 2, SAP 5, to 42 from 24, F 1, BF 1, FSN 1000.
    static const uint8_t hdr[12] = {0x02, 0x50, 0, 0, 42, 0, 0, 24, 0x81, 0x08, 0, 0};
    uint8_t block[12];
    for (size_t i = 0; i < sizeof block; ++i) {
        block[i] = (uint8_t)(0x30U + i);
    }
    crc32(block, sizeof block);
    const uint64_t before = r.state->event_history_s[0].push_seq;
    header(&r, 0, hdr);
    companion c = companion_start(&r);
    send_r12(&r, 0, block);
    int ok = companion_finish(&r, &c, label);
    ok &= expect_ts1(&r, before, "DATA TGT: 42; SRC: 24;", 1, 1, 0, 0, label);
    ok &= expect_ts1(&r, before, "Fragment", 1, 0, 0, 0, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* TS 102 361-3 table 6.5: confirmed short data (A 1) with SARQ 1 sets F 0 on a subsequent attempt, which is reported,
 * not decoded. The same header with F 1 is a first try and decodes. Defined data (DPF 13, UTF-8) and raw data (DPF 14)
 * alike. */
static int
test_short_data_retry_reported(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "short data retry -F" : "short data retry strict";
    int ok = 1;
    for (int dpf = 13; dpf <= 14; ++dpf) {
        for (int full = 1; full >= 0; --full) {
            // A 1, AB 1, SAP 10, to 42 from 24; DD 0x12 (or ports 0) with SARQ 1 and F; no bit padding.
            const uint8_t sd8 = (uint8_t)((dpf == 13 ? (0x12U << 2) : 0U) | 0x02U | (full ? 1U : 0U));
            const uint8_t hdr[12] = {(uint8_t)(0x40U | (unsigned)dpf), 0xA1, 0, 0, 42, 0, 0, 24, sd8, 0, 0, 0};
            uint8_t payload[10] = {'H', 'E', 'L', 'L', 'O', '!', 0, 0, 0, 0};
            crc32(payload, sizeof payload);
            const block_spec spec[1] = {{full ? 0 : 3, BLOCK_GOOD}};
            const uint64_t before = r.state->event_history_s[0].push_seq;
            header(&r, 0, hdr);
            companion c = companion_start(&r);
            send_r12c(&r, 0, spec[0].dbsn, payload, spec[0].kind);
            ok &= companion_finish(&r, &c, label);
            if (full) {
                ok &= expect_ts1(&r, before, "Short Data SRC: 24; TGT: 42;", 1, 1, 0, 0, label);
            } else {
                ok &= expect_ts1(&r, before, "DATA TGT: 42; SRC: 24; Confirmed Data Retry (F 0)", 1, 1, 0, 0, label);
            }
        }
    }
    rig_free(&r);
    return ok ? 0 : 1;
}

/* TS 102 361-3 table 6.5: confirmed short data without SARQ (A 1, SARQ 0) has F 1 and is a first try too: DBSN 0 decodes,
 * a CRC9-valid nonzero first DBSN drops the packet on TS1 only. DD_HEAD and R_HEAD alike. */
static int
test_short_data_without_sarq(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "short data SARQ 0 -F" : "short data SARQ 0 strict";
    char log[16384];
    int ok = 1;
    for (int dpf = 13; dpf <= 14; ++dpf) {
        for (int dbsn = 0; dbsn <= 2; dbsn += 2) {
            // A 1, AB 1, SAP 10, to 42 from 24; DD 0x12 (or ports 0) with SARQ 0 and F 1; no bit padding.
            const uint8_t sd8 = (uint8_t)((dpf == 13 ? (0x12U << 2) : 0U) | 0x01U);
            const uint8_t hdr[12] = {(uint8_t)(0x40U | (unsigned)dpf), 0xA1, 0, 0, 42, 0, 0, 24, sd8, 0, 0, 0};
            uint8_t payload[10] = {'H', 'E', 'L', 'L', 'O', '!', 0, 0, 0, 0};
            crc32(payload, sizeof payload);
            const uint64_t before = r.state->event_history_s[0].push_seq;
            log_begin();
            header(&r, 0, hdr);
            companion c = companion_start(&r);
            send_r12c(&r, 0, (uint8_t)dbsn, payload, BLOCK_GOOD);
            log_end(log, sizeof log);
            ok &= companion_finish(&r, &c, label);
            if (dbsn == 0) {
                ok &= expect_ts1(&r, before, "Short Data SRC: 24; TGT: 42;", 1, 1, 0, 0, label);
            } else {
                ok &= expect_ts1(&r, before, NULL, 0, 0, 0, 0, label);
                ok &= expect_log(log, "packet dropped", 1, label);
            }
        }
    }
    rig_free(&r);
    return ok ? 0 : 1;
}

/* TS 102 361-1 table 9.17A: a confirmed SP_HEAD (DPF 14, A 1, no appended blocks) carries a ten-bit status value where
 * an R_HEAD has SARQ and F, and ends at its header. Whichever value the bit F would be takes, it arms no DBSN check and
 * marks no retry: a stray CRC9-valid block with DBSN 3 afterwards logs no drop and leaves the slot's addresses. */
static int
test_status_header_arms_nothing(void) {
    rig r = rig_new(0);
    const char* label = "SP_HEAD";
    char log[16384];
    int ok = 1;
    static const uint8_t data[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    for (int bit71 = 0; bit71 <= 1; ++bit71) {
        // A 1, AB 0, SAP 10, to 42 from 24; ports 0; status 0x2A5 with its second bit (header bit 71) set or clear.
        const uint8_t hdr[12] = {0x4E, 0xA0, 0, 0, 42, 0, 0, 24, (uint8_t)(0x02U | (unsigned)bit71), 0xA5, 0, 0};
        log_begin();
        header(&r, 0, hdr);
        companion c = companion_start(&r);
        const int armed_nothing = r.state->data_dbsn_have[0] == 0U && r.state->data_retry[0] == 0U;
        send_r12c(&r, 0, 3, data, BLOCK_GOOD);
        log_end(log, sizeof log);
        ok &= companion_finish(&r, &c, label);
        if (!armed_nothing || r.state->dmr_lrrp_source[0] != 24 || r.state->dmr_lrrp_target[0] != 42) {
            DSD_FPRINTF(stderr, "\n%s (bit 71 = %d): sequence %u, retry %u, source %lld, target %lld", label, bit71,
                        (unsigned)r.state->data_dbsn_have[0], (unsigned)r.state->data_retry[0],
                        (long long)r.state->dmr_lrrp_source[0], (long long)r.state->dmr_lrrp_target[0]);
            ok = 0;
        }
        ok &= expect_log(log, "packet dropped", 0, label);
    }
    rig_free(&r);
    return ok ? 0 : 1;
}

/* A DBSN position belongs to an armed packet only. A confirmed first-try header with no blocks to follow (BF 0) arms
 * nothing, and a packet whose P_HEAD came from another sender kind (dmr_data_header_binds()) is dropped at that P_HEAD:
 * a stray CRC9-valid block with DBSN 3 after either is nothing's, so it logs no drop of its own and leaves the slot's
 * source and target. */
static int
test_unarmed_packet_has_no_positions(int disarm_by_p_head) {
    rig r = rig_new(0);
    const char* label = disarm_by_p_head ? "disarmed by P_HEAD" : "zero-BF header";
    // DPF 3, SAP 9 (a P_HEAD follows), to 42 from 24, F 1, FSN 1000; BF 0, or 2 (the P_HEAD and one data block).
    const uint8_t hdr[12] = {0x03, 0x90, 0, 0, 42, 0, 0, 24, (uint8_t)(disarm_by_p_head ? 0x82U : 0x80U), 0x08, 0, 0};
    static const uint8_t ext[12] = {0x5F, 0x58, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0, 0};
    static const uint8_t data[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    char log[16384];
    log_begin();
    header(&r, 0, hdr);
    companion c = companion_start(&r);
    if (disarm_by_p_head) {
        r.state->lastsynctype = DSD_SYNC_DMR_MS_DATA; // an MS-sourced burst: not the BS-sourced header's packet
        header(&r, 0, ext);
        r.state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
        companion_next(&r, &c);
    }
    // A zero-BF header arms no sequence or retry at all; a dropped packet is no longer armed or confirmed.
    const int unarmed = r.state->data_header_valid[0] == 0U && r.state->data_conf_data[0] == (uint8_t)!disarm_by_p_head
                        && r.state->data_dbsn_have[0] == (uint8_t)disarm_by_p_head && r.state->data_retry[0] == 0U;
    send_r12c(&r, 0, 3, data, BLOCK_GOOD);
    log_end(log, sizeof log);
    int ok = companion_finish(&r, &c, label);
    if (!unarmed || r.state->dmr_lrrp_source[0] != 24U || r.state->dmr_lrrp_target[0] != 42U) {
        DSD_FPRINTF(stderr, "\n%s: unarmed %d, source %llu, target %llu", label, unarmed,
                    (unsigned long long)r.state->dmr_lrrp_source[0], (unsigned long long)r.state->dmr_lrrp_target[0]);
        ok = 0;
    }
    ok &= expect_log(log, "Proprietary header not from its header's slot or reception; packet dropped;",
                     disarm_by_p_head, label);
    ok &= expect_log(log, "Data block", 0, label);
    ok &= expect_log(log, "Confirmed data block DBSN", 0, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* A retry's report is its own whatever the FSN says: an F 0 attempt of two blocks, the first failing its CRC9 and the
 * second passing, with FSN 0 (a first fragment). It is reported as a retry, never as a fragment, and no packet CRC32
 * is read: strict CRC publishes nothing, -F one row marked with the failed block. */
static int
test_retry_of_fragment_with_failed_block(int relaxed) {
    rig r = rig_new(relaxed);
    const char* label = relaxed ? "retry of a fragment -F" : "retry of a fragment strict";
    uint8_t hdr[12];
    char log[16384];
    static const uint8_t user[20] = {'F', 'I', 'R', 'S', 'T', ' ', 'R', 'E', 'S', 'E',
                                     'N', 'T', ' ', 'B', 'L', 'O', 'C', 'K', 'S', '.'};
    confirmed_header(hdr, 0, 2, 0);
    const uint64_t before = r.state->event_history_s[0].push_seq;
    const block_spec spec[2] = {{2, BLOCK_BAD_CRC9}, {4, BLOCK_GOOD}};
    log_begin();
    int ok = run_confirmed(&r, hdr, spec, 2, user, label);
    log_end(log, sizeof log);
    ok &= expect_ts1(&r, before, "DATA TGT: 42; SRC: 24; Confirmed Data Retry (F 0); Block CRC9 ERR;", relaxed, relaxed,
                     relaxed, 0, label);
    ok &= expect_log(log, "Confirmed Data Retry (F 0); Block CRC9 ERR;", 1, label);
    ok &= expect_log(log, "Fragment", 0, label);
    ok &= expect_log(log, "CRC32", 0, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* The diagnostics name the over-the-air slot the reception proves (dsd_receive_identity_current()), not the lane: on
 * the single-slot decoder an inbound (MS-sourced) burst names no slot, so no line for the packet names one; with TS2
 * proven on its one lane every line names Slot 2. A retry, and with -Z a fragment whose CRC32 fails (its CRC32 error
 * and payload dump lines too). */
static int
test_diagnostic_names_air_slot(void) {
    rig r = rig_new(0);
    const char* label = "air slot label";
    uint8_t retry_hdr[12];
    uint8_t fragment_hdr[12];
    char log[16384];
    static const uint8_t user[10] = {'M', 'I', 'D', 'D', 'L', 'E', ' ', 'B', 'L', 'K'};
    uint8_t bad_crc32[10];
    confirmed_payload(bad_crc32, 1);
    bad_crc32[9] ^= 0x01U;
    confirmed_header(retry_hdr, 0, 1, 8);
    confirmed_header(fragment_hdr, 1, 1, 0);
    r.opts->payload = 1;
    int ok = 1;

    static const struct {
        int sync;
        uint8_t mono;
        const char* prefix;
    } cases[2] = {
        {DSD_SYNC_DMR_MS_DATA, DSD_DMR_MONO_RX_PENDING, ""},
        {DSD_SYNC_DMR_BS_DATA_POS, DSD_DMR_MONO_RX_TS2, "Slot 2 - "},
    };

    for (size_t i = 0; i < 2; ++i) {
        r.state->lastsynctype = cases[i].sync;
        r.state->dmr_mono_rx_slot = cases[i].mono;
        log_begin();
        header(&r, 0, retry_hdr);
        send_r12c(&r, 0, 5, user, BLOCK_GOOD);
        header(&r, 0, fragment_hdr);
        send_r12c(&r, 0, 0, bad_crc32, BLOCK_GOOD);
        log_end(log, sizeof log);
        static const char* const lines[4] = {"Confirmed Data Retry (F 0)", "Fragment (FSN 0)",
                                             "Multi Block PDU Message CRC32 ERR", "Multi Block PDU Message\n"};
        for (size_t l = 0; l < 4; ++l) {
            char line[96];
            DSD_SNPRINTF(line, sizeof line, "\n %s%s", cases[i].prefix, lines[l]);
            ok &= expect_log(log, line, 1, label);
        }
        // Each of these lines carries only the air-slot prefix above, never the lane's "Slot 1" (the header banner, which
        // names the decoder lane, is not one of them).
        for (size_t l = 0; l < 4; ++l) {
            char lane_line[96];
            DSD_SNPRINTF(lane_line, sizeof lane_line, "Slot 1 - %s", lines[l]);
            ok &= expect_log(log, lane_line, 0, label);
        }
    }
    rig_free(&r);
    return ok ? 0 : 1;
}

/* An MBC header takes the slot from a confirmed packet's first try (TS 102 361-1 7.4.0): it ends the packet's DBSN
 * positions, retry and fragment marks with it. A stray CRC9-valid block with DBSN 3 afterwards is no DBSN mismatch
 * (it binds to no data header and is dropped as such), and the slot's source and target stay. */
static int
test_mbc_header_ends_confirmed_packet(int retry_fragment) {
    rig r = rig_new(0);
    const char* label = retry_fragment ? "MBC header after a retry of a fragment" : "MBC header after a data header";
    uint8_t hdr[12];
    // A first try (F 1, FSN 8), or a retry of a fragment (F 0, FSN 9), whose retry and fragment marks are then set.
    confirmed_header(hdr, retry_fragment ? 0 : 1, 2, retry_fragment ? 9 : 8);
    // An MBC header (LB 0, PF 0, a made-up CSBKO 0x38, FID 0) with its CRC-CCITT under the MBC header mask 0xAAAA.
    uint8_t mbc[12] = {0x38, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0, 0};
    uint8_t mbc_bits[96];
    unpack(mbc, mbc_bits, sizeof mbc);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(mbc_bits) ^ 0xAAAAU);
    mbc[10] = (uint8_t)(crc >> 8);
    mbc[11] = (uint8_t)crc;
    unpack(mbc, mbc_bits, sizeof mbc);
    static const uint8_t data[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    char log[16384];

    log_begin();
    header(&r, 0, hdr);
    const int marked = retry_fragment ? (r.state->data_retry[0] == 1U && r.state->data_fragment[0] == 1U
                                         && r.state->data_header_fsn[0] == 9U)
                                      : r.state->data_dbsn_have[0] == 1U;
    companion c = companion_start(&r);
    uint8_t info[196];
    at_slot(&r, 0);
    dmr_test_encode_bptc_196x96(mbc_bits, k_no_reserved, info);
    dmr_data_burst_handler(r.opts, r.state, info, 0x04, NULL);
    const int ended = marked && r.state->data_header_valid[0] == 1U && r.state->data_dbsn_have[0] == 0U
                      && r.state->data_retry[0] == 0U && r.state->data_fragment[0] == 0U
                      && r.state->data_header_fsn[0] == 0U;
    companion_next(&r, &c);
    send_r12c(&r, 0, 3, data, BLOCK_GOOD);
    log_end(log, sizeof log);
    int ok = companion_finish(&r, &c, label);
    if (!ended || r.state->dmr_lrrp_source[0] != 24U || r.state->dmr_lrrp_target[0] != 42U) {
        DSD_FPRINTF(stderr, "\n%s: ended %d, source %llu, target %llu", label, ended,
                    (unsigned long long)r.state->dmr_lrrp_source[0], (unsigned long long)r.state->dmr_lrrp_target[0]);
        ok = 0;
    }
    ok &= expect_log(log, "Confirmed data block DBSN", 0, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

/* A block that does not bind to its packet's header (here an MS-sourced burst on a BS-sourced packet) is not the
 * packet's, so its DBSN is no evidence either: the assembler drops the packet for the binding, not for a DBSN
 * mismatch, and the slot's source and target stay. */
static int
test_unbound_block_is_no_dbsn_evidence(void) {
    rig r = rig_new(0);
    const char* label = "unbound block";
    uint8_t hdr[12];
    confirmed_header(hdr, 1, 2, 8);
    uint8_t payload[20];
    confirmed_payload(payload, 2);
    char log[16384];

    log_begin();
    header(&r, 0, hdr);
    companion c = companion_start(&r);
    send_r12c(&r, 0, 0, payload, BLOCK_GOOD);
    companion_next(&r, &c);
    r.state->lastsynctype = DSD_SYNC_DMR_MS_DATA;
    send_r12c(&r, 0, 5, payload + 10, BLOCK_GOOD);
    r.state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    log_end(log, sizeof log);
    int ok = companion_finish(&r, &c, label);
    if (r.state->dmr_lrrp_source[0] != 24U || r.state->dmr_lrrp_target[0] != 42U) {
        DSD_FPRINTF(stderr, "\n%s: source %llu, target %llu", label, (unsigned long long)r.state->dmr_lrrp_source[0],
                    (unsigned long long)r.state->dmr_lrrp_target[0]);
        ok = 0;
    }
    ok &= expect_log(log, "Confirmed data block DBSN", 0, label);
    ok &= expect_log(log, "Data block not from its header's slot or reception; packet dropped;", 1, label);
    rig_free(&r);
    return ok ? 0 : 1;
}

int
main(void) {
    InitAllFecFunction();
    assert(dmr_test_check_reference_burst());
    int failures = 0;

    struct {
        const char* name;
        int (*fn)(int);
        int relaxed;
    } cases[] = {
        {"verified DBSN gap dropped, strict", test_verified_gap_dropped, 0},
        {"verified DBSN gap dropped, -F", test_verified_gap_dropped, 1},
        {"late block has no position, strict", test_late_block_has_no_position, 0},
        {"late block has no position, -F", test_late_block_has_no_position, 1},
        {"block before the announced P_HEAD has no position", test_refused_block_has_no_position, 0},
        {"block of another data type has no position", test_refused_block_has_no_position, 1},
        {"good/failed/good completes, strict suppresses", test_failed_block_keeps_position, 0},
        {"good/failed/good completes, -F marks", test_failed_block_keeps_position, 1},
        {"failed first block seeds nothing, strict", test_failed_first_block_seeds_nothing, 0},
        {"failed first block seeds nothing, -F", test_failed_first_block_seeds_nothing, 1},
        {"lone retry block reported, strict", test_lone_retry_block_reported, 0},
        {"lone retry block reported, -F", test_lone_retry_block_reported, 1},
        {"confirmed fragment reported, strict", test_confirmed_fragment_reported, 0},
        {"confirmed fragment reported, -F", test_confirmed_fragment_reported, 1},
        {"short data retry reported, strict", test_short_data_retry_reported, 0},
        {"short data retry reported, -F", test_short_data_retry_reported, 1},
        {"P_HEAD takes no data position, strict", test_proprietary_header_takes_no_position, 0},
        {"P_HEAD takes no data position, -F", test_proprietary_header_takes_no_position, 1},
        {"short data without SARQ, strict", test_short_data_without_sarq, 0},
        {"short data without SARQ, -F", test_short_data_without_sarq, 1},
        {"zero-BF header arms no positions", test_unarmed_packet_has_no_positions, 0},
        {"disarmed packet has no positions", test_unarmed_packet_has_no_positions, 1},
        {"retry of a fragment with a failed block, strict", test_retry_of_fragment_with_failed_block, 0},
        {"retry of a fragment with a failed block, -F", test_retry_of_fragment_with_failed_block, 1},
        {"MBC header ends the confirmed packet", test_mbc_header_ends_confirmed_packet, 0},
        {"MBC header ends a retry of a fragment", test_mbc_header_ends_confirmed_packet, 1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        const int rc = cases[i].fn(cases[i].relaxed);
        DSD_FPRINTF(stderr, "\n[%s] %s\n", rc == 0 ? "PASS" : "FAIL", cases[i].name);
        failures += rc;
    }

    struct {
        const char* name;
        int (*fn)(void);
    } single[] = {
        {"RAS block is no DBSN evidence, -F", test_ras_block_is_no_evidence},
        {"unconfirmed FSN ignored", test_unconfirmed_fsn_ignored},
        {"SP_HEAD arms no sequence or retry", test_status_header_arms_nothing},
        {"diagnostics name the air slot", test_diagnostic_names_air_slot},
        {"unbound block is no DBSN evidence", test_unbound_block_is_no_dbsn_evidence},
    };

    for (size_t i = 0; i < sizeof single / sizeof single[0]; ++i) {
        const int rc = single[i].fn();
        DSD_FPRINTF(stderr, "\n[%s] %s\n", rc == 0 ? "PASS" : "FAIL", single[i].name);
        failures += rc;
    }

    if (failures == 0) {
        puts("DMR_CONFIRMED_DATA: PASS");
    }
    return failures == 0 ? 0 : 1;
}
