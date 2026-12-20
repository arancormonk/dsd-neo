// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * One stamp, one clock read. A location-file row or a file name carries the date and the time of one instant; read
 * from the clock twice, a stamp taken across local midnight would carry one day's date with the other day's time.
 * GNU ld --wrap gives dsd_decode_time() a clock that crosses midnight at every read (the last second of one local day,
 * then the first of the next, in turn), so a writer that reads it twice writes an incoherent pair whatever order it
 * reads in and however many other reads come first. Covered: the DMR LRRP -L row (dmr_pdu.c), the LIP location-file
 * row (dsd_gps.c), and three file names (dsd_file.c): an MBE capture, a per-call WAV temp file and an automatic symbol
 * capture.
 */

#include <assert.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

/* The last second of a local day and the first second of the next, set by main(). */
static time_t g_before_midnight;
static time_t g_after_midnight;
static unsigned g_reads;

// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage): ld --wrap names.
time_t __wrap_dsd_decode_time(void);

time_t
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage): ld --wrap names.
__wrap_dsd_decode_time(void) {
    return (g_reads++ & 1U) == 0U ? g_before_midnight : g_after_midnight;
}

/* 23:59:59 on 2023-11-14 and 00:00:00 on 2023-11-15, local time in whatever zone the test runs in. */
static void
set_midnight(void) {
    struct tm midnight;
    DSD_MEMSET(&midnight, 0, sizeof midnight);
    midnight.tm_year = 2023 - 1900;
    midnight.tm_mon = 10;
    midnight.tm_mday = 15;
    midnight.tm_isdst = -1;
    g_after_midnight = mktime(&midnight);
    assert(g_after_midnight != (time_t)-1);
    g_before_midnight = g_after_midnight - 1;
}

/* Whether @p date and @p time, in the given formats, are the stamp of one of the two instants the clock gives. */
static int
stamp_is_coherent(const char* date, dsd_local_datetime_format date_format, const char* time_text,
                  dsd_local_datetime_format time_format) {
    const time_t instants[2] = {g_before_midnight, g_after_midnight};
    for (int i = 0; i < 2; i++) {
        char want_date[16];
        char want_time[16];
        assert(dsd_format_local_datetime(instants[i], date_format, want_date, sizeof want_date) == 1);
        assert(dsd_format_local_datetime(instants[i], time_format, want_time, sizeof want_time) == 1);
        if (strcmp(date, want_date) == 0 && strcmp(time_text, want_time) == 0) {
            return 1;
        }
    }
    DSD_FPRINTF(stderr, "incoherent stamp: %s %s\n", date, time_text);
    return 0;
}

/* Whether the compact "YYYYMMDD_HHMMSS" stamp at @p stamp is coherent. */
static int
compact_stamp_is_coherent(const char* stamp) {
    char date[9];
    char time_text[7];
    if (strlen(stamp) < 15U || stamp[8] != '_') {
        return 0;
    }
    DSD_MEMCPY(date, stamp, 8U);
    date[8] = '\0';
    DSD_MEMCPY(time_text, stamp + 9, 6U);
    time_text[6] = '\0';
    return stamp_is_coherent(date, DSD_LOCAL_DATETIME_DATE_COMPACT, time_text, DSD_LOCAL_DATETIME_TIME_COMPACT);
}

static void
read_text(const char* path, char* out, size_t cap) {
    FILE* f = fopen(path, "rb");
    assert(f != NULL);
    const size_t n = fread(out, 1, cap - 1U, f);
    out[n] = '\0';
    assert(fclose(f) == 0);
}

/* 1 (a failure, printed) when @p ok is 0. Each test cleans up its files before it reports. */
static int
report(const char* what, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "CORE_STAMP_ONE_CLOCK_READ: %s carries an incoherent or missing stamp\n", what);
    }
    return ok ? 0 : 1;
}

