// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */
/* Issue #550: LOCN and IP/UDP LRRP location rows honor the dispatch CRC verdict. Issue #800: only a report whose
 * checks passed is staged as the notice's position, and a failed LOCN keeps its coordinates out of the text. */

#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/pdu.h>
#include <dsd-neo/runtime/unicode.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dmr_pdu_internal.h"
#include "dsd-neo/core/call_state.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

// Isolate the real dmr_pdu.c writers using the same seams as DMR_LRRP_IP_UDP_LENGTHS.
const char*
dsd_degrees_glyph(void) {
    return "";
}

int
dsd_format_local_datetime(time_t timestamp, dsd_local_datetime_format format, char* out, size_t out_size) {
    (void)timestamp;
    const char* value;
    switch (format) {
        case DSD_LOCAL_DATETIME_DATE_COMPACT: value = "19990102"; break;
        case DSD_LOCAL_DATETIME_TIME_COMPACT: value = "112233"; break;
        case DSD_LOCAL_DATETIME_DATE_SLASH: value = "1999/01/02"; break;
        case DSD_LOCAL_DATETIME_TIME_COLON: value = "11:22:33"; break;
        case DSD_LOCAL_DATETIME_DATE_HYPHEN: value = "1999-01-02"; break;
        default: value = ""; break;
    }
    DSD_SNPRINTF(out, out_size, "%s", value);
    return 1;
}

int
dsd_event_emit_data_notice(dsd_opts* opts, dsd_state* state, uint8_t slot, const dsd_call_observation* observation,
                           const char* notice) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)observation;
    (void)notice;
    return 0;
}

int
dsd_event_emit_data_notice_with_gps(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                    const dsd_call_observation* observation, const char* notice, const char* gps) {
    (void)gps;
    return dsd_event_emit_data_notice(opts, state, slot, observation, notice);
}

int
dsd_unicode_supported(void) {
    return 0;
}

void
lip_pdu_decoder(const dsd_opts* opts, dsd_state* state, const uint8_t* bits, size_t bit_count,
                const dsd_gps_address* src) {
    (void)bit_count;
    (void)src;
    (void)opts;
    (void)state;
    (void)bits;
}

void
decode_cellocator(dsd_opts* opts, dsd_state* state, const uint8_t* input, int len) {
    (void)opts;
    (void)state;
    (void)input;
    (void)len;
}

int
dsd_event_emit_data_notice_classified(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                      const dsd_call_observation* observation, dsd_event_category category,
                                      const char* notice) {
    (void)category;
    return dsd_event_emit_data_notice(opts, state, slot, observation, notice);
}

int
dsd_event_emit_data_notice_classified_with_gps(dsd_opts* opts, dsd_state* state, uint8_t slot,
                                               const dsd_call_observation* observation, dsd_event_category category,
                                               const char* notice, const char* gps) {
    (void)category;
    return dsd_event_emit_data_notice_with_gps(opts, state, slot, observation, notice, gps);
}

static int
truncate_output(const char* path) {
    FILE* file = dsd_fopen_private(path, "w");
    return file != NULL && fclose(file) == 0;
}

static int
expect_rows(const char* path, int expected, const char* src, const char* lat, const char* lon, const char* tag) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        DSD_FPRINTF(stderr, "\n%s: cannot read output\n", tag);
        return 0;
    }
    int rows = 0;
    char line[512];
    char last[512] = "";
    while (fgets(line, sizeof line, file) != NULL) {
        if (strchr(line, '\n') != NULL) {
            ++rows;
        }
        DSD_SNPRINTF(last, sizeof last, "%s", line);
    }
    int read_error = ferror(file);
    fclose(file);
    if (read_error || rows != expected || (expected == 0 && last[0] != '\0')) {
        DSD_FPRINTF(stderr, "\n%s: expected %d rows, got %d; last row: %s\n", tag, expected, rows, last);
        return 0;
    }
    if (expected == 0) {
        return 1;
    }
    char* fields[7];
    char* cursor = last;
    for (size_t i = 0; i < 7; ++i) {
        if (cursor == NULL) {
            DSD_FPRINTF(stderr, "\n%s: missing column %zu\n", tag, i);
            return 0;
        }
        fields[i] = cursor;
        char* tab = strchr(cursor, '\t');
        if (tab != NULL) {
            *tab = '\0';
            cursor = tab + 1;
        } else {
            cursor = NULL;
        }
    }
    if (strcmp(fields[2], src) != 0 || strcmp(fields[3], lat) != 0 || strcmp(fields[4], lon) != 0) {
        DSD_FPRINTF(stderr, "\n%s: unexpected src/lat/lon: %s / %s / %s\n", tag, fields[2], fields[3], fields[4]);
        return 0;
    }
    return 1;
}

