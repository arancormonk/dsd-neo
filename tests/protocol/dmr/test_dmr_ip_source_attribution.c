// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/*
 * Which radio a position report carried in a DMR IPv4 packet (SAP 4) is credited to. The IPv4 source names one only
 * when the data header the packet was assembled under corroborates it as DLL-derived (TS 102 361-3 5.1.1): the
 * header's own check passed, its source (as the active address layout decodes it) is an ordinary unit ID (TS 102 361-1
 * table A.1), the source address is Class A, and the address's low 24 bits equal that source. Otherwise, and always
 * inside an ICMP quotation, a position that qualifies for admission is admitted anonymous: no source, target or group in
 * the feed, the -L row, the notice or the live slot strings. A packet whose checks failed gives no position either way.
 * Every packet goes through the real data header and block assembler.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/unit_activity.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/protocol/pdu.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int g_failures;

static void
expect_true(int cond, const char* tag, const char* what) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s: %s\n", tag, what);
        g_failures++;
    }
}

#define EXPECT(tag, cond) expect_true((cond), (tag), #cond)

/* The IDs in these tests are made up. The radio the IPv4 source names: 12.1.226.64, low 24 bits 123456. */
enum {
    RADIO = 123456U,
    OTHER_RADIO = 654321U,
    TARGET = 222U,
    CALL_SOURCE = 777U,
    CALL_TARGET = 1201U,
};

/* The position reports a DMR IPv4 packet carries: LRRP on UDP 4001, LIP on UDP 5017, LRRP on a port configured as an
 * LRRP port (--lrrp-extra-port) and LRRP on UDP 49198. */
enum { REPORT_LRRP, REPORT_LIP, REPORT_LRRP_EXTRA_PORT, REPORT_LRRP_49198, REPORT_KINDS };

enum { EXTRA_LRRP_PORT = 4100U };

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    char path[DSD_TEST_PATH_MAX];
} fixture;

static int
fixture_open(fixture* f) {
    DSD_MEMSET(f, 0, sizeof(*f));
    // The -L file first, before anything is allocated.
    const int fd = dsd_test_mkstemp(f->path, sizeof f->path, "dmr_ip_source");
    if (fd < 0) {
        f->path[0] = '\0'; // no file of this fixture's to remove: the buffer may name another's
        return 0;
    }
    if (dsd_close(fd) != 0) {
        return 0;
    }
    f->opts = calloc(1, sizeof(*f->opts));
    f->state = calloc(1, sizeof(*f->state));
    if (f->opts == NULL || f->state == NULL) {
        return 0;
    }
    f->state->event_history_s = calloc(2, sizeof(*f->state->event_history_s));
    if (f->state->event_history_s == NULL) {
        return 0;
    }
    f->state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    f->opts->aggressive_framesync = 1;
    f->opts->lrrp_file_output = 1;
    DSD_SNPRINTF(f->opts->lrrp_out_file, sizeof f->opts->lrrp_out_file, "%s", f->path);
    f->opts->lrrp_extra_ports[0] = EXTRA_LRRP_PORT;
    f->opts->lrrp_extra_port_count = 1;
    return dsd_position_feed_start(f->state) == 0;
}

/* Frees whatever fixture_open() got to, a partial fixture included. */
static void
fixture_close(fixture* f) {
    if (f->state != NULL) {
        dsd_state_ext_free_all(f->state);
        free(f->state->event_history_s);
    }
    if (f->path[0] != '\0') {
        (void)dsd_remove_file(f->path);
    }
    free(f->state);
    free(f->opts);
}

/* fixture_open(), or a recorded failure with everything it got to freed: the case is then skipped. */
static int
fixture_ready(fixture* f, const char* tag) {
    if (fixture_open(f)) {
        return 1;
    }
    expect_true(0, tag, "fixture setup");
    fixture_close(f);
    return 0;
}

