// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Parity: DMR embedded GPS Position Error (ETSI TS 102 361-2 7.2.15) matches SDRTrunk.
 * - 0..5: less than 2*10^n meters
 * - 6:    more than 200 kilometers
 * - 7:    unknown
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/position_attribution.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/runtime/unicode.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static int g_watchdog_calls;
static uint32_t g_watchdog_src;
static uint32_t g_watchdog_dst;
static uint8_t g_watchdog_slot;
static char g_watchdog_data[128];
static char g_watchdog_gps[256];

// Minimal stubs for direct link with dsd_gps.c
const char*
dsd_degrees_glyph(void) {
    return "";
}

int
dsd_format_local_datetime(time_t timestamp, dsd_local_datetime_format format, char* out, size_t out_size) {
    (void)timestamp;
    const char* value;
    switch (format) {
        case DSD_LOCAL_DATETIME_TIME_COMPACT: value = "000000"; break;
        case DSD_LOCAL_DATETIME_TIME_COLON: value = "00:00:00"; break;
        case DSD_LOCAL_DATETIME_DATE_COMPACT: value = "00000000"; break;
        case DSD_LOCAL_DATETIME_DATE_SLASH: value = "0000/00/00"; break;
        case DSD_LOCAL_DATETIME_DATE_HYPHEN: value = "0000-00-00"; break;
        default: value = ""; break;
    }
    DSD_SNPRINTF(out, out_size, "%s", value);
    return 1;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    (void)opts;
    (void)state;
    g_watchdog_calls++;
    g_watchdog_src = observation->ota_source_id;
    g_watchdog_dst = observation->ota_target_id;
    g_watchdog_slot = slot;
    DSD_SNPRINTF(g_watchdog_data, sizeof g_watchdog_data, "%s", notice ? notice : "");
    if (state != NULL && state->event_history_s != NULL && slot < DSD_CALL_STATE_SLOT_COUNT) {
        DSD_SNPRINTF(g_watchdog_gps, sizeof g_watchdog_gps, "%s",
                     state->event_history_s[slot].Event_History_Items[0].gps_s);
    }
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_emit_data_notice_with_gps(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                    const dsd_call_observation* observation, const char* notice, const char* gps) {
    (void)opts;
    (void)state;
    g_watchdog_calls++;
    g_watchdog_src = observation->ota_source_id;
    g_watchdog_dst = observation->ota_target_id;
    g_watchdog_slot = slot;
    DSD_SNPRINTF(g_watchdog_data, sizeof g_watchdog_data, "%s", notice ? notice : "");
    DSD_SNPRINTF(g_watchdog_gps, sizeof g_watchdog_gps, "%s", gps ? gps : "");
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
utf8_to_text(dsd_state* state, uint8_t wr, uint16_t len, uint8_t* input) {
    (void)state;
    (void)wr;
    (void)len;
    (void)input;
}

static int
expect_has_substr(const char* buf, const char* needle, const char* tag) {
    if (!buf || !strstr(buf, needle)) {
        DSD_FPRINTF(stderr, "%s: missing '%s' in '%s'\n", tag, needle, buf ? buf : "(null)");
        return 1;
    }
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
expect_i(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u32(const char* tag, uint32_t got, uint32_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %u want %u\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
reset_watchdog_capture(void) {
    g_watchdog_calls = 0;
    g_watchdog_src = 0;
    g_watchdog_dst = 0;
    g_watchdog_slot = 0xFFU;
    DSD_MEMSET(g_watchdog_data, 0, sizeof g_watchdog_data);
    DSD_MEMSET(g_watchdog_gps, 0, sizeof g_watchdog_gps);
}

static void
seed_call(dsd_state* state, uint8_t slot, uint32_t source_id, int protocol) {
    dsd_call_observation observation = {
        .protocol = protocol,
        .slot = slot,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1201U,
        .policy_target_id = 1201U,
        .ota_source_id = source_id,
    };
    if (dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) < 0) {
        abort();
    }
}

static void
seed_active_call(dsd_state* state, uint8_t slot, uint32_t source_id) {
    seed_call(state, slot, source_id, DSD_SYNC_DMR_BS_VOICE_POS);
}

static void
set_pos_err(uint8_t* lc_bits, uint8_t pos_err) {
    // pos_err is 3 bits at positions 20..22, MSB-first.
    lc_bits[20] = (pos_err >> 2) & 1;
    lc_bits[21] = (pos_err >> 1) & 1;
    lc_bits[22] = (pos_err >> 0) & 1;
}

static int
nmea_len_bits(const char* sentence) {
    int n = 0;
    while (sentence[n] != '\0') {
        n++;
    }
    return n;
}

static void
nmea_ascii_to_bits(uint8_t* out_bits, int out_bits_len, const char* sentence) {
    DSD_MEMSET(out_bits, 0, (size_t)out_bits_len * sizeof(uint8_t));
    int n = nmea_len_bits(sentence);
    for (int i = 0; i < n; i++) {
        uint8_t c = (uint8_t)sentence[i];
        int base = i * 8;
        for (int b = 0; b < 8; b++) {
            out_bits[base + b] = (uint8_t)((c >> (7 - b)) & 1U);
        }
    }
}

static void
set_bits_msb(uint8_t* bits_out, int out_bits_len, int bit_offset, uint32_t value, int bit_count) {
    if (bit_offset < 0 || bit_count < 0 || bit_offset + bit_count > out_bits_len) {
        DSD_FPRINTF(stderr, "set_bits_msb: need=%d have=%d\n", bit_offset + bit_count, out_bits_len);
        exit(2);
    }

    for (int b = 0; b < bit_count; b++) {
        bits_out[bit_offset + b] = (uint8_t)((value >> (bit_count - 1 - b)) & 1U);
    }
}

static int
test_packed_nmea_formats(const dsd_opts* opts, dsd_state* st) {
    int rc = 0;

    {
        uint8_t bits[128];
        DSD_MEMSET(bits, 0, sizeof bits);
        bits[1] = 1U; // north
        bits[2] = 1U; // east
        bits[3] = 1U; // fix valid
        set_bits_msb(bits, (int)sizeof bits, 4, 10U, 7);
        set_bits_msb(bits, (int)sizeof bits, 11, 41U, 7);
        set_bits_msb(bits, (int)sizeof bits, 18, 30U, 6);
        set_bits_msb(bits, (int)sizeof bits, 24, 0U, 14);
        set_bits_msb(bits, (int)sizeof bits, 38, 87U, 8);
        set_bits_msb(bits, (int)sizeof bits, 46, 15U, 6);
        set_bits_msb(bits, (int)sizeof bits, 52, 0U, 14);
        set_bits_msb(bits, (int)sizeof bits, 66, 12U, 5);
        set_bits_msb(bits, (int)sizeof bits, 71, 34U, 6);
        set_bits_msb(bits, (int)sizeof bits, 77, 56U, 6);
        set_bits_msb(bits, (int)sizeof bits, 103, 123U, 9);

        st->currentslot = 0;
        DSD_MEMSET(st->dmr_embedded_gps[0], 0, sizeof st->dmr_embedded_gps[0]);
        DSD_MEMSET(st->event_history_s[0].Event_History_Items[0].gps_s, 0,
                   sizeof st->event_history_s[0].Event_History_Items[0].gps_s);
        const uint64_t revision = st->event_history_s[0].revision;
        nmea_iec_61162_1(opts, st, bits, NMEA_UDT_LONG_BITS, &(const dsd_gps_address){.source_id = 900001U}, 2);

        rc |= expect_has_substr(st->dmr_embedded_gps[0], "41.500000", "nmea-iec-lat");
        rc |= expect_has_substr(st->dmr_embedded_gps[0], "87.250000", "nmea-iec-lon");
        // The UDT's own notice takes the admitted report (staged with its text); the speaker's call row is left alone.
        const dsd_position_fix* staged = dsd_event_staged_position(st, 0U);
        rc |= expect_i("nmea-iec-staged",
                       staged->rev != 0U && staged->lat_e7 == 415000000 && staged->lon_e7 == 872500000
                           && staged->source_id == 900001U && staged->heading_ddeg == 1230U,
                       1);
        rc |= expect_has_substr(dsd_event_staged_gps(st, 0U), "41.500000", "nmea-iec-staged-text");
        rc |= expect_i("nmea-iec-call-row-untouched", st->event_history_s[0].Event_History_Items[0].gps_s[0], '\0');
        rc |= expect_i("nmea-iec-history-revision", st->event_history_s[0].revision == revision, 1);
        dsd_event_stage_clear(st, 0U);
    }

    {
        // L3Harris GPS update body (TIA-102.AABF-D-1 §7.3.35-36): 41°30.5000' S (0x9E = south, 30 minutes),
        // 87°15.2500' W (0x8F = west, 15 minutes), 01:01:01 UTC, heading 270.0 degrees (0x0A8C tenths), quality %01.
        const uint8_t bits[DSD_HARRIS_GPS_BODY_OCTETS] = {0x13, 0x88, 0x9E, 41U,  0x09, 0xC4, 0x8F,
                                                          87U,  0x0E, 0x4D, 0x8C, 0x00, 0x0A, 0x10};
        dsd_gps_report_ctx ctx = {
            .protocol = DSD_SYNC_P25P1_POS,
            .slot = 1U,
            .source_id = 900002U,
            .source_verified = 1U,
            .pos_verified = 1U,
        };

        seed_call(st, 1U, 900002U, DSD_SYNC_P25P1_POS);
        DSD_MEMSET(st->event_history_s[1].Event_History_Items[0].gps_s, 0,
                   sizeof st->event_history_s[1].Event_History_Items[0].gps_s);
        st->event_history_s[1].Event_History_Items[0].source_id = 900002U;
        (void)nmea_harris(opts, st, bits, &ctx);

        rc |= expect_has_substr(dsd_live_position_text(st, 1U), "-41.508333", "harris-nmea-lat");
        rc |= expect_has_substr(dsd_live_position_text(st, 1U), "-87.254167", "harris-nmea-lon");
        rc |= expect_has_substr(dsd_live_position_text(st, 1U), "270", "harris-nmea-heading");
        rc |= expect_has_substr(st->event_history_s[1].Event_History_Items[0].gps_s, "-87.254167",
                                "harris-nmea-event-lon");

        DSD_SNPRINTF(st->event_history_s[1].Event_History_Items[0].gps_s,
                     sizeof st->event_history_s[1].Event_History_Items[0].gps_s, "%s", "existing call GPS");
        const uint64_t revision = st->event_history_s[1].revision;
        ctx.source_id = 900003U;
        (void)nmea_harris(opts, st, bits, &ctx);
        rc |= expect_i("harris-mismatched-source-preserves-gps",
                       strcmp(st->event_history_s[1].Event_History_Items[0].gps_s, "existing call GPS"), 0);
        rc |= expect_i("harris-mismatched-source-preserves-revision", st->event_history_s[1].revision == revision, 1);

        (void)dsd_call_state_end(st, 1U, 0.0);
        st->event_history_s[1].Event_History_Items[0].gps_s[0] = '\0';
        const uint64_t ownerless_revision = st->event_history_s[1].revision;
        (void)nmea_harris(opts, st, bits, &ctx);
        rc |= expect_i("ownerless-harris-does-not-stage-gps", st->event_history_s[1].Event_History_Items[0].gps_s[0],
                       '\0');
        rc |= expect_i("ownerless-harris-preserves-revision", st->event_history_s[1].revision == ownerless_revision, 1);
        seed_active_call(st, 1U, 900002U);
    }

    return rc;
}

static int
test_lip_and_vendor_gps(const dsd_opts* opts, dsd_state* st) {
    int rc = 0;

    {
        uint8_t bits[96];
        DSD_MEMSET(bits, 0, sizeof bits);
        set_bits_msb(bits, (int)sizeof bits, 4, 2U, 2); // time elapsed
        bits[6] = 1U;                                   // west
        set_bits_msb(bits, (int)sizeof bits, 7, 0x010000U, 24);
        bits[31] = 1U; // south
        set_bits_msb(bits, (int)sizeof bits, 32, 0x020000U, 23);
        set_bits_msb(bits, (int)sizeof bits, 55, 3U, 3);
        set_bits_msb(bits, (int)sizeof bits, 58, 40U, 7);
        set_bits_msb(bits, (int)sizeof bits, 65, 6U, 4);
        set_bits_msb(bits, (int)sizeof bits, 69, 5U, 3);
        set_bits_msb(bits, (int)sizeof bits, 72, 0x5AU, 8);

        st->currentslot = 1;
        DSD_MEMSET(st->dmr_embedded_gps[1], 0, sizeof st->dmr_embedded_gps[1]);
        DSD_MEMSET(st->event_history_s[1].Event_History_Items[0].gps_s, 0,
                   sizeof st->event_history_s[1].Event_History_Items[0].gps_s);
        lip_protocol_decoder(opts, st, bits);
        rc |= expect_has_substr(st->dmr_embedded_gps[1], "Dir: 135", "T3 direction=6");

        rc |= expect_has_substr(st->dmr_embedded_gps[1], "090; LIP:", "lip-slot1-prefix");
        rc |= expect_has_substr(st->dmr_embedded_gps[1], "S", "lip-south");
        rc |= expect_has_substr(st->dmr_embedded_gps[1], "W", "lip-west");
        rc |= expect_has_substr(st->dmr_embedded_gps[1], "Err: 2000m", "lip-position-error");
        // A hashed reply never enriches the slot's call (spec 2.14): it waits for the burst's own notice, anonymous.
        rc |= expect_i("lip-event-not-on-call", st->event_history_s[1].Event_History_Items[0].gps_s[0], '\0');
        const dsd_position_fix* staged = dsd_event_staged_position(st, 1U);
        rc |= expect_i("lip-staged-hashed",
                       staged->rev != 0U && staged->kind == DSD_POS_LIP_USBD && staged->source_id == 0U
                           && (staged->flags & DSD_POS_FLAG_SOURCE_HASHED) != 0U && staged->age_class == 2U,
                       1);
        set_bits_msb(bits, (int)sizeof bits, 65, 1U, 4);
        lip_protocol_decoder(opts, st, bits);
        rc |= expect_has_substr(st->dmr_embedded_gps[1], "Dir: 22", "T3 direction=1");
    }

    {
        uint8_t bits[96];
        DSD_MEMSET(bits, 0, sizeof bits);
        st->currentslot = 1;
        seed_call(st, 1U, 0x102030U, DSD_SYNC_P25P1_POS);
        st->event_history_s[1].Event_History_Items[0].source_id = 0x102030;
        DSD_MEMSET(st->event_history_s[1].Event_History_Items[0].gps_s, 0,
                   sizeof st->event_history_s[1].Event_History_Items[0].gps_s);
        bits[1] = 1U;  // res_a
        bits[23] = 1U; // no documented meaning: not read as "last fix"
        bits[24] = 1U; // negative latitude
        set_bits_msb(bits, (int)sizeof bits, 25, 0x200000U, 23);
        bits[48] = 1U; // west longitude encoding
        set_bits_msb(bits, (int)sizeof bits, 49, 0x300000U, 23);

        const dsd_gps_report_ctx ctx = {
            .protocol = DSD_SYNC_P25P1_POS,
            .slot = 1U,
            .source_id = 0x102030U,
            .source_verified = 1U,
            .pos_verified = 1U,
        };
        (void)apx_embedded_gps(opts, st, bits, &ctx);

        rc |= expect_has_substr(dsd_live_position_text(st, 1U), "GPS:", "apx-gps-string");
        rc |= expect_i("apx-no-last-fix-reading", strstr(dsd_live_position_text(st, 1U), "Last Fix") == NULL, 1);
        rc |= expect_has_substr(st->event_history_s[1].Event_History_Items[0].gps_s, "(-22.500003, -112.499992)",
                                "apx-event");
    }

    return rc;
}

static int
test_lip_ownership(const dsd_opts* opts, dsd_state* st) {
    uint8_t bits[76] = {0};
    set_bits_msb(bits, sizeof bits, 2, 1, 2);
    set_bits_msb(bits, sizeof bits, 4, 1, 1);
    set_bits_msb(bits, sizeof bits, 5, 0xC00000, 24);
    set_bits_msb(bits, sizeof bits, 29, 1, 1);
    set_bits_msb(bits, sizeof bits, 30, 0x600000, 23);
    set_bits_msb(bits, sizeof bits, 53, 1, 3);
    set_bits_msb(bits, sizeof bits, 56, 20, 7);
    set_bits_msb(bits, sizeof bits, 68, 32, 8);
    st->currentslot = 1;
    seed_active_call(st, 1, 123456);
    dsd_event_stage_clear(st, 1U);
    st->event_history_s[1].Event_History_Items[0].gps_s[0] = '\0';
    lip_pdu_decoder(opts, st, bits, sizeof bits, &(const dsd_gps_address){.source_id = 123456});
    // One history writer: the carrier's notice (staged here), not the speaker's call row.
    int rc = expect_i("T3 matching LIP owner staged", dsd_event_staged_position(st, 1U)->source_id == 123456U, 1);
    rc |= expect_has_substr(dsd_event_staged_gps(st, 1U), "LIP:", "T3 matching LIP owner text");
    rc |= expect_i("T3 matching LIP owner call row", st->event_history_s[1].Event_History_Items[0].gps_s[0], '\0');
    dsd_event_stage_clear(st, 1U);
    seed_active_call(st, 1, 999);
    DSD_SNPRINTF(st->event_history_s[1].Event_History_Items[0].gps_s,
                 sizeof st->event_history_s[1].Event_History_Items[0].gps_s, "%s", "existing call GPS");
    st->event_crc_invalid[1] = 1;
    lip_pdu_decoder(opts, st, bits, sizeof bits, &(const dsd_gps_address){.source_id = 123456});
    rc |= expect_i("T3 foreign LIP owner",
                   strcmp(st->event_history_s[1].Event_History_Items[0].gps_s, "existing call GPS"), 0);
    rc |= expect_i("T3 CRC-failed LIP stages nothing", dsd_event_staged_position(st, 1U)->rev == 0U, 1);
    st->event_crc_invalid[1] = 0;
    seed_active_call(st, 1, 987654);
    DSD_SNPRINTF(st->event_history_s[1].Event_History_Items[0].gps_s,
                 sizeof st->event_history_s[1].Event_History_Items[0].gps_s, "%s", "existing call GPS");
    lip_pdu_decoder(opts, st, bits, sizeof bits, &(const dsd_gps_address){.source_id = 0});
    rc |= expect_i("T3 unknown LIP owner",
                   strcmp(st->event_history_s[1].Event_History_Items[0].gps_s, "existing call GPS"), 0);
    return rc;
}

static int
test_lip_position_errors(const dsd_opts* opts, dsd_state* st) {
    const uint8_t codes[] = {0, 5, 6, 7};
    const char* expected[] = {"Err: 2m", "Err: 200000m", "Err: >200km", "Unknown Pos Err"};
    uint8_t bits[96] = {0};
    set_bits_msb(bits, sizeof bits, 69, 5U, 3);
    set_bits_msb(bits, sizeof bits, 31, 0x200000U, 24); // 22.5 N: (0, 0) is no position
    int rc = 0;
    for (size_t i = 0; i < sizeof codes; ++i) {
        set_bits_msb(bits, sizeof bits, 55, codes[i], 3);
        dsd_test_capture_stderr cap;
        if (dsd_test_capture_stderr_begin(&cap, "lip_error") != 0) {
            return 1;
        }
        lip_protocol_decoder(opts, st, bits);
        dsd_test_capture_stderr_end(&cap);
        char output[2048];
        if (dsd_test_capture_stderr_read(&cap, output, sizeof output) != 0) {
            return 1;
        }
        rc |= expect_has_substr(st->dmr_embedded_gps[st->currentslot], expected[i], "T3 LIP position error");
        // D11: code 7 may be an old fix (validity unknown); 6 is a lower bound.
        const uint16_t flags = dsd_event_staged_position(st, (uint8_t)(st->currentslot & 1))->flags;
        rc |=
            expect_i("T3 LIP position error 7 validity", (flags & DSD_POS_FLAG_VALIDITY_UNKNOWN) != 0U, codes[i] == 7);
        rc |= expect_i("T3 LIP position error 6 bound", (flags & DSD_POS_FLAG_ERR_LOWER_BOUND) != 0U, codes[i] == 6);
        if (codes[i] == 5) {
            rc |= expect_has_substr(output, "Less than or equal to 200000m", "T3 LIP code-5 console");
            rc |= expect_has_substr(output, "Reserved (5)", "T3 USBD reason");
        }
    }
    return rc;
}

static int
test_nxdn_gps_report_paths(const dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    uint8_t bits[280];

    seed_active_call(st, 0U, 900003U);
    DSD_MEMSET(bits, 0, sizeof bits);
    set_bits_msb(bits, (int)sizeof bits, 16, 2500U, 15);
    set_bits_msb(bits, (int)sizeof bits, 56, 123U, 16);
    set_bits_msb(bits, (int)sizeof bits, 74, 321U, 14);
    set_bits_msb(bits, (int)sizeof bits, 92, 2700U, 12);
    set_bits_msb(bits, (int)sizeof bits, 136, 25U, 7);
    set_bits_msb(bits, (int)sizeof bits, 143, 6U, 4);
    set_bits_msb(bits, (int)sizeof bits, 147, 21U, 5);
    set_bits_msb(bits, (int)sizeof bits, 152, 8715U, 16);
    set_bits_msb(bits, (int)sizeof bits, 184, 4130U, 16);
    set_bits_msb(bits, (int)sizeof bits, 200, 5000U, 15);
    set_bits_msb(bits, (int)sizeof bits, 247, 14U, 5);
    set_bits_msb(bits, (int)sizeof bits, 252, 45U, 6);
    st->dmr_lrrp_source[0] = 1234U;
    st->dmr_lrrp_target[0] = 5678U;
    DSD_MEMSET(st->event_history_s[0].Event_History_Items[0].gps_s, 0,
               sizeof st->event_history_s[0].Event_History_Items[0].gps_s);
    reset_watchdog_capture();

    nxdn_gps_report(opts, st, bits, sizeof bits, 900003U, NULL);

    /* A data report goes to its own notice row only: the same radio's active call row is left alone. */
    rc |= expect_i("nxdn-gps-not-on-call-row", st->event_history_s[0].Event_History_Items[0].gps_s[0], '\0');
    rc |= expect_has_substr(g_watchdog_gps, "41.", "nxdn-gps-lat");
    rc |= expect_has_substr(g_watchdog_gps, "87.", "nxdn-gps-lon");
    rc |= expect_i("nxdn-watchdog-calls", g_watchdog_calls, 1);
    /* The notice names the source of the header bound to the report (the caller's), as the record does. */
    rc |= expect_u32("nxdn-watchdog-src", g_watchdog_src, 900003U);
    rc |= expect_u32("nxdn-watchdog-dst", g_watchdog_dst, 5678U);
    rc |= expect_u32("nxdn-watchdog-slot", g_watchdog_slot, 0U);
    rc |= expect_u32("nxdn-source-reset", st->dmr_lrrp_source[0], 0U);
    rc |= expect_u32("nxdn-target-reset", st->dmr_lrrp_target[0], 0U);

    DSD_SNPRINTF(st->event_history_s[0].Event_History_Items[0].gps_s,
                 sizeof st->event_history_s[0].Event_History_Items[0].gps_s, "%s", "existing call GPS");
    st->dmr_lrrp_source[0] = 1234U;
    st->dmr_lrrp_target[0] = 5678U;
    reset_watchdog_capture();
    nxdn_gps_report(opts, st, bits, sizeof bits, 900004U, NULL);
    rc |= expect_has_substr(g_watchdog_gps, "41.", "mismatched-nxdn-data-event-lat");
    rc |= expect_has_substr(g_watchdog_gps, "87.", "mismatched-nxdn-data-event-lon");
    rc |= expect_i("mismatched-nxdn-preserves-active-gps",
                   strcmp(st->event_history_s[0].Event_History_Items[0].gps_s, "existing call GPS"), 0);

    (void)dsd_call_state_end(st, 0U, 0.0);
    DSD_MEMSET(st->event_history_s[0].Event_History_Items[0].gps_s, 0,
               sizeof st->event_history_s[0].Event_History_Items[0].gps_s);
    st->dmr_lrrp_source[0] = 1234U;
    st->dmr_lrrp_target[0] = 5678U;
    reset_watchdog_capture();
    nxdn_gps_report(opts, st, bits, sizeof bits, 900003U, NULL);
    rc |= expect_has_substr(g_watchdog_gps, "41.", "standalone-nxdn-data-event-lat");
    rc |= expect_has_substr(g_watchdog_gps, "87.", "standalone-nxdn-data-event-lon");
    rc |= expect_i("standalone-nxdn-does-not-stage-gps", st->event_history_s[0].Event_History_Items[0].gps_s[0], '\0');

    DSD_MEMSET(bits, 0, sizeof bits);
    set_bits_msb(bits, (int)sizeof bits, 184, 9900U, 16);
    st->dmr_lrrp_source[0] = 4444U;
    st->dmr_lrrp_target[0] = 5555U;
    nxdn_gps_report(opts, st, bits, sizeof bits, 0U, NULL);
    rc |= expect_u32("nxdn-invalid-source-reset", st->dmr_lrrp_source[0], 0U);
    rc |= expect_u32("nxdn-invalid-target-reset", st->dmr_lrrp_target[0], 0U);

    return rc;
}

int
main(void) {
    int rc = 0;

    static dsd_opts opts;
    static dsd_state st;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&st, 0, sizeof st);
    opts.lrrp_file_output = 0;
    st.currentslot = 0;

    st.event_history_s = (Event_History_I*)calloc(2u, sizeof(Event_History_I));
    if (!st.event_history_s) {
        return 100;
    }
    seed_active_call(&st, 0U, 900001U);
    seed_active_call(&st, 1U, 900002U);
    rc |= test_packed_nmea_formats(&opts, &st);
    rc |= test_lip_and_vendor_gps(&opts, &st);
    rc |= test_nxdn_gps_report_paths(&opts, &st);

    rc |= test_lip_position_errors(&opts, &st);
    rc |= test_lip_ownership(&opts, &st);

    uint8_t lc_bits[80];
    DSD_MEMSET(lc_bits, 0, sizeof lc_bits);
    st.currentslot = 0;
    set_bits_msb(lc_bits, (int)sizeof lc_bits, 48, 0x200000U, 24); // 22.5 N, 0 E: (0, 0) is no position
    // The slot's call 900001's source was named by a checked full LC of this transmission: the embedded fix is its.
    {
        seed_active_call(&st, 0U, 900001U);
        dsd_position_attribution_call call;
        if (!dsd_position_attribution_call_from_slot(&st, 0U, &call)
            || !dsd_position_attribution_learn(&st, &call, 900001U, 0U, 0, DSD_POSITION_ATTRIBUTION_BIND_TRANSMISSION,
                                               &st.dmr_lc_attribution[0])) {
            return 100;
        }
    }

    // pos_err == 5: less than or equal to 200km (200000m)
    {
        DSD_MEMSET(st.dmr_embedded_gps[0], 0, sizeof st.dmr_embedded_gps[0]);
        set_pos_err(lc_bits, 5);
        dsd_test_capture_stderr cap;
        if (dsd_test_capture_stderr_begin(&cap, "voice_error") != 0) {
            return 100;
        }
        dmr_embedded_gps(&opts, &st, lc_bits);
        dsd_test_capture_stderr_end(&cap);
        char output[2048];
        if (dsd_test_capture_stderr_read(&cap, output, sizeof output) != 0) {
            return 100;
        }
        rc |= expect_has_substr(output, "Less than or equal to 200000m", "T3 voice code-5 console");
        rc |= expect_has_substr(st.dmr_embedded_gps[0], "Err: 200000m", "pos_err=5");
    }

    // pos_err == 6: more than 200km
    {
        DSD_MEMSET(st.dmr_embedded_gps[0], 0, sizeof st.dmr_embedded_gps[0]);
        set_pos_err(lc_bits, 6);
        dmr_embedded_gps(&opts, &st, lc_bits);
        rc |= expect_has_substr(st.dmr_embedded_gps[0], "Err: >200km", "pos_err=6");
    }

    // pos_err == 7: unknown
    {
        DSD_MEMSET(st.dmr_embedded_gps[0], 0, sizeof st.dmr_embedded_gps[0]);
        set_pos_err(lc_bits, 7);
        dmr_embedded_gps(&opts, &st, lc_bits);
        rc |= expect_has_substr(st.dmr_embedded_gps[0], "Unknown Pos Err", "pos_err=7");
        // D11: the call's row keeps the fix with its validity unknown, on the weak 5-bit check.
        const Event_History* row = &st.event_history_s[0].Event_History_Items[0];
        rc |=
            expect_i("pos_err=7 row", row->pos.valid == 1U && row->pos.lat_e7 == 225000000 && row->pos.lon_e7 == 0, 1);
        rc |=
            expect_i("pos_err=7 flags", row->pos.flags, (int)(DSD_POS_FLAG_WEAK_CHECK | DSD_POS_FLAG_VALIDITY_UNKNOWN));
        rc |= expect_has_substr(row->gps_s, "fix may be old or invalid", "pos_err=7 row text");
    }

    // NMEA sentence checker: valid sentence
    {
        static const char nmea_ok[] = "$GPRMC,TEST*71\r\n";
        uint8_t bits[8 * (int)(sizeof(nmea_ok) - 1)];
        int len_bytes = nmea_len_bits(nmea_ok);
        nmea_ascii_to_bits(bits, (int)sizeof(bits), nmea_ok);
        st.dmr_lrrp_source[0] = 111U;
        st.dmr_lrrp_target[0] = 222U;
        if (st.event_history_s != NULL) {
            dsd_event_stage_text(&st, 0, "");
        }
        uint8_t ok = nmea_sentence_checker(&opts, &st, bits, 0, len_bytes, 1, NULL);
        rc |= expect_u8("nmea-valid", ok, 1U);
        if (st.event_history_s != NULL) {
            // A checked sentence with no measured fix: its text is withheld like any unadmitted report's (issue #800).
            rc |= expect_has_substr(dsd_event_staged_text(&st, 0), "NMEA withheld (no admitted position)",
                                    "nmea-valid-text");
        } else {
            DSD_FPRINTF(stderr, "%s\n", "nmea-valid-text: event_history_s is NULL");
            rc |= 1;
        }
        rc |= expect_u32("nmea-valid-src-reset", st.dmr_lrrp_source[0], 0U);
        rc |= expect_u32("nmea-valid-tgt-reset", st.dmr_lrrp_target[0], 0U);
    }

    // NMEA sentence checker: checksum error
    {
        static const char nmea_bad[] = "$GPRMC,TEST*72\r\n";
        uint8_t bits[8 * (int)(sizeof(nmea_bad) - 1)];
        int len_bytes = nmea_len_bits(nmea_bad);
        nmea_ascii_to_bits(bits, (int)sizeof(bits), nmea_bad);
        st.dmr_lrrp_source[0] = 333U;
        st.dmr_lrrp_target[0] = 444U;
        if (st.event_history_s != NULL) {
            dsd_event_stage_text(&st, 0, "");
        }
        uint8_t ok = nmea_sentence_checker(&opts, &st, bits, 0, len_bytes, 1, NULL);
        rc |= expect_u8("nmea-invalid", ok, 0U);
        if (st.event_history_s != NULL) {
            rc |= expect_i("nmea-invalid-text-empty", dsd_event_staged_text(&st, 0)[0], 0);
        } else {
            DSD_FPRINTF(stderr, "%s\n", "nmea-invalid-text-empty: event_history_s is NULL");
            rc |= 1;
        }
        rc |= expect_u32("nmea-invalid-src-reset", st.dmr_lrrp_source[0], 0U);
        rc |= expect_u32("nmea-invalid-tgt-reset", st.dmr_lrrp_target[0], 0U);
    }

    // NMEA sentence checker: missing checksum delimiter still clears LRRP state without emitting an event.
    {
        static const char nmea_missing_star[] = "$GPRMC,TEST\r\n";
        uint8_t bits[8 * (int)(sizeof(nmea_missing_star) - 1)];
        int len_bytes = nmea_len_bits(nmea_missing_star);
        nmea_ascii_to_bits(bits, (int)sizeof(bits), nmea_missing_star);
        st.dmr_lrrp_source[0] = 555U;
        st.dmr_lrrp_target[0] = 666U;
        reset_watchdog_capture();
        if (st.event_history_s != NULL) {
            dsd_event_stage_text(&st, 0, "");
        }
        uint8_t ok = nmea_sentence_checker(&opts, &st, bits, 0, len_bytes, 1, NULL);
        rc |= expect_u8("nmea-missing-star", ok, 0U);
        rc |= expect_i("nmea-missing-star-watchdog", g_watchdog_calls, 0);
        if (st.event_history_s != NULL) {
            rc |= expect_i("nmea-missing-star-text-empty", dsd_event_staged_text(&st, 0)[0], 0);
        } else {
            DSD_FPRINTF(stderr, "%s\n", "nmea-missing-star-text-empty: event_history_s is NULL");
            rc |= 1;
        }
        rc |= expect_u32("nmea-missing-star-src-reset", st.dmr_lrrp_source[0], 0U);
        rc |= expect_u32("nmea-missing-star-tgt-reset", st.dmr_lrrp_target[0], 0U);
    }

    // NMEA checker should still validate even if event history is unavailable.
    {
        static const char nmea_ok[] = "$GPRMC,TEST*71\r\n";
        uint8_t bits[8 * (int)(sizeof(nmea_ok) - 1)];
        int len_bytes = nmea_len_bits(nmea_ok);
        nmea_ascii_to_bits(bits, (int)sizeof(bits), nmea_ok);
        Event_History_I* saved_events = st.event_history_s;
        st.event_history_s = NULL;
        st.dmr_lrrp_source[0] = 777U;
        st.dmr_lrrp_target[0] = 888U;
        uint8_t ok = nmea_sentence_checker(&opts, &st, bits, 0, len_bytes, 1, NULL);
        rc |= expect_u8("nmea-no-events-valid", ok, 1U);
        rc |= expect_u32("nmea-no-events-src-reset", st.dmr_lrrp_source[0], 0U);
        rc |= expect_u32("nmea-no-events-tgt-reset", st.dmr_lrrp_target[0], 0U);
        st.event_history_s = saved_events;
    }

    free(st.event_history_s);
    st.event_history_s = NULL;

    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