// Whether the slot holds a staged, admitted position of `kind` at (lat_e7, lon_e7) when `want` is set, none otherwise.
static int
expect_staged(const dsd_state* state, int want, uint8_t kind, int32_t lat_e7, int32_t lon_e7, const char* tag) {
    const dsd_position_fix* fix = dsd_event_staged_position(state, 0);
    if (!want) {
        if (fix->rev != 0U) {
            DSD_FPRINTF(stderr, "\n%s: a position was staged\n", tag);
            return 0;
        }
        return 1;
    }
    if (fix->rev == 0U || fix->kind != kind || fix->lat_e7 != lat_e7 || fix->lon_e7 != lon_e7) {
        DSD_FPRINTF(stderr, "\n%s: staged rev %llu kind %u at (%d, %d)\n", tag, (unsigned long long)fix->rev,
                    (unsigned)fix->kind, (int)fix->lat_e7, (int)fix->lon_e7);
        return 0;
    }
    const uint16_t provisional = (uint16_t)DSD_POS_FLAG_FORMAT_PROVISIONAL;
    if (((fix->flags & provisional) != 0U) != (kind == DSD_POS_DMR_LOCN)) {
        DSD_FPRINTF(stderr, "\n%s: flags %04X\n", tag, (unsigned)fix->flags);
        return 0;
    }
    return 1;
}

static uint16_t
build_ipv4_udp_lrrp(uint8_t packet[64], uint16_t port) {
    // POINT_2D response from DMR_LRRP_CRC_GATING: lat 11.25, lon 45.
    static const uint8_t payload[] = {0x07, 11, 0x22, 0, 0x66, 0x10, 0, 0, 0, 0x20, 0, 0, 0};
    const uint16_t udp_len = (uint16_t)(8 + sizeof payload);
    const uint16_t ip_len = (uint16_t)(20 + udp_len);
    DSD_MEMSET(packet, 0, 64);
    packet[0] = 0x45; // IPv4, five-word header
    packet[2] = (uint8_t)(ip_len >> 8);
    packet[3] = (uint8_t)ip_len;
    packet[8] = 64;
    packet[9] = 17; // UDP
    packet[12] = 10;
    packet[15] = 111; // source radio 111
    packet[16] = 10;
    packet[19] = 222;
    packet[20] = (uint8_t)(port >> 8);
    packet[21] = (uint8_t)port;
    packet[22] = (uint8_t)(port >> 8);
    packet[23] = (uint8_t)port;
    packet[24] = (uint8_t)(udp_len >> 8);
    packet[25] = (uint8_t)udp_len;
    DSD_MEMCPY(packet + 28, payload, sizeof payload);
    return ip_len;
}