/* The -L file's rows, and the source column of the last one in @p source (9 octets). */
static int
location_rows(const fixture* f, char* source) {
    source[0] = '\0';
    FILE* file = dsd_fopen_private(f->path, "rb");
    if (file == NULL) {
        return -1;
    }
    int rows = 0;
    char line[512];
    while (fgets(line, sizeof line, file) != NULL) {
        rows++;
        const char* tab = strchr(line, '\t');
        tab = (tab != NULL) ? strchr(tab + 1, '\t') : NULL;
        if (tab != NULL) {
            DSD_SNPRINTF(source, 9, "%.8s", tab + 1);
        }
    }
    (void)fclose(file);
    return rows;
}

static void
put24(uint8_t* out, uint32_t value) {
    out[0] = (uint8_t)(value >> 16);
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)value;
}

/* An IPv4/UDP datagram from @p src to 13.0.0.222, both UDP ports @p port, carrying @p payload. Returns its length. */
static size_t
build_udp(uint8_t* out, const uint8_t src[4], uint16_t port, const uint8_t* payload, size_t payload_len) {
    const size_t len = 28U + payload_len;
    DSD_MEMSET(out, 0, len);
    out[0] = 0x45;
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    out[8] = 64;
    out[9] = 17;
    DSD_MEMCPY(out + 12, src, 4);
    out[16] = 13;
    put24(out + 17, TARGET);
    out[20] = out[22] = (uint8_t)(port >> 8);
    out[21] = out[23] = (uint8_t)port;
    out[24] = (uint8_t)((8U + payload_len) >> 8);
    out[25] = (uint8_t)(8U + payload_len);
    DSD_MEMCPY(out + 28, payload, payload_len);
    return len;
}

/* An LRRP Immediate Location Response with a 2D point at 11.25 N, 45 E. */
static const uint8_t k_lrrp[] = {0x07, 0x09, 0x66, 0x10, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00};

/* A LIP short location report at 22.5 S, 45 W (TS 102 361-4 / TS 100 392-18-1 field layout). */
static void
lip_report(uint8_t out[10]) {
    static const struct {
        unsigned at;
        unsigned width;
        uint32_t value;
    } fields[] = {{2, 2, 1},          {4, 1, 1},  {5, 24, 0xC00000}, {29, 1, 1},
                  {30, 23, 0x600000}, {53, 3, 1}, {56, 7, 20},       {68, 8, 32}};

    uint8_t bits[80] = {0};
    for (size_t f = 0; f < sizeof fields / sizeof fields[0]; f++) {
        for (unsigned i = 0; i < fields[f].width; i++) {
            bits[fields[f].at + i] = (uint8_t)((fields[f].value >> (fields[f].width - i - 1U)) & 1U);
        }
    }
    DSD_MEMSET(out, 0, 10);
    for (size_t i = 0; i < sizeof bits; i++) {
        out[i / 8U] |= (uint8_t)(bits[i] << (7U - i % 8U));
    }
}

static const char* const k_report_names[REPORT_KINDS] = {"LRRP", "LIP", "LRRP (extra port)", "LRRP (UDP 49198)"};

/* A position datagram of @p kind from @p src. */
static size_t
build_report(uint8_t* out, const uint8_t src[4], int kind) {
    if (kind == REPORT_LIP) {
        uint8_t report[10];
        lip_report(report);
        return build_udp(out, src, 5017U, report, sizeof report);
    }
    const uint16_t port =
        kind == REPORT_LRRP_EXTRA_PORT ? EXTRA_LRRP_PORT : (kind == REPORT_LRRP_49198 ? 49198U : 4001U);
    return build_udp(out, src, port, k_lrrp, sizeof k_lrrp);
}

/* The latitude, x 1e7, of the report build_report() makes. */
static int32_t
report_lat(int kind) {
    return kind == REPORT_LIP ? -225000000 : 112500000;
}

static void
unpack(const uint8_t* bytes, uint8_t* bits, size_t count) {
    for (size_t i = 0; i < count * 8U; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8U] >> (7U - i % 8U)) & 1U);
    }
}