/* The first row's first two tab-separated columns, the date and the time. */
static void
row_stamp(const char* row, char* date, size_t date_cap, char* time_text, size_t time_cap) {
    const char* tab = strchr(row, '\t');
    assert(tab != NULL);
    const char* tab2 = strchr(tab + 1, '\t');
    assert(tab2 != NULL);
    DSD_SNPRINTF(date, date_cap, "%.*s", (int)(tab - row), row);
    DSD_SNPRINTF(time_text, time_cap, "%.*s", (int)(tab2 - (tab + 1)), tab + 1);
}

static void
new_location_file(dsd_opts* opts) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_stamp_lrrp");
    assert(fd >= 0);
    (void)dsd_close(fd);
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", path);
    opts->lrrp_file_output = 1;
}

/* The DMR -L row: "YYYY/MM/DD\tHH:MM:SS\t..." for an LRRP position report. */
static int
test_dmr_lrrp_row(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    new_location_file(&opts);

    /* An Immediate Location Response with one point-2d token. */
    uint8_t pdu[32];
    DSD_MEMSET(pdu, 0, sizeof pdu);
    int n = 0;
    pdu[n++] = 0x07;
    pdu[n++] = 0;
    pdu[n++] = 0x22;
    pdu[n++] = 0x00;
    pdu[n++] = 0x66;
    pdu[n++] = 0x10;
    pdu[n++] = 0x00;
    pdu[n++] = 0x00;
    pdu[n++] = 0x00;
    pdu[n++] = 0x20;
    pdu[n++] = 0x00;
    pdu[n++] = 0x00;
    pdu[n++] = 0x00;
    pdu[1] = (uint8_t)(n - 2);

    g_reads = 0;
    dmr_lrrp(&opts, &state, (uint16_t)n, 123U, 456U, pdu, 1U);

    char text[512];
    read_text(opts.lrrp_out_file, text, sizeof text);
    int ok = text[0] != '\0';
    if (ok) {
        char date[16];
        char time_text[16];
        row_stamp(text, date, sizeof date, time_text, sizeof time_text);
        ok = stamp_is_coherent(date, DSD_LOCAL_DATETIME_DATE_SLASH, time_text, DSD_LOCAL_DATETIME_TIME_COLON);
    }
    // Cleaned up before the verdict, so a failure leaves no file behind.
    dsd_state_ext_free_all(&state);
    (void)remove(opts.lrrp_out_file);
    return report("DMR -L row", ok);
}

/* The LIP location-file row: "YYYYMMDD\tHHMMSS\t...". */
static int
test_lip_location_row(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    new_location_file(&opts);

    dsd_position_fix fix;
    DSD_MEMSET(&fix, 0, sizeof fix);
    fix.source_id = 4321U;
    fix.lat_e7 = 225000000;
    fix.lon_e7 = 450000000;
    fix.speed_dkmh = DSD_POSITION_SPEED_UNKNOWN;
    fix.heading_ddeg = DSD_POSITION_HEADING_UNKNOWN;

    g_reads = 0;
    lip_write_location_row(&opts, &fix);

    char text[512];
    read_text(opts.lrrp_out_file, text, sizeof text);
    int ok = strstr(text, "00004321\t") != NULL;
    if (ok) {
        char date[16];
        char time_text[16];
        row_stamp(text, date, sizeof date, time_text, sizeof time_text);
        ok = stamp_is_coherent(date, DSD_LOCAL_DATETIME_DATE_COMPACT, time_text, DSD_LOCAL_DATETIME_TIME_COMPACT);
    }
    (void)remove(opts.lrrp_out_file);
    return report("LIP location row", ok);
}

static int
take_first_name(const char* name, void* user) {
    char* out = (char*)user;
    if (out[0] == '\0') {
        DSD_SNPRINTF(out, DSD_TEST_PATH_MAX, "%s", name);
    }
    return 0;
}