static int
run_cases(dsd_opts* opts, dsd_state* state, const char* path) {
    // LOCN date/time + ddmm.mmmm / dddmm.mmmm, as in DMR_LOCN_TIME_FALLBACK.
    static const uint8_t locn[] = "A123456070826N2230.0000E04500.0000";
    for (int invalid = 1; invalid >= 0; --invalid) {
        if (!truncate_output(path)) {
            return 100;
        }
        state->event_crc_invalid[0] = invalid;
        state->dmr_lrrp_source[0] = 123456;
        state->dmr_lrrp_gps[0][0] = '\0';
        dsd_event_stage_clear(state, 0);
        dmr_locn(opts, state, (uint16_t)(sizeof locn - 1), locn);
        if (!expect_rows(path, !invalid, "00123456", "22.50000", "45.00000", "LOCN")) {
            return 1 + (1 - invalid) * 2;
        }
        // A failed check keeps the coordinates out of the notice text and stages no position (issue #800).
        const char* want = invalid ? "NMEA / LOCN; Source: 123456 Position suppressed (CRC ERR);"
                                   : "NMEA / LOCN; Source: 123456 (22.50000, 45.00000)";
        if (strcmp(state->dmr_lrrp_gps[0], want) != 0) {
            DSD_FPRINTF(stderr, "\nLOCN: got '%s', want '%s'\n", state->dmr_lrrp_gps[0], want);
            return 2 + (1 - invalid) * 2;
        }
        if (!expect_staged(state, !invalid, DSD_POS_DMR_LOCN, 225000000, 450000000, "LOCN")) {
            return 7 + (1 - invalid);
        }
    }
    state->currentslot = 0;
    state->data_header_format[0] = 13;
    state->data_header_dd_format[0] = 0x00;
    for (int invalid = 1; invalid >= 0; --invalid) {
        if (!truncate_output(path)) {
            return 100;
        }
        state->event_crc_invalid[0] = (uint8_t)invalid;
        dsd_event_stage_clear(state, 0);
        dmr_sd_pdu_process(opts, state, (uint16_t)(sizeof locn - 1), locn, 1U);
        if (!expect_rows(path, !invalid, "00123456", "22.50000", "45.00000", "T4 short-data LOCN")) {
            return 20;
        }
        if (!strstr(state->dmr_lrrp_gps[0], "NMEA / LOCN")) {
            return 21;
        }
        // The short-data path stages only an admitted position, never the LOCN text alone.
        if (!expect_staged(state, !invalid, DSD_POS_DMR_LOCN, 225000000, 450000000, "T4 short-data LOCN")
            || (invalid && dsd_event_staged_gps(state, 0)[0] != '\0')) {
            return 22;
        }
    }
    static const uint16_t ports[] = {4001, 49198};
    for (size_t i = 0; i < sizeof ports / sizeof ports[0]; ++i) {
        uint8_t packet[64];
        uint16_t len = build_ipv4_udp_lrrp(packet, ports[i]);

        // RAS-accepted content is withheld from -L like a failure, but its label says why: nothing failed.
        static const struct {
            uint8_t scope;
            const char* tag;
            const char* expected;
        } scopes[] = {
            {DSD_CRC_FAILED, "CRC-invalid", "Position suppressed (CRC ERR)"},
            {DSD_CRC_RAS_UNVERIFIED, "RAS", "Position suppressed (RAS)"},
            {DSD_CRC_FAILED | DSD_CRC_RAS_UNVERIFIED, "RAS+CRC-invalid", "Position suppressed (CRC ERR)"},
            {0U, "clean", "(11.250000, 45.000000)"},
        };

        for (size_t c = 0; c < sizeof scopes / sizeof scopes[0]; ++c) {
            if (!truncate_output(path)) {
                return 100;
            }
            char tag[64];
            DSD_SNPRINTF(tag, sizeof tag, "UDP/%u %s", (unsigned)ports[i], scopes[c].tag);
            state->event_crc_invalid[0] = scopes[c].scope;
            state->dmr_lrrp_gps[0][0] = '\0';
            dsd_event_stage_clear(state, 0);
            // As the DMR assembler hands it down: under a checked data header naming the datagram's source, 111.
            const dmr_ip_bound_header header = {.source = 111U, .checked = 1U};
            (void)dmr_decode_ip_pdu(opts, state, len, packet, &header);
            if (!expect_rows(path, scopes[c].scope == 0U, "00000111", "11.25000", "45.00000", tag)) {
                return 30 + (int)(i * 8U + c * 2U);
            }
            if (!strstr(state->dmr_lrrp_gps[0], scopes[c].expected)) {
                DSD_FPRINTF(stderr, "\n%s: missing '%s' in state: %s\n", tag, scopes[c].expected,
                            state->dmr_lrrp_gps[0]);
                return 31 + (int)(i * 8U + c * 2U);
            }
            if (!expect_staged(state, scopes[c].scope == 0U, DSD_POS_DMR_LRRP, 112500000, 450000000, tag)) {
                return 60 + (int)(i * 8U + c);
            }
        }
    }
    return 0;
}

/* Issue #800 D10: the raw dump of an unsupported short-data format holds the LOCN bytes, one bracketed byte at a time,
 * which no redaction of the diagnostics log can read as a position. It is printed only with the payload option (-Z),
 * like every other payload dump. */