/* The packet CRC32 over all but the last four of @p count octets, into those four (TS 102 361-1 B.3.12). */
static void
crc32(uint8_t* bytes, size_t count) {
    uint8_t bits[8 * 120];
    for (size_t i = 0; i < count * 8U && i < sizeof bits; ++i) {
        bits[i] = (uint8_t)((bytes[(i / 8U) ^ 1U] >> (7U - i % 8U)) & 1U);
    }
    const uint32_t crc = ComputeCrc32Bit(bits, (uint32_t)(count * 8U - 32U));
    for (size_t i = 0; i < 4; ++i) {
        bytes[count - 4 + i] = (uint8_t)(crc >> (24U - i * 8U));
    }
}

/* How one packet is sent: its header's source octets (bytes 5-7, read under the active address layout), whether the
 * header's and the packet's own checks pass (a failure reaches the payload only under -F), and whether the header
 * addresses TARGET as a group (G/I set). */
typedef struct {
    uint32_t header_source;
    int header_ok;
    int packet_ok;
    int group;
} packet_spec;

/* One unconfirmed (DPF 2) SAP 4 packet carrying @p datagram, through dmr_dheader() and rate-1/2 blocks, one physical
 * burst (288 symbols) apart on slot 0. */
static void
send_packet(fixture* f, const uint8_t* datagram, size_t len, const packet_spec* spec) {
    uint8_t pdu[120] = {0};
    const size_t blocks = (len + 4U + 11U) / 12U;
    const size_t poc = blocks * 12U - 4U - len;
    if (blocks * 12U > sizeof pdu) {
        g_failures++;
        return;
    }
    DSD_MEMCPY(pdu, datagram, len);
    crc32(pdu, blocks * 12U);
    pdu[blocks * 12U - 1U] ^= (uint8_t)(spec->packet_ok ? 0U : 1U);
    uint8_t hdr[12] = {(uint8_t)((spec->group ? 0x80U : 0U) | 0x02U | ((poc & 0x10U) ? 0x10U : 0U)),
                       (uint8_t)(0x40U | (poc & 0x0FU))};
    put24(hdr + 2, TARGET);
    put24(hdr + 5, spec->header_source);
    hdr[8] = (uint8_t)(0x80U | blocks);
    uint8_t bits[96];
    unpack(hdr, bits, sizeof hdr);
    f->state->currentslot = 0;
    f->state->symbol_clock += 288U;
    dmr_dheader(f->opts, f->state, hdr, bits, spec->header_ok ? 1U : 0U, 0);
    for (size_t b = 0; b < blocks; ++b) {
        f->state->symbol_clock += 288U;
        dmr_block_assembler(f->opts, f->state, pdu + b * 12U, 12, 0x07, 1);
    }
}

/* send_packet() with its console output in @p out. */
static void
send_packet_captured(fixture* f, const uint8_t* datagram, size_t len, const packet_spec* spec, char* out, size_t cap) {
    out[0] = '\0';
    dsd_test_capture_stderr capture;
    if (dsd_test_capture_stderr_begin(&capture, "dmr_ip_source_console") != 0) {
        g_failures++;
        return;
    }
    send_packet(f, datagram, len, spec);
    dsd_test_capture_stderr_end(&capture);
    if (dsd_test_capture_stderr_read(&capture, out, cap) != 0) {
        g_failures++;
    }
}

/* The feed's records since the fixture opened: 1 and a copy in @p rec when there is exactly one. */
static int
one_record(const fixture* f, dsd_position_fix* rec) {
    dsd_position_fix recs[4];
    dsd_position_feed_meta meta;
    const int n = dsd_position_feed_copy_since(f->state, 0U, recs, 4U, &meta);
    if (n == 1) {
        *rec = recs[0];
    }
    return n == 1;
}

static const Event_History*
notice_row(const fixture* f, int row) {
    return &f->state->event_history_s[0].Event_History_Items[row];
}

/* The position the last packet gave, credited to @p source (0: anonymous) everywhere it went: the feed, the -L row and
 * the notice row @p row; an anonymous one with no target or group qualifier and no radio in its notice text. */