static int
remove_entry(const char* name, void* user) {
    char path[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(path, sizeof path, "%s/%s", (const char*)user, name);
    (void)remove(path);
    return 0;
}

/* An MBE capture, "YYYYMMDD_HHMMSS_XXXX_S1.amb", created by SDRTrunk JSON playback of one voice frame. */
static int
test_mbe_capture_name(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_stamp_mbe") != NULL);

    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s", dir);
    opts.playfiles = 1;
    opts.floating_point = 1;
    state.event_history_s = history;
    static short out_buf[100 + (160 * 64)];
    state.audio_out_buf = out_buf;
    state.audio_out_buf_p = out_buf + 100;

    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"hex\":\"000000000000000000\"}";
    FILE* in = tmpfile();
    assert(in != NULL);
    assert(fwrite(json, 1, strlen(json), in) == strlen(json));
    /* Past the four-byte cookie openMbeInFile() reads. */
    assert(fseek(in, 4L, SEEK_SET) == 0);
    opts.mbe_in_f = in;
    g_reads = 0;
    read_sdrtrunk_json_format(&opts, &state);
    assert(fclose(in) == 0);
    opts.mbe_in_f = NULL;

    char name[DSD_TEST_PATH_MAX] = "";
    (void)dsd_dir_list(dir, take_first_name, name);
    const int ok = name[0] != '\0' && compact_stamp_is_coherent(name);
    dsd_state_ext_free_all(&state);
    (void)dsd_dir_list(dir, remove_entry, dir);
    const int removed = dsd_test_rmdir(dir) == 0;
    return report("MBE capture name", ok && removed);
}

/* A per-call WAV temp file, "<dir>/TEMP_YYYYMMDD_HHMMSS_...". */
static int
test_wav_temp_name(void) {
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_stamp_wav") != NULL);
    char path[1024];
    g_reads = 0;
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 1);
    if (wav == NULL) {
        (void)dsd_test_rmdir(dir);
        return report("WAV temp name: open", 0);
    }
    // The file's own name, whatever the folders above it are called.
    const char* slash = strrchr(path, '/');
    const char* base = slash != NULL ? slash + 1 : path;
    const int ok = strncmp(base, "TEMP_", 5) == 0 && compact_stamp_is_coherent(base + 5);
    (void)close_wav_file(wav);
    (void)remove(path);
    const int removed = dsd_test_rmdir(dir) == 0;
    return report("WAV temp name", ok && removed);
}

/* An automatic symbol capture, "YYYYMMDD_HHMMSS_dibit_capture.bin" in the working directory. */
static int
test_auto_symbol_capture_name(void) {
    dsd_test_temp_cwd cwd;
    assert(dsd_test_temp_cwd_enter(&cwd, "dsdneo_stamp_sym") == 0);
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    g_reads = 0;
    const int opened = open_auto_symbol_out_file(&opts, &state) == 0;
    const int ok = opened && compact_stamp_is_coherent(opts.symbol_out_file);
    if (opened) {
        closeSymbolOutFile(&opts, &state);
        (void)remove(opts.symbol_out_file);
    }
    dsd_state_ext_free_all(&state);
    const int left = dsd_test_temp_cwd_leave(&cwd) == 0;
    return report("symbol capture name", ok && left);
}

int
main(void) {
    set_midnight();
    char before[16];
    char after[16];
    assert(dsd_format_local_datetime(g_before_midnight, DSD_LOCAL_DATETIME_DATE_COMPACT, before, sizeof before) == 1);
    assert(dsd_format_local_datetime(g_after_midnight, DSD_LOCAL_DATETIME_DATE_COMPACT, after, sizeof after) == 1);
    /* The two instants fall on different local days, or the test would prove nothing. */
    assert(strcmp(before, after) != 0);

    int failed = 0;
    failed |= test_dmr_lrrp_row();
    failed |= test_lip_location_row();
    failed |= test_mbe_capture_name();
    failed |= test_wav_temp_name();
    failed |= test_auto_symbol_capture_name();
    if (failed != 0) {
        return 1;
    }
    printf("CORE_STAMP_ONE_CLOCK_READ: OK\n");
    return 0;
}