static int
short_data_raw_dump_needs_payload_option(dsd_opts* opts, dsd_state* state) {
    static const uint8_t locn[] = "A123456070826N2230.0000E04500.0000";
    for (int payload = 0; payload <= 1; ++payload) {
        opts->payload = payload;
        state->currentslot = 0;
        state->data_header_format[0] = 13;
        state->data_header_dd_format[0] = 0x00;
        state->event_crc_invalid[0] = 0U;
        dsd_event_stage_clear(state, 0);
        dsd_test_capture_stderr cap;
        if (dsd_test_capture_stderr_begin(&cap, "short_data_raw") != 0) {
            return 110;
        }
        dmr_sd_pdu_process(opts, state, (uint16_t)(sizeof locn - 1), locn, 1U);
        (void)dsd_test_capture_stderr_end(&cap);
        static char output[8192];
        if (dsd_test_capture_stderr_read(&cap, output, sizeof output) != 0) {
            return 111;
        }
        const int dumped = strstr(output, "Short Data Raw") != NULL || strstr(output, "[4E][32][32][33][30]") != NULL;
        if (dumped != payload) {
            DSD_FPRINTF(stderr, "\nShort Data Raw with -Z %d: %s\n", payload, output);
            return 112 + payload;
        }
    }
    opts->payload = 0;
    return 0;
}

/* Issue #800: the defined short data header's bit padding is not user data. LOCN reads only whole user octets: with
 * four pad bits the last octet's low nibble is padding, so the longitude's last digit was never sent (no position); with
 * none, or a pad that leaves whole octets, the full report is the position. Padding longer than the data reads nothing. */
static int
short_data_locn_excludes_bit_padding(dsd_opts* opts, dsd_state* state, const char* path) {
    static const uint8_t locn[] = "A123456070826N2230.0000E04500.0000";

    static const struct {
        uint8_t pad_bits;
        uint16_t len;
        int rows;
    } cases[] = {
        {0U, sizeof locn - 1U, 1}, {4U, sizeof locn - 1U, 0},   {8U, sizeof locn - 1U, 0},
        {8U, sizeof locn, 1},      {255U, sizeof locn - 1U, 0},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        if (!truncate_output(path)) {
            return 120;
        }
        state->currentslot = 0;
        state->data_header_format[0] = 13;
        state->data_header_dd_format[0] = 0x00;
        state->data_header_bit_padding[0] = cases[i].pad_bits;
        state->event_crc_invalid[0] = 0U;
        state->dmr_lrrp_source[0] = 123456U + (uint32_t)i; /* another radio each time: never a repeat */
        dsd_event_stage_clear(state, 0);
        dmr_sd_pdu_process(opts, state, cases[i].len, locn, 1U);
        char want_src[16];
        DSD_SNPRINTF(want_src, sizeof want_src, "%08u", 123456U + (unsigned)i);
        if (!expect_rows(path, cases[i].rows, want_src, "22.50000", "45.00000", "LOCN bit padding")
            || !expect_staged(state, cases[i].rows, DSD_POS_DMR_LOCN, 225000000, 450000000, "LOCN bit padding")) {
            DSD_FPRINTF(stderr, "\nLOCN bit padding case %zu\n", i);
            return 121 + (int)i;
        }
    }
    state->data_header_bit_padding[0] = 0U;
    state->dmr_lrrp_source[0] = 123456U;
    return 0;
}

int
main(void) {
    static dsd_opts opts;
    static dsd_state state;
    state.event_history_s = calloc(2, sizeof *state.event_history_s);
    if (state.event_history_s == NULL) {
        return 101;
    }
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "dmr_lrrp_event_crc");
    if (fd < 0) {
        free(state.event_history_s);
        return 102;
    }
    if (dsd_close(fd) != 0) {
        remove(path);
        free(state.event_history_s);
        return 103;
    }
    DSD_SNPRINTF(opts.lrrp_out_file, sizeof opts.lrrp_out_file, "%s", path);
    opts.lrrp_file_output = 1;
    opts.aggressive_framesync = 0;
    opts.dmr_crc_relaxed_default = 1;
    state.currentslot = 0;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    int rc = run_cases(&opts, &state, path);
    if (rc == 0) {
        rc = short_data_raw_dump_needs_payload_option(&opts, &state);
    }
    if (rc == 0) {
        rc = short_data_locn_excludes_bit_padding(&opts, &state, path);
    }
    remove(path);
    free(state.event_history_s);
    state.event_history_s = NULL;
    if (rc == 0) {
        DSD_FPRINTF(stdout, "DMR_LRRP_EVENT_CRC_GATING: PASS\n");
    }
    return rc;
}