static void
expect_position(const fixture* f, const char* tag, int kind, uint32_t source, int row) {
    dsd_position_fix rec;
    const int one = one_record(f, &rec);
    EXPECT(tag, one);
    if (!one) {
        return;
    }
    EXPECT(tag, rec.lat_e7 == report_lat(kind) && rec.kind == (kind == REPORT_LIP ? DSD_POS_LIP : DSD_POS_DMR_LRRP));
    EXPECT(tag, rec.source_id == source);
    char want[16];
    DSD_SNPRINTF(want, sizeof want, "%08u", (unsigned)source);
    char got[16];
    EXPECT(tag, location_rows(f, got) == 1 && strcmp(got, want) == 0);
    const Event_History* notice = notice_row(f, row);
    EXPECT(tag, notice->pos.valid == 1U && notice->pos.lat_e7 == report_lat(kind));
    EXPECT(tag, notice->source_id == source);
    if (source != 0U) {
        EXPECT(tag, rec.target_id == TARGET && (rec.flags & DSD_POS_FLAG_SOURCE_UNVERIFIED) == 0U);
        DSD_SNPRINTF(want, sizeof want, "SRC: %u;", (unsigned)source);
        EXPECT(tag, strstr(notice->event_string, want) != NULL);
        return;
    }
    EXPECT(tag, rec.target_id == 0U && (rec.flags & DSD_POS_FLAG_SOURCE_UNVERIFIED) != 0U);
    EXPECT(tag, (rec.flags & DSD_POS_FLAG_TARGET_GROUP) == 0U);
    EXPECT(tag, notice->target_id == 0U);
    EXPECT(tag, strstr(notice->event_string, "SRC") == NULL && strstr(notice->event_string, "123456") == NULL);
    EXPECT(tag, strstr(notice->event_string, "654321") == NULL);
    if (strstr(notice->event_string, "SRC") != NULL) {
        DSD_FPRINTF(stderr, "%s: notice '%s'\n", tag, notice->event_string);
    }
}

static void
expect_no_position(const fixture* f, const char* tag) {
    dsd_position_fix recs[2];
    dsd_position_feed_meta meta;
    char got[16];
    EXPECT(tag, dsd_position_feed_copy_since(f->state, 0U, recs, 2U, &meta) == 0);
    EXPECT(tag, location_rows(f, got) == 0);
    EXPECT(tag, notice_row(f, 1)->pos.valid == 0U && notice_row(f, 1)->gps_s[0] == '\0');
}

static const uint8_t k_radio_ip[4] = {12, 1, 226, 64}; // low 24 bits: RADIO
static const char k_earlier_gps[] = "GPS: earlier fix";

/* A clean packet whose IPv4 source the header corroborates names the radio; the same bytes under another header's
 * source are admitted anonymous (history, -L, live slot), with both values on the console; and the same mismatched
 * bytes whose header or packet check failed (accepted under -F) give no position at all. */
static void
test_match_mismatch_and_failed(int kind) {
    const char* what = k_report_names[kind];
    uint8_t datagram[64];
    const size_t len = build_report(datagram, k_radio_ip, kind);
    char tag[96];
    fixture f;

    DSD_SNPRINTF(tag, sizeof tag, "%s matched source", what);
    if (!fixture_ready(&f, tag)) {
        return;
    }
    const packet_spec match = {RADIO, 1, 1, 0};
    char out[8192];
    send_packet_captured(&f, datagram, len, &match, out, sizeof out);
    expect_position(&f, tag, kind, RADIO, 1);
    EXPECT(tag, kind != REPORT_LIP || strstr(out, "Src: 123456;") != NULL);
    fixture_close(&f);

    DSD_SNPRINTF(tag, sizeof tag, "%s mismatched source", what);
    if (!fixture_ready(&f, tag)) {
        return;
    }
    DSD_SNPRINTF(f.state->dmr_embedded_gps[0], sizeof f.state->dmr_embedded_gps[0], "%s", k_earlier_gps);
    const packet_spec mismatch = {OTHER_RADIO, 1, 1, 0};
    send_packet_captured(&f, datagram, len, &mismatch, out, sizeof out);
    expect_position(&f, tag, kind, 0U, 1);
    // Both IDs in the one diagnostic that says why; the report's own line beside the coordinates names no radio.
    EXPECT(tag, strstr(out, "IP SRC(24): 123456; Header SRC: 654321;") != NULL);
    EXPECT(tag, kind != REPORT_LIP || strstr(out, "Src: anonymous;") != NULL);
    EXPECT(tag, strstr(out, "Src: 123456") == NULL && strstr(out, "Src: 654321") == NULL);
    // The live slot strings: no anonymous position beside the slot call's labels, the earlier display kept.
    EXPECT(tag, f.state->dmr_lrrp_gps[0][0] == '\0');
    EXPECT(tag, strcmp(f.state->dmr_embedded_gps[0], k_earlier_gps) == 0);
    fixture_close(&f);

    for (int failed = 0; failed < 2; failed++) {
        DSD_SNPRINTF(tag, sizeof tag, "%s mismatched source, %s check failed under -F", what,
                     failed ? "header" : "packet");
        if (!fixture_ready(&f, tag)) {
            continue;
        }
        f.opts->dmr_crc_relaxed_default = 1;
        const packet_spec bad = {OTHER_RADIO, failed ? 0 : 1, failed ? 1 : 0, 0};
        send_packet_captured(&f, datagram, len, &bad, out, sizeof out);
        expect_no_position(&f, tag);
        fixture_close(&f);
    }
}

/* Sources the header matches but that name no radio: a DLL-neutral 192.168.x address (not Class A), a Tier III gateway
 * identity (IPI, FFFEC3), a system gateway (FFFEE0) and the first reserved ID (FFFCE0); the last unit ID (FFFCDF) is
 * credited. */
static void
test_eligible_sources(int kind) {
    static const struct {
        uint8_t ip[4];
        int credited;
        const char* tag;
    } cases[] = {
        {{192, 168, 3, 231}, 0, "DLL-neutral 192.168.3.231"}, {{10, 255, 254, 195}, 0, "IPI source 10.255.254.195"},
        {{10, 255, 254, 224}, 0, "system gateway FFFEE0"},    {{10, 255, 252, 224}, 0, "first reserved ID FFFCE0"},
        {{10, 255, 252, 223}, 1, "last unit ID FFFCDF"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "%s %s", k_report_names[kind], cases[i].tag);
        uint8_t datagram[64];
        const size_t len = build_report(datagram, cases[i].ip, kind);
        const uint32_t low24 = ((uint32_t)cases[i].ip[1] << 16) | ((uint32_t)cases[i].ip[2] << 8) | cases[i].ip[3];
        fixture f;
        if (!fixture_ready(&f, tag)) {
            continue;
        }
        const packet_spec spec = {low24, 1, 1, 0};
        send_packet(&f, datagram, len, &spec);
        expect_position(&f, tag, kind, cases[i].credited ? low24 : 0U, 1);
        fixture_close(&f);
    }
}

/* Capacity Plus addresses are 16 bits: the header's octets AB 12 34 decode to source 0x1234. The whole low 24 bits of
 * the IPv4 source are compared with it, never truncated: 12.0.18.52 matches, 12.1.18.52 does not; and under the
 * standard layout (source 0xAB1234) 12.0.18.52 does not either. */
static void
test_capacity_plus_layout(void) {
    static const struct {
        int cap_plus;
        uint8_t ip[4];
        uint32_t credited;
        const char* tag;
    } cases[] = {
        {1, {12, 0, 18, 52}, 0x1234U, "Capacity Plus 12.0.18.52"},
        {1, {12, 1, 18, 52}, 0U, "Capacity Plus 12.1.18.52"},
        {0, {12, 0, 18, 52}, 0U, "standard layout 12.0.18.52"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t datagram[64];
        const size_t len = build_report(datagram, cases[i].ip, REPORT_LRRP);
        fixture f;
        if (!fixture_ready(&f, cases[i].tag)) {
            continue;
        }
        if (cases[i].cap_plus) {
            dsd_rxid_note_dmr_site(f.state, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS, 0, 0U, 3U, 0U, NULL);
        }
        const packet_spec spec = {0xAB1234U, 1, 1, 0};
        send_packet(&f, datagram, len, &spec);
        expect_position(&f, cases[i].tag, REPORT_LRRP, cases[i].credited, 1);
        fixture_close(&f);
    }
}

/* An active call naming another radio, its epoch open (as the voice burst's sync leaves it). */
static int
seed_active_call(fixture* f) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_source_id = CALL_SOURCE,
        .ota_target_id = CALL_TARGET,
    };
    if (dsd_call_state_observe(f->state, &observation, DSD_CALL_BOUNDARY_BEGIN) < 0) {
        return 0;
    }
    dsd_event_sync_slot(f->opts, f->state, 0U);
    return 1;
}

/* A report quoted in an ICMP error message is anonymous even when its source is the outer packet's own, header and
 * all: the link sender returned it, it did not report from there. During another radio's named call, with a GPS string
 * already on the slot, the quoted fix stays out of the live slot strings and the call's row; the ICMP message keeps its
 * own notice, under its sender. */
static void
test_quoted_report(int kind) {
    char tag[96];
    DSD_SNPRINTF(tag, sizeof tag, "%s quoted from the outer sender", k_report_names[kind]);
    uint8_t quoted[64];
    const size_t quoted_len = build_report(quoted, k_radio_ip, kind);
    uint8_t packet[96] = {0};
    const size_t len = 28U + quoted_len;
    packet[0] = 0x45;
    packet[3] = (uint8_t)len;
    packet[8] = 64;
    packet[9] = 1;
    DSD_MEMCPY(packet + 12, k_radio_ip, 4);
    packet[16] = 13;
    put24(packet + 17, TARGET);
    packet[20] = 3;
    packet[21] = 3; // Destination unreachable, port unreachable.
    DSD_MEMCPY(packet + 28, quoted, quoted_len);

    fixture f;
    if (!fixture_ready(&f, tag)) {
        return;
    }
    EXPECT(tag, seed_active_call(&f));
    DSD_SNPRINTF(f.state->dmr_embedded_gps[0], sizeof f.state->dmr_embedded_gps[0], "%s", k_earlier_gps);
    const Event_History* active = notice_row(&f, 0);
    char active_gps[sizeof active->gps_s];
    DSD_SNPRINTF(active_gps, sizeof active_gps, "%s", active->gps_s);
    const packet_spec spec = {RADIO, 1, 1, 0};
    send_packet(&f, packet, len, &spec);

    expect_position(&f, tag, kind, 0U, 2);
    const Event_History* outer = notice_row(&f, 1);
    EXPECT(tag, outer->source_id == RADIO && outer->pos.valid == 0U && outer->gps_s[0] == '\0');
    EXPECT(tag, strstr(outer->event_string, "ICMP Type: 3; Code: 3;") != NULL);
    EXPECT(tag, strstr(outer->event_string, "LIP") == NULL && strstr(outer->event_string, "LRRP") == NULL);
    // Neither live slot string shows the quoted fix: the slot's earlier GPS string is back, the ICMP summary has none.
    EXPECT(tag, strcmp(f.state->dmr_embedded_gps[0], k_earlier_gps) == 0);
    EXPECT(tag, strstr(f.state->dmr_lrrp_gps[0], "ICMP") != NULL);
    EXPECT(tag, strstr(f.state->dmr_lrrp_gps[0], "22.5") == NULL && strstr(f.state->dmr_lrrp_gps[0], "11.25") == NULL);
    EXPECT(tag, strcmp(active->gps_s, active_gps) == 0 && active->pos.valid == 0U);
    fixture_close(&f);
}

/* The data header addresses TARGET as a group: a credited report keeps the target and its group qualifier, an
 * anonymous one loses both. */
static void
test_group_addressing(int kind) {
    for (int matched = 1; matched >= 0; matched--) {
        char tag[96];
        DSD_SNPRINTF(tag, sizeof tag, "%s to a group, %s source", k_report_names[kind],
                     matched ? "matched" : "mismatched");
        uint8_t datagram[64];
        const size_t len = build_report(datagram, k_radio_ip, kind);
        datagram[16] = 225; // a DLL-derived group's Class D destination, 225.0.0.222 (TS 102 361-3 5.1.1)
        fixture f;
        if (!fixture_ready(&f, tag)) {
            continue;
        }
        const packet_spec spec = {matched ? RADIO : OTHER_RADIO, 1, 1, 1};
        send_packet(&f, datagram, len, &spec);
        expect_position(&f, tag, kind, matched ? RADIO : 0U, 1);
        dsd_position_fix rec;
        if (one_record(&f, &rec)) {
            const int grouped = (rec.flags & DSD_POS_FLAG_TARGET_GROUP) != 0U;
            EXPECT(tag, rec.target_id == (matched ? TARGET : 0U) && grouped == matched);
        }
        fixture_close(&f);
    }
}

/* An LRRP response with a timestamp and no position, clean, under a header naming another source: its time prints
 * without -Z. The packet's checks decide what of a report prints; the source decides only whom it is credited to. */
static void
test_time_only_response(void) {
    const char* tag = "LRRP time-only response, mismatched source";
    // Immediate Location Response: a timestamp token (0x34) for 2026-01-02 03:04:05 UTC, nothing else.
    static const uint8_t doc[] = {0x07, 0x06, 0x34, 0x1F, 0xA8, 0x44, 0x31, 0x05};
    uint8_t datagram[64];
    const size_t len = build_udp(datagram, k_radio_ip, 4001U, doc, sizeof doc);
    fixture f;
    if (!fixture_ready(&f, tag)) {
        return;
    }
    const packet_spec spec = {OTHER_RADIO, 1, 1, 0};
    char out[8192];
    send_packet_captured(&f, datagram, len, &spec, out, sizeof out);
    EXPECT(tag, strstr(out, "LRRP Time: 2026.01.02 03:04:05") != NULL);
    expect_no_position(&f, tag);
    fixture_close(&f);
}

/* A binary UDT NMEA report whose caller says no check tied the UDT's source to the reporter
 * (dsd_gps_address::source_unverified) is anonymous: no source, target or group qualifier, -L source 0. The same
 * report without the flag keeps all three. */
static void
test_udt_nmea_source_unverified(void) {
    uint8_t nmea[192] = {0};

    static const struct {
        unsigned at;
        unsigned width;
        uint32_t value;
    } fields[] = {{3, 1, 1}, {11, 7, 22}, {18, 6, 30}, {38, 8, 45}, {66, 5, 11}, {71, 6, 22}, {77, 6, 33}};

    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        for (unsigned b = 0; b < fields[i].width; b++) {
            nmea[fields[i].at + b] = (uint8_t)((fields[i].value >> (fields[i].width - b - 1U)) & 1U);
        }
    }
    for (int unverified = 0; unverified < 2; unverified++) {
        const char* tag = unverified ? "UDT NMEA, source unverified" : "UDT NMEA, source checked";
        fixture f;
        if (!fixture_ready(&f, tag)) {
            continue;
        }
        const dsd_gps_address addr = {
            .source_id = RADIO,
            .target_id = TARGET,
            .target_group = 1U,
            .source_unverified = (uint8_t)unverified,
        };
        nmea_iec_61162_1(f.opts, f.state, nmea, NMEA_UDT_LONG_BITS, &addr, 2);
        dsd_position_fix rec;
        const int one = one_record(&f, &rec);
        EXPECT(tag, one && rec.kind == DSD_POS_NMEA);
        if (one) {
            const int grouped = (rec.flags & DSD_POS_FLAG_TARGET_GROUP) != 0U;
            const int anonymous = (rec.flags & DSD_POS_FLAG_SOURCE_UNVERIFIED) != 0U;
            EXPECT(tag, rec.source_id == (unverified ? 0U : RADIO) && rec.target_id == (unverified ? 0U : TARGET));
            EXPECT(tag, grouped == !unverified && anonymous == unverified);
        }
        char got[16];
        EXPECT(tag, location_rows(&f, got) == 1 && strcmp(got, unverified ? "00000000" : "00123456") == 0);
        fixture_close(&f);
    }
}

/* DMR IPv4 data decoded with no bound data header (decode_ip_pdu() itself) is never credited to a radio, even when the
 * slot still holds a matching source from an earlier header: its clean position is admitted anonymous. */
static void
test_dmr_without_header(void) {
    const char* tag = "DMR IPv4 LRRP without a bound header";
    uint8_t datagram[64];
    const size_t len = build_report(datagram, k_radio_ip, REPORT_LRRP);
    fixture f;
    if (!fixture_ready(&f, tag)) {
        return;
    }
    f.state->dmr_lrrp_source[0] = RADIO; // a stale header source that matches the IPv4 source
    EXPECT(tag, decode_ip_pdu(f.opts, f.state, (uint16_t)len, datagram) == 1);
    expect_position(&f, tag, REPORT_LRRP, 0U, 1);
    fixture_close(&f);
}

/* P25 packet data shares the IPv4 decoder and keeps its own rules: a P25 LRRP report from a 192.168.x address is
 * credited to the address's low 24 bits as before. */
static void
test_p25_unchanged(void) {
    const char* tag = "P25 IPv4 LRRP";
    static const uint8_t p25_ip[4] = {192, 168, 0, 111};
    uint8_t datagram[64];
    const size_t len = build_report(datagram, p25_ip, REPORT_LRRP);
    fixture f;
    if (!fixture_ready(&f, tag)) {
        return;
    }
    f.state->lastsynctype = DSD_SYNC_P25P1_POS;
    EXPECT(tag, decode_ip_pdu(f.opts, f.state, (uint16_t)len, datagram) == 1);
    expect_position(&f, tag, REPORT_LRRP, 0xA8006FU, 1);
    fixture_close(&f);
}

/* ARS registration activity keeps naming the IPv4 source, whatever the header says. */
static void
test_ars_registration_unchanged(void) {
    const char* tag = "DMR IPv4 ARS registration";
    // MOTOTRBO ARS 2.3.1: an initial device registration of radio 11.
    static const uint8_t reg[] = {0x00U, 0x07U, 0xF0U, 0x20U, 0x02U, 0x31U, 0x31U, 0x00U, 0x00U};
    uint8_t datagram[64];
    const size_t len = build_udp(datagram, k_radio_ip, 4005U, reg, sizeof reg);
    fixture f;
    if (!fixture_ready(&f, tag)) {
        return;
    }
    const packet_spec spec = {OTHER_RADIO, 1, 1, 0};
    send_packet(&f, datagram, len, &spec);
    EXPECT(tag, strstr(notice_row(&f, 1)->event_string, "ARS SRC: 123456;") != NULL);
    EXPECT(tag, notice_row(&f, 1)->source_id == RADIO);
    dsd_unit_activity rows[4];
    dsd_unit_activity_read_meta meta;
    const int n = dsd_unit_activity_read(f.state, 0U, 0U, rows, 4, &meta);
    EXPECT(tag, n == 1 && rows[0].kind == DSD_UA_REGISTRATION && rows[0].subject.id == RADIO);
    fixture_close(&f);
}

int
main(void) {
    for (int kind = 0; kind < REPORT_KINDS; kind++) {
        test_match_mismatch_and_failed(kind);
        test_quoted_report(kind);
    }
    test_eligible_sources(REPORT_LRRP);
    test_eligible_sources(REPORT_LIP);
    test_group_addressing(REPORT_LRRP);
    test_group_addressing(REPORT_LIP);
    test_time_only_response();
    test_udt_nmea_source_unverified();
    test_capacity_plus_layout();
    test_dmr_without_header();
    test_p25_unchanged();
    test_ars_registration_unchanged();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "DMR_IP_SOURCE_ATTRIBUTION: %d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "DMR_IP_SOURCE_ATTRIBUTION: PASS\n");
    return 0;
}
